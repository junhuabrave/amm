// The engine and its market simulator behind a C interface, compiled to
// WebAssembly for the app's in-browser simulation (app/build_wasm.sh).
// Text goes in and out through one shared buffer.
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "amm/sim/scenario.hpp"
#include "amm/snapshot.hpp"

#define EXPORT(name) __attribute__((export_name(#name))) extern "C"

using namespace amm;
using namespace amm::sim;

namespace {
const Universe& universe() { static const Universe u = default_universe(); return u; }

// One market with one engine in it. Several can run at once: the app runs a
// benchmark next to the live session, and the comparison runs many.
struct Desk {
  Sim sim;
  Engine eng;
  std::vector<TapeFill> tape;
  std::vector<uint64_t> fills;
  double peak = 0.0, max_dd = 0.0;
  explicit Desk(uint64_t seed)
      : sim(universe(), [&] { SimConfig c; c.seed = seed; return c; }()), eng(EngineConfig{}, &sim),
        fills(universe().insts.size(), 0) {
    build_engine(universe(), eng);
    sim.attach(&eng);
    sim.on_mm_fill = [this](TimeNs t, InstrumentId i, Side s, double px, double qty, bool hedge) {
      ++fills[i];
      if (tape.size() == 60) tape.erase(tape.begin());
      tape.push_back({secs(t), i, s, px, qty, hedge});
    };
  }
};
std::vector<std::unique_ptr<Desk>> g_desks;
std::string g_out;
char g_in[4096];
const char* out(std::string s) { g_out = std::move(s); return g_out.c_str(); }
Desk* desk(int h) { return h >= 0 && h < static_cast<int>(g_desks.size()) ? g_desks[h].get() : nullptr; }
}  // namespace

EXPORT(input) char* amm_input() { return g_in; }
EXPORT(catalog) const char* amm_catalog() { std::ostringstream o; write_catalog(o); return out(o.str()); }

// Opens a desk quoting with the strategy in the input buffer; -1 if it is invalid.
EXPORT(open_desk) int amm_open(double seed) {
  auto d = std::make_unique<Desk>(static_cast<uint64_t>(seed));
  if (!d->eng.set_strategy_all(g_in).empty()) return -1;
  d->sim.begin();
  for (size_t i = 0; i < g_desks.size(); ++i)
    if (!g_desks[i]) { g_desks[i] = std::move(d); return static_cast<int>(i); }
  g_desks.push_back(std::move(d));
  return static_cast<int>(g_desks.size()) - 1;
}
EXPORT(close_desk) void amm_close(int h) { if (desk(h)) g_desks[h].reset(); }

// inst < 0: every instrument. Returns an error message, empty when fine.
EXPORT(set_strategy) const char* amm_set_strategy(int h, int inst) {
  Desk* d = desk(h);
  if (!d) return out("no such desk");
  return out(inst < 0 ? d->eng.set_strategy_all(g_in) : d->eng.set_strategy(static_cast<InstrumentId>(inst), g_in));
}
EXPORT(advance) void amm_advance(int h, double until_s) {
  Desk* d = desk(h);
  if (!d) return;
  d->sim.advance(ns(until_s));
  const double v = d->sim.mm_pnl();
  d->peak = std::max(d->peak, v);
  d->max_dd = std::max(d->max_dd, d->peak - v);
}
EXPORT(pnl) double amm_pnl(int h) { return desk(h) ? desk(h)->sim.mm_pnl() : 0.0; }
EXPORT(max_dd) double amm_max_dd(int h) { return desk(h) ? desk(h)->max_dd : 0.0; }
EXPORT(fills) double amm_fills(int h) { return desk(h) ? static_cast<double>(desk(h)->eng.stats().fills) : 0.0; }
EXPORT(kill) void amm_kill(int h) { if (desk(h)) desk(h)->eng.halt(); }
EXPORT(shock) void amm_shock(int h, int factor, double sds) {
  if (desk(h)) desk(h)->sim.shock(static_cast<FactorId>(factor), sds * universe().factors[factor].jump_sd);
}
EXPORT(snapshot) const char* amm_snapshot(int h) {
  Desk* d = desk(h);
  if (!d) return out("null");
  SnapshotView v;
  v.t = d->sim.now_s();
  v.pnl = d->sim.mm_pnl();
  v.halted = d->eng.halted();
  v.inst_fills = d->fills;
  for (size_t i = 0; i < d->eng.instruments(); ++i) v.inst_pnl.push_back(d->sim.inst_pnl(static_cast<InstrumentId>(i)));
  std::ostringstream o;
  write_snapshot(o, d->eng, v, d->tape);
  d->tape.clear();
  return out(o.str());
}
