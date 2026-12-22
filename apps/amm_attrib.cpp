// Where does the money go? Replays a recorded session under several strategies
// and splits the paper P&L of each into parts that add up to it exactly:
//
//   spread     fill price against the mid just before the event that filled us
//   adverse    move of the mid against the fill over the next --horizon seconds
//   inventory  move of the mid after that, on positions still held (to the end,
//              or until offset by a later fill)
//   hedges     the same, whole life, for hedge orders
//   fees
//
// It also reports how large the inventory result could be by luck alone: the
// realised st.dev of position x price move, summed over the session. A total
// well inside that noise says nothing about the strategy.
//
//   amm_attrib --config FILE --replay FILE[.gz] [--strategy SPEC]... [--maker-fee F]...
//              [--copies N] [--horizon S] [--jobs N] [--csv FILE]
//
// Without --strategy it uses what the config says.
//
// Copies are runs with A0 and k0 perturbed by up to 1%, as in amm_sweep.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <thread>

#include "amm/live/runner.hpp"

using namespace amm;
using namespace amm::live;

namespace {
struct F { InstrumentId i; double t, sg, px, q, mid, fee; bool hedge; };
struct Run {
  size_t point = 0;
  std::unique_ptr<Runner> runner;
  std::vector<double> mid;
  std::vector<F> fills;
};
struct Out {
  double pnl = 0, spread = 0, adverse = 0, inventory = 0, hedges = 0, fees = 0, residual = 0;
  double noise = 0, dd = 0, volume = 0, fills = 0, markout[4] = {0, 0, 0, 0};
  std::vector<double> at_limit, mean_abs, inst_pnl;
};
constexpr double kGrid = 0.1;
const double kMarks[4] = {1, 10, 60, 300};
}  // namespace

