// Runs strategies side by side on the reference simulated market and ranks
// them. Every strategy sees the identical market for each seed, so the paired
// difference to the first one is far less noisy than the P&L itself.
//
//   amm_compare [--seeds N] [--duration S] ["SPEC" ...]
//   amm_compare "glft" "glft + guard" "touch improve=2 + imbalance"
//
// Without specs it runs every registered base strategy at its defaults.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "amm/sim/scenario.hpp"

using namespace amm;
using namespace amm::sim;

int main(int argc, char** argv) {
  int seeds = 8;
  double duration = 1800.0;
  std::vector<std::string> specs;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--seeds") && i + 1 < argc) seeds = std::max(1, std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--duration") && i + 1 < argc) duration = std::atof(argv[++i]);
    else if (argv[i][0] == '-') { std::printf("usage: amm_compare [--seeds N] [--duration S] [\"SPEC\" ...]\n"); return 2; }
    else specs.push_back(argv[i]);
  }
  if (specs.empty())
    for (const auto& d : strategies().all())
      if (!d->overlay) specs.push_back(d->name);
  for (const auto& s : specs) {
    std::string err;
    if (!make_strategy(s, err)) { std::fprintf(stderr, "amm_compare: %s\n", err.c_str()); return 2; }
  }
  const Universe u = default_universe();
  struct Row { std::string spec; std::vector<double> pnl; double dd = 0, risk = 0, fills = 0, sniped = 0, hedge = 0; };
  std::vector<Row> rows;
  for (const auto& spec : specs) {
    Row r{spec, {}, 0, 0, 0, 0, 0};
    for (int s = 1; s <= seeds; ++s) {
      SimConfig sc;
      sc.seed = static_cast<uint64_t>(s);
      sc.duration_s = duration;
      Sim sim(u, sc);
      Engine eng(EngineConfig{}, &sim);
      build_engine(u, eng);
      eng.set_strategy_all(spec);
      sim.attach(&eng);
      const SimResult x = sim.run();
      r.pnl.push_back(x.pnl);
      r.dd += x.max_drawdown / seeds;
      r.fills += static_cast<double>(x.fills) / seeds;
      r.sniped += x.sniped_loss / seeds;
      r.hedge += x.hedge_cost / seeds;
      r.risk += eng.stats().risk_integral / std::max(1e-9, eng.stats().risk_time) / seeds;
    }
    rows.push_back(std::move(r));
  }
  const auto mean = [](const std::vector<double>& v) { double m = 0; for (double x : v) m += x; return m / static_cast<double>(v.size()); };
  const auto se = [&](const std::vector<double>& v) {
    if (v.size() < 2) return 0.0;
    const double m = mean(v); double s = 0;
    for (double x : v) s += (x - m) * (x - m);
    return std::sqrt(s / static_cast<double>(v.size() - 1) / static_cast<double>(v.size()));
  };
  const std::vector<double> ref = rows[0].pnl;
  const std::string ref_name = rows[0].spec;
  std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) { return mean(a.pnl) > mean(b.pnl); });
  size_t w = 8;
  for (const auto& r : rows) w = std::max(w, r.spec.size());
  std::printf("%d seeds x %.0f simulated seconds, identical market per seed; difference is to '%s', +/- one standard error\n\n",
              seeds, duration, ref_name.c_str());
  std::printf("%-*s %10s %20s %9s %9s %8s %9s %10s\n", static_cast<int>(w), "strategy", "mean P&L", "difference", "max DD", "avg risk", "fills", "sniped", "hedge cost");
  for (const auto& r : rows) {
    std::vector<double> d;
    for (size_t i = 0; i < ref.size(); ++i) d.push_back(r.pnl[i] - ref[i]);
    std::printf("%-*s %10.0f %+11.0f +/- %5.0f %9.0f %9.1f %8.0f %9.0f %10.0f\n", static_cast<int>(w), r.spec.c_str(),
                mean(r.pnl), mean(d), se(d), r.dd, r.risk, r.fills, r.sniped, r.hedge);
  }
  std::printf("\nThe simulator's world is built from the same model family as the engine: use it to find\n"
              "broken ideas cheaply, then judge on recorded sessions (amm_sweep --set engine.strategy=...).\n");
  return 0;
}
