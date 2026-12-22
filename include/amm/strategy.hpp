// The strategy plug-in point.
//
// A strategy decides WHERE and HOW MUCH to quote. It does not decide whether
// that is allowed: the engine rounds to the tick, keeps quotes passive, and
// applies the quoting obligation, position limit, risk limit and kill switch
// to whatever comes back. A broken strategy can lose edge, not breach a limit.
//
// Strategies are written as a chain and configured in text:
//
//     glft gamma=0.05 + imbalance weight=0.3 + guard sigmas=6
//     ^ base: sets the two prices  ^ overlays: adjust them, in order
//
// To add one: derive from Strategy, describe its parameters, register it.
// The config files, amm_sweep, amm_compare and the app's controls all read the
// registry, so nothing else needs editing. See docs/STRATEGIES.md.
#pragma once
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "amm/core.hpp"

namespace amm {

// Everything the engine knows about one instrument at this instant. Prices
// are in instrument price units, sigma in price units per sqrt(second).
struct QuoteCtx {
  const Instrument& in;
  const TopOfBook& top;
  TimeNs now;
  double fair;        // cross-asset fair value
  double sigma;       // total price volatility
  double pos;         // net position, units
  double own_pos;     // position from quoting only (hedges excluded)
  double A, k;        // fill intensity A*exp(-k*distance), learned online
  double adverse;     // measured adverse selection per fill (>= 0)
  double w_self, w_skew;  // portfolio risk terms, factor-space closed form
  // engine-wide settings
  double gamma, tox_coef, skew_cap;
  bool adapt_tox, portfolio_skew;

  double clip() const { return in.quote_size * in.mult; }        // currency-effective clip
  double clips_held() const { return own_pos / in.quote_size; }  // signed inventory in clips
  double tox() const { return adapt_tox ? tox_coef * adverse : 0.0; }
};

// What a strategy wants. Raw prices: the engine does the rounding. Sizes are
// multiples of the instrument's quote_size. NaN price or size <= 0 = no quote.
struct Intent {
  double bid = kNaN, ask = kNaN;
  double bid_size = 1.0, ask_size = 1.0;
  double half = 0.0, skew = 0.0;  // for display only

  void around(double fair, double h, double s) {
    half = h; skew = s;
    bid = fair - h - s;
    ask = fair + h - s;
  }
  void shift(double d) { bid += d; ask += d; }
  void pull() { bid_size = ask_size = 0.0; }
};

class Strategy {
 public:
  virtual ~Strategy() = default;
  // Base strategies fill `q`; overlays modify what the stages before them set.
  // Const: it is also called to inspect quotes, so state changes belong in the hooks.
  virtual void quote(const QuoteCtx& c, Intent& q) const = 0;
  // Optional hooks, for strategies that keep state (one object per instrument).
  virtual void on_book(const QuoteCtx&) {}
  virtual void on_trade(const QuoteCtx&, double /*px*/, double /*qty*/, Side /*aggressor*/) {}
  virtual void on_fill(const QuoteCtx&, const Fill&) {}
  virtual bool wants_trades() const { return false; }
};

struct ParamDef {
  std::string name;
  double def, lo, hi;
  std::string help;
};

// Parameter values in the order of the strategy's ParamDefs.
class Params {
 public:
  explicit Params(const std::vector<ParamDef>& defs) : defs_(&defs) {
    for (const auto& d : defs) v_.push_back(d.def);
  }
  double operator[](const char* name) const {
    for (size_t i = 0; i < v_.size(); ++i)
      if ((*defs_)[i].name == name) return v_[i];
    std::abort();  // a strategy asked for a parameter it never declared: a bug in the strategy
  }
  // Returns an error message, empty when fine.
  std::string set(const std::string& name, const std::string& text) {
    for (size_t i = 0; i < v_.size(); ++i) {
      const ParamDef& d = (*defs_)[i];
      if (d.name != name) continue;
      char* e = nullptr;
      const double x = std::strtod(text.c_str(), &e);
      if (text.empty() || *e != '\0' || !std::isfinite(x)) return name + ": not a number: '" + text + "'";
      if (x < d.lo || x > d.hi)
        return name + " = " + text + " is outside [" + num(d.lo) + ", " + num(d.hi) + "]";
      v_[i] = x;
      return "";
    }
    return "unknown parameter '" + name + "'";
  }

