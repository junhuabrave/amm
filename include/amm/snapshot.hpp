// JSON views of an engine for the app. The browser simulator and the live
// paper-trading server produce exactly the same shape, so one page shows both.
#pragma once
#include <cmath>
#include <ostream>
#include <string>
#include <vector>

#include "amm/engine.hpp"

namespace amm {

struct TapeFill { double t; InstrumentId inst; Side side; double px, qty; bool hedge; };

// What the engine itself does not know: the clock and account of its host.
struct SnapshotView {
  double t = 0.0, pnl = 0.0;
  bool halted = false;
  std::string error;
  std::vector<double> inst_pnl;
  std::vector<uint64_t> inst_fills;
};

namespace json {
inline void str(std::ostream& os, const std::string& s) {
  os << '"';
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '"' || c == '\\') os << '\\' << ch;
    else if (c < 0x20) os << ' ';
    else os << ch;
  }
  os << '"';
}
inline void num(std::ostream& os, double x) {
  if (std::isfinite(x)) os << x;
  else os << "null";
}
}  // namespace json

inline const char* class_name(AssetClass c) {
  switch (c) {
    case AssetClass::Equity: return "Equity";
    case AssetClass::Option: return "Option";
    case AssetClass::Warrant: return "Warrant";
    case AssetClass::CryptoSpot: return "Crypto spot";
    case AssetClass::CryptoPerp: return "Crypto perpetual";
    case AssetClass::Future: return "Future";
    case AssetClass::CreditIndex: return "Credit index";
    default: return "Bond";
  }
}

inline void write_snapshot(std::ostream& os, const Engine& e, const SnapshotView& v,
                           const std::vector<TapeFill>& tape) {
  using json::num;
  using json::str;
  const auto old = os.precision(10);
  const EngineStats& st = e.stats();
  os << "{\"t\":" << v.t << ",\"pnl\":"; num(os, v.pnl);
  os << ",\"risk\":"; num(os, e.risk());
  os << ",\"risk_limit\":" << e.config().risk_limit << ",\"hedge_band\":" << e.config().hedge_band
     << ",\"halted\":" << (v.halted ? "true" : "false") << ",\"error\":"; str(os, v.error);
  os << ",\"spread_pnl\":"; num(os, st.spread_pnl);
  os << ",\"hedge_pnl\":"; num(os, st.hedge_pnl);
  os << ",\"fills\":" << st.fills << ",\"hedge_fills\":" << st.hedge_fills << ",\"orders\":" << st.orders
     << ",\"cancels\":" << st.cancels << ",\"factors\":[";
  for (size_t f = 0; f < e.factors().size(); ++f) {
    const FactorId id = static_cast<FactorId>(f);
    os << (f ? "," : "") << "{\"name\":"; str(os, e.factors().name(id));
    os << ",\"level\":"; num(os, e.factors().level(id));
    os << ",\"exposure\":"; num(os, e.factor_exposure(id));
    os << ",\"risk\":"; num(os, e.factor_exposure(id) * e.factors().vol(id));
    os << '}';
  }
  os << "],\"inst\":[";
  for (size_t i = 0; i < e.instruments(); ++i) {
    const InstrumentId id = static_cast<InstrumentId>(i);
    const Instrument& in = e.instrument(id);
    const TopOfBook& t = e.top(id);
    const auto b = e.resting(id, Side::Buy), a = e.resting(id, Side::Sell);
    os << (i ? "," : "") << "{\"sym\":"; str(os, in.symbol);
    os << ",\"cls\":\"" << class_name(in.cls) << "\",\"rfq\":" << (in.proto == Protocol::Rfq ? "true" : "false")
       << ",\"tick\":" << in.tick << ",\"clip\":" << in.quote_size << ",\"max\":" << in.max_pos;
    os << ",\"bid\":"; num(os, t.bid);
    os << ",\"ask\":"; num(os, t.ask);
    os << ",\"fair\":"; num(os, e.fair(id));
    os << ",\"qb\":"; num(os, b.qty > 0 ? b.px : kNaN);
    os << ",\"qa\":"; num(os, a.qty > 0 ? a.px : kNaN);
    os << ",\"pos\":"; num(os, e.position(id));
    os << ",\"pnl\":"; num(os, i < v.inst_pnl.size() ? v.inst_pnl[i] : 0.0);
    os << ",\"fills\":" << (i < v.inst_fills.size() ? v.inst_fills[i] : 0) << ",\"tox\":";
    num(os, e.toxicity(id).raw());
    os << ",\"strategy\":"; str(os, e.strategy_spec(id));
    os << '}';
  }
  os << "],\"tape\":[";
  for (size_t i = 0; i < tape.size(); ++i) {
    const TapeFill& f = tape[i];
    os << (i ? "," : "") << "[" << f.t << ',' << f.inst << ',' << (f.side == Side::Buy ? 1 : -1) << ',' << f.px << ','
       << f.qty << ',' << (f.hedge ? 1 : 0) << ']';
  }
  os << "]}";
  os.precision(old);
}

// Every registered strategy with its parameters: the app builds its controls from this.
inline void write_catalog(std::ostream& os) {
  os << '[';
  bool first = true;
  for (const auto& d : strategies().all()) {
    os << (first ? "" : ",") << "{\"name\":"; json::str(os, d->name);
    os << ",\"overlay\":" << (d->overlay ? "true" : "false") << ",\"help\":"; json::str(os, d->help);
    os << ",\"params\":[";
    for (size_t i = 0; i < d->params.size(); ++i) {
      const ParamDef& p = d->params[i];
      os << (i ? "," : "") << "{\"name\":"; json::str(os, p.name);
      os << ",\"def\":" << p.def << ",\"lo\":" << p.lo << ",\"hi\":" << p.hi << ",\"help\":"; json::str(os, p.help);
      os << '}';
    }
    os << "]}";
    first = false;
  }
  os << ']';
}

}  // namespace amm