int main(int argc, char** argv) {
  std::string config, replay, csv;
  std::vector<std::string> specs;
  std::vector<double> fees;
  int copies = 1;
  double horizon = 30;
  unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
  for (int i = 1; i < argc; ++i) {
    const auto arg = [&](const char* n) { return !std::strcmp(argv[i], n) && i + 1 < argc; };
    if (arg("--config")) config = argv[++i];
    else if (arg("--replay")) replay = argv[++i];
    else if (arg("--strategy")) specs.push_back(argv[++i]);
    else if (arg("--maker-fee")) fees.push_back(std::atof(argv[++i]));
    else if (arg("--copies")) copies = std::max(1, std::atoi(argv[++i]));
    else if (arg("--horizon")) horizon = std::atof(argv[++i]);
    else if (arg("--jobs")) jobs = static_cast<unsigned>(std::max(1, std::atoi(argv[++i])));
    else if (arg("--csv")) csv = argv[++i];
    else { std::fprintf(stderr, "amm_attrib: unknown argument %s (see the top of apps/amm_attrib.cpp)\n", argv[i]); return 2; }
  }
  if (config.empty() || replay.empty()) { std::fprintf(stderr, "amm_attrib: --config and --replay are needed\n"); return 2; }
  if (specs.empty()) specs.push_back("");  // as configured
  try {
    const LiveConfig base = load_config(config);
    if (fees.empty()) fees.push_back(kNaN);  // as configured
    std::vector<LiveConfig> cfgs;
    std::vector<Run> runs;
    for (size_t a = 0; a < fees.size(); ++a)
      for (size_t b = 0; b < specs.size(); ++b)
        for (int j = 0; j < copies; ++j) {
          LiveConfig c = base;
          if (!specs[b].empty()) c.strategy = detail::checked_strategy(specs[b], "--strategy");
          std::mt19937_64 rng(static_cast<uint64_t>(j));
          std::uniform_real_distribution<double> u(-0.01, 0.01);
          for (auto& ic : c.instruments) {
            if (!specs[b].empty()) ic.strategy.clear();
            if (fees[a] == fees[a]) ic.maker_fee = fees[a];
            if (j > 0) { ic.in.A0 *= 1.0 + u(rng); ic.in.k0 *= 1.0 + u(rng); }
          }
          cfgs.push_back(c);
          Run r;
          r.point = a * specs.size() + b;
          runs.push_back(std::move(r));
        }
    const size_t n = base.instruments.size();
    std::map<std::string, size_t> by_feed;
    for (size_t i = 0; i < n; ++i) by_feed[base.instruments[i].feed] = i;
    for (size_t k = 0; k < runs.size(); ++k) {
      Run& r = runs[k];
      const LiveConfig& c = cfgs[k];
      r.mid.assign(n, kNaN);
      RunnerOptions o;
      o.on_fill = [&r, &c](const Fill& f) {
        const auto& ic = c.instruments[f.inst];
        r.fills.push_back({f.inst, secs(f.ts), sgn(f.side), f.px, f.qty * ic.in.mult, r.mid[f.inst],
                           f.qty * ic.in.mult * f.px * (f.taker ? ic.taker_fee : ic.maker_fee), f.hedge});
      };
      r.runner = std::make_unique<Runner>(c, o);
    }
    // read once, feed every run in lockstep
    const bool gz = replay.size() > 3 && replay.substr(replay.size() - 3) == ".gz";
    if (replay.find('\'') != std::string::npos) throw std::runtime_error("quote in file name");
    if (!std::ifstream(replay)) throw std::runtime_error("cannot open " + replay);
    FILE* in = gz ? popen(("gzip -dc '" + replay + "'").c_str(), "r") : std::fopen(replay.c_str(), "r");
    char* buf = nullptr;
    size_t cap = 0, m = 0;
    std::vector<MdEvent> batch(1 << 15);
    std::vector<int> idx(batch.size());
    std::vector<double> cur(n, kNaN);
    std::vector<std::vector<double>> grid(n);  // mids every kGrid seconds
    TimeNs t0 = -1;
    const auto feed = [&] {
      std::vector<std::thread> pool;
      const size_t w = std::min<size_t>(jobs, runs.size());
      for (size_t x = 0; x < w; ++x)
        pool.emplace_back([&, x] {
          for (size_t k = x; k < runs.size(); k += w)
            for (size_t e = 0; e < m; ++e) {
              runs[k].runner->on_event(batch[e]);
              if (batch[e].type == 'B') runs[k].mid[static_cast<size_t>(idx[e])] = 0.5 * (batch[e].a + batch[e].c);
            }
        });
      for (auto& t : pool) t.join();
      m = 0;
    };
    for (ssize_t len; (len = getline(&buf, &cap, in)) >= 0;) {
      if (!parse_event(std::string(buf, static_cast<size_t>(len)), batch[m])) continue;
      const MdEvent& ev = batch[m];
      const auto it = by_feed.find(ev.sym);
      if (it == by_feed.end()) continue;
      if (t0 < 0) t0 = ev.ts;
      while (static_cast<double>(grid[0].size()) * kGrid <= secs(ev.ts - t0))
        for (size_t i = 0; i < n; ++i) grid[i].push_back(cur[i]);
      if (ev.type == 'B') cur[it->second] = 0.5 * (ev.a + ev.c);
      idx[m] = static_cast<int>(it->second);
      if (++m == batch.size()) feed();
    }
    feed();
    std::free(buf);
    if (gz) pclose(in); else std::fclose(in);
    for (size_t i = 0; i < n; ++i) grid[i].push_back(cur[i]);  // the closing mid

    const double start = secs(t0);
    std::vector<Out> outs;
    for (Run& r : runs) {
      Out o;
      o.at_limit.assign(n, 0); o.mean_abs.assign(n, 0);
      for (size_t i = 0; i < n; ++i) o.inst_pnl.push_back(r.runner->inst_pnl(static_cast<InstrumentId>(i)));
      const auto at = [&](InstrumentId i, double t) {
        const double g = std::ceil((t - start) / kGrid);
        return grid[i][static_cast<size_t>(std::clamp(g, 0.0, static_cast<double>(grid[i].size() - 1)))];
      };
      for (const F& f : r.fills) {
        const double end = grid[f.i].back(), h = at(f.i, f.t + horizon), s = f.sg * f.q;
        o.fees -= f.fee;
        if (f.hedge) { o.hedges += s * (end - f.px); continue; }
        o.spread += s * (f.mid - f.px);
        o.adverse += s * (h - f.mid);
        o.inventory += s * (end - h);
        for (int z = 0; z < 4; ++z) o.markout[z] += s * (at(f.i, f.t + kMarks[z]) - f.px);
      }
      // noise: realised st.dev of position x move, 10 s steps, both markets netted
      std::vector<double> pos(n, 0.0);
      size_t fi = 0;
      double qv = 0;
      size_t steps = 0;
      const size_t st = 100;
      for (size_t g = 0; g + st < grid[0].size(); g += st, ++steps) {
        for (; fi < r.fills.size() && r.fills[fi].t <= start + static_cast<double>(g) * kGrid; ++fi)
          pos[r.fills[fi].i] += r.fills[fi].sg * r.fills[fi].q;
        double d = 0;
        for (size_t i = 0; i < n; ++i) {
          const double mp = base.instruments[i].in.max_pos * base.instruments[i].in.mult;
          if (pos[i] != 0) d += pos[i] * (grid[i][g + st] - grid[i][g]);
          o.mean_abs[i] += mp > 0 ? std::fabs(pos[i]) / mp : 0;
          o.at_limit[i] += mp > 0 && std::fabs(pos[i]) > 0.95 * mp;
        }
        if (d == d) qv += d * d;
      }
      for (size_t i = 0; i < n; ++i) { o.mean_abs[i] /= static_cast<double>(std::max<size_t>(1, steps)); o.at_limit[i] /= static_cast<double>(std::max<size_t>(1, steps)); }
      o.noise = std::sqrt(qv);
      o.pnl = r.runner->pnl();
      o.residual = o.pnl - (o.spread + o.adverse + o.inventory + o.hedges + o.fees);
      o.dd = r.runner->max_drawdown(); o.volume = r.runner->volume(); o.fills = static_cast<double>(r.fills.size());
      outs.push_back(o);
    }

    std::printf("%s: %.2f h, %d copies per row, adverse horizon %.0f s\n\n", replay.c_str(),
                static_cast<double>(grid[0].size()) * kGrid / 3600, copies, horizon);
    std::printf("%-8s %-34s %8s %7s | %8s %8s %9s %7s %7s | %6s %7s %6s %9s %s\n", "fee", "strategy", "P&L", "sd", "spread",
                "adverse", "inventory", "hedges", "fees", "noise", "max dd", "fills", "volume", "mean |pos| / time at limit");
    std::ofstream cs;
    if (!csv.empty()) { cs.open(csv, std::ios::app); }
    for (size_t p = 0; p < fees.size() * specs.size(); ++p) {
      Out s; s.mean_abs.assign(n, 0); s.at_limit.assign(n, 0); s.inst_pnl.assign(n, 0);
      double sq = 0, worst = 0;
      for (size_t k = 0, c = 0; k < runs.size(); ++k) {
        if (runs[k].point != p) continue;
        const Out& o = outs[k];
        const double w = 1.0 / copies;
        s.pnl += w * o.pnl; sq += w * o.pnl * o.pnl; s.spread += w * o.spread; s.adverse += w * o.adverse;
        s.inventory += w * o.inventory; s.hedges += w * o.hedges; s.fees += w * o.fees; s.noise += w * o.noise;
        s.dd += w * o.dd; s.fills += w * o.fills; s.volume += w * o.volume;
        for (int z = 0; z < 4; ++z) s.markout[z] += w * o.markout[z];
        for (size_t i = 0; i < n; ++i) { s.mean_abs[i] += w * o.mean_abs[i]; s.at_limit[i] += w * o.at_limit[i]; s.inst_pnl[i] += w * o.inst_pnl[i]; }
        worst = std::max(worst, std::fabs(o.residual));
        if (cs) cs << replay << ',' << fees[p / specs.size()] << ",\"" << specs[p % specs.size()] << "\"," << c++ << ',' << o.pnl << ','
                   << o.spread << ',' << o.adverse << ',' << o.inventory << ',' << o.hedges << ',' << o.fees << ',' << o.noise << ',' << o.fills << '\n';
      }
      const double fee = fees[p / specs.size()];
      std::printf("%-8s %-34s %8.1f %7.1f | %8.1f %8.1f %9.1f %7.1f %7.1f | %6.1f %7.1f %6.0f %9.0f ",
                  fee == fee ? std::to_string(fee).c_str() : "config", specs[p % specs.size()].empty() ? "(as configured)" : specs[p % specs.size()].c_str(), s.pnl,
                  std::sqrt(std::max(0.0, sq - s.pnl * s.pnl) * copies / std::max(1, copies - 1)), s.spread, s.adverse, s.inventory, s.hedges, s.fees,
                  s.noise, s.dd, s.fills, s.volume);
      for (size_t i = 0; i < n; ++i) if (base.instruments[i].in.quote) std::printf(" %.0f%%/%.0f%% (%.1f)", 100 * s.mean_abs[i], 100 * s.at_limit[i], s.inst_pnl[i]);
      std::printf("\n%-8s %-34s edge per 10k traded after 1/10/60/300 s, before fees:", "", "");
      for (int z = 0; z < 4; ++z) std::printf(" %.2f", s.volume > 0 ? 1e4 * s.markout[z] / s.volume : 0.0);
      std::printf("%s\n", worst > 0.01 ? "   WARNING: parts do not add up" : "");
    }
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "amm_attrib: %s\n", e.what());
    return 1;
  }
}