 private:
  static std::string num(double x) {
    char b[32];
    std::snprintf(b, sizeof b, "%g", x);
    return b;
  }
  const std::vector<ParamDef>* defs_;
  std::vector<double> v_;
};

struct StrategyDef {
  std::string name;
  bool overlay = false;
  std::string help;
  std::vector<ParamDef> params;
  std::function<std::unique_ptr<Strategy>(const Params&)> make;
};

class StrategyRegistry {
 public:
  // Returns false (and changes nothing) if the name is taken.
  bool add(StrategyDef d) {
    if (find(d.name)) return false;
    defs_.push_back(std::make_unique<StrategyDef>(std::move(d)));
    return true;
  }
  const StrategyDef* find(const std::string& name) const {
    for (const auto& d : defs_)
      if (d->name == name) return d.get();
    return nullptr;
  }
  const std::vector<std::unique_ptr<StrategyDef>>& all() const { return defs_; }

 private:
  std::vector<std::unique_ptr<StrategyDef>> defs_;  // pointers stay valid as it grows
};

inline StrategyRegistry& strategies();  // built-ins are registered on first use (strategies.hpp)

// Stages applied in order.
class Chain final : public Strategy {
 public:
  void add(std::unique_ptr<Strategy> s) { v_.push_back(std::move(s)); }
  void quote(const QuoteCtx& c, Intent& q) const override { for (auto& s : v_) s->quote(c, q); }
  void on_book(const QuoteCtx& c) override { for (auto& s : v_) s->on_book(c); }
  void on_trade(const QuoteCtx& c, double px, double qty, Side a) override {
    for (auto& s : v_) s->on_trade(c, px, qty, a);
  }
  void on_fill(const QuoteCtx& c, const Fill& f) override { for (auto& s : v_) s->on_fill(c, f); }
  bool wants_trades() const override {
    for (auto& s : v_) if (s->wants_trades()) return true;
    return false;
  }

 private:
  std::vector<std::unique_ptr<Strategy>> v_;
};

// Parse "base k=v ... + overlay k=v ...". On error returns null and sets `err`.
// No exceptions, so it also builds for WebAssembly.
inline std::unique_ptr<Strategy> make_strategy(const std::string& spec, std::string& err) {
  std::vector<std::vector<std::string>> stages(1);
  for (size_t i = 0; i < spec.size();) {
    if (std::isspace(static_cast<unsigned char>(spec[i]))) { ++i; continue; }
    size_t j = i;
    while (j < spec.size() && !std::isspace(static_cast<unsigned char>(spec[j]))) ++j;
    const std::string tok = spec.substr(i, j - i);
    if (tok == "+") stages.emplace_back();
    else stages.back().push_back(tok);
    i = j;
  }
  auto chain = std::make_unique<Chain>();
  for (size_t s = 0; s < stages.size(); ++s) {
    if (stages[s].empty()) { err = "empty strategy stage in '" + spec + "'"; return nullptr; }
    const std::string& name = stages[s][0];
    const StrategyDef* d = strategies().find(name);
    if (!d) { err = "unknown strategy '" + name + "'"; return nullptr; }
    if (d->overlay != (s > 0)) {
      err = d->overlay ? "'" + name + "' is an overlay: put a base strategy before it"
                       : "'" + name + "' is a base strategy: it can only come first";
      return nullptr;
    }
    Params p(d->params);
    for (size_t i = 1; i < stages[s].size(); ++i) {
      const size_t eq = stages[s][i].find('=');
      if (eq == std::string::npos) { err = name + ": expected key=value, got '" + stages[s][i] + "'"; return nullptr; }
      const std::string e = p.set(stages[s][i].substr(0, eq), stages[s][i].substr(eq + 1));
      if (!e.empty()) { err = name + ": " + e; return nullptr; }
    }
    chain->add(d->make(p));
  }
  return chain;
}

}  // namespace amm
