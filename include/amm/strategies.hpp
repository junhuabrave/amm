// Built-in strategies: the common market-making recipes, each a few lines on
// top of the same fair value, risk book, fill estimation and hedging.
#pragma once
#include <algorithm>
#include <cmath>

#include "amm/quoter.hpp"
#include "amm/strategy.hpp"

namespace amm {

namespace strat {

inline double cap_skew(const QuoteCtx& c, double skew, double half) {
  return std::clamp(skew, -c.skew_cap * half, c.skew_cap * half);
}

// ---- base strategies --------------------------------------------------------

// Guéant-Lehalle-Fernandez-Tapia: stationary optimal quotes, with the skew on
// the whole portfolio's covariance when the engine has portfolio_skew on.
class GlftStrategy final : public Strategy {
 public:
  explicit GlftStrategy(double gamma = 0.0) : gamma_(gamma) {}
  void quote(const QuoteCtx& c, Intent& q) const override {
    const double gamma = gamma_ > 0 ? gamma_ : c.gamma, de = c.clip();
    const Glft g = glft(gamma, c.A, c.k, de);
    double self, skew;
    if (!c.portfolio_skew) {
      self = c.sigma * g.C;
      skew = c.sigma * g.C * c.own_pos * c.in.mult;
    } else {
      // w_* carry sqrt(gamma / 2) at the engine's gamma
      const double r = gamma_ > 0 ? std::sqrt(gamma_ / c.gamma) : 1.0;
      self = r * c.w_self + c.in.idio_vol * g.C;
      skew = r * c.w_skew + c.in.idio_vol * g.C * c.pos * c.in.mult;
    }
    const double half = g.base + 0.5 * de * self + c.in.fee + c.tox();
    q.around(c.fair, half, cap_skew(c, skew, half));
  }

 private:
  double gamma_;  // 0 = the engine's
};

// Avellaneda-Stoikov with a rolling horizon: reservation price
// fair - q*gamma*sigma^2*tau, half-spread gamma*sigma^2*tau/2 + ln(1+gamma/k)/gamma.
class AvellanedaStoikov final : public Strategy {
 public:
  AvellanedaStoikov(double gamma, double tau) : gamma_(gamma), tau_(tau) {}
  void quote(const QuoteCtx& c, Intent& q) const override {
    const double gamma = gamma_ > 0 ? gamma_ : c.gamma, xi = gamma * c.clip();
    const double risk = gamma * c.sigma * c.sigma * tau_;  // per effective unit held
    const double half = std::log1p(xi / c.k) / xi + 0.5 * risk * c.clip() + c.in.fee + c.tox();
    q.around(c.fair, half, cap_skew(c, risk * c.own_pos * c.in.mult, half));
  }

 private:
  double gamma_, tau_;
};

// Half-spread = a fraction of the market's; leans `lean` half-spreads per clip.
class FixedSpread final : public Strategy {
 public:
  FixedSpread(double frac, double lean, bool fees) : frac_(frac), lean_(lean), fees_(fees) {}
  void quote(const QuoteCtx& c, Intent& q) const override {
    const double half = std::max(0.5 * c.in.tick, frac_ * 0.5 * c.top.spread()) + (fees_ ? c.in.fee : 0.0);
    q.around(c.fair, half, lean_ > 0 ? cap_skew(c, lean_ * half * c.clips_held(), half) : 0.0);
  }

 private:
  double frac_, lean_;
  bool fees_;
};

// Half-spread = `mult` standard deviations of the price over `tau` seconds.
class VolSpread final : public Strategy {
 public:
  VolSpread(double mult, double tau, double lean) : m_(mult * std::sqrt(tau)), lean_(lean) {}
  void quote(const QuoteCtx& c, Intent& q) const override {
    const double half = std::max(0.5 * c.in.tick, m_ * c.sigma) + c.in.fee + c.tox();
    q.around(c.fair, half, cap_skew(c, lean_ * half * c.clips_held(), half));
  }

 private:
  double m_, lean_;
};

// Join the best price, or improve it by whole ticks, but never give up more
// than the minimum edge to fair value. The side that adds inventory backs off.
class Touch final : public Strategy {
 public:
  Touch(double improve, double edge, double lean) : improve_(std::round(improve)), edge_(edge), lean_(lean) {}
  void quote(const QuoteCtx& c, Intent& q) const override {
    const double step = c.top.spread() > (2.0 * improve_ + 0.5) * c.in.tick ? improve_ * c.in.tick : 0.0;
    const double edge = edge_ * c.in.tick + c.in.fee, back = lean_ * 0.5 * c.top.spread() * c.clips_held();
    q.bid = std::min(c.top.bid + step, c.fair - edge) - std::max(0.0, back);
    q.ask = std::max(c.top.ask - step, c.fair + edge) + std::max(0.0, -back);
    q.half = 0.5 * (q.ask - q.bid);
    q.skew = c.fair - 0.5 * (q.ask + q.bid);
  }

 private:
  double improve_, edge_, lean_;
};

// ---- overlays ---------------------------------------------------------------

// Exponential average on event time.
struct Ema {
  double v = 0.0;
  TimeNs ts = -1;
  void update(double x, TimeNs now, double tau) {
    if (ts < 0) v = x;
    else v += (1.0 - std::exp(-secs(now - ts) / tau)) * (x - v);
    ts = now;
  }
};

// Shift both quotes towards the heavier side of the book.
class Imbalance final : public Strategy {
 public:
  Imbalance(double w, double tau) : w_(w), tau_(tau) {}
  void on_book(const QuoteCtx& c) override {
    const double t = c.top.bid_sz + c.top.ask_sz;
    imb_.update(t > 0 ? (c.top.bid_sz - c.top.ask_sz) / t : 0.0, c.now, tau_);
  }
  void quote(const QuoteCtx& c, Intent& q) const override { q.shift(w_ * imb_.v * 0.5 * c.top.spread()); }

 private:
  double w_, tau_;
  Ema imb_;
};

// Shift both quotes in the direction of the recent move (negative: fade it).
class Trend final : public Strategy {
 public:
  Trend(double w, double tau) : w_(w), tau_(tau) {}
  void on_book(const QuoteCtx& c) override { avg_.update(c.top.mid(), c.now, tau_); }
  void quote(const QuoteCtx& c, Intent& q) const override {
    if (avg_.ts >= 0) q.shift(w_ * (c.top.mid() - avg_.v));
  }

 private:
  double w_, tau_;
  Ema avg_;
};

// Shift both quotes with the net aggressor flow, in half-spreads.
class Flow final : public Strategy {
 public:
  Flow(double w, double tau) : w_(w), tau_(tau) {}
  bool wants_trades() const override { return true; }
  void on_trade(const QuoteCtx& c, double, double qty, Side a) override {
    const double d = ts_ < 0 ? 0.0 : std::exp(-secs(c.now - ts_) / tau_);
    net_ = net_ * d + sgn(a) * qty;
    ts_ = c.now;
  }
  void quote(const QuoteCtx& c, Intent& q) const override {
    if (ts_ < 0) return;
    const double net = net_ * std::exp(-secs(c.now - ts_) / tau_);
    q.shift(w_ * 0.5 * c.top.spread() * std::tanh(net / (4.0 * c.in.quote_size)));
  }

 private:
  double w_, tau_, net_ = 0.0;
  TimeNs ts_ = -1;
};

// Shrink the size that adds inventory, linearly to nothing at max_clips.
class SizeSkew final : public Strategy {
 public:
  explicit SizeSkew(double max_clips) : max_(max_clips) {}
  void quote(const QuoteCtx& c, Intent& q) const override {
    const double x = c.clips_held() / max_;
    if (x > 0) q.bid_size *= std::max(0.0, 1.0 - x);
    else q.ask_size *= std::max(0.0, 1.0 + x);
  }

 private:
  double max_;
};

// Pull both quotes for a while after a move too large for the volatility.
class Guard final : public Strategy {
 public:
  Guard(double sigmas, double window, double pause) : n_(sigmas), win_(window), pause_(pause) {}
  void on_book(const QuoteCtx& c) override {
    const double m = c.top.mid();
    if (at_ < 0 || secs(c.now - at_) > win_) { at_ = c.now; ref_ = at_mid_ == at_mid_ ? at_mid_ : m; }
    if (std::fabs(m - ref_) > n_ * c.sigma * std::sqrt(win_) + c.top.spread()) {
      until_ = c.now + ns(pause_);
      at_ = c.now; ref_ = m;
    }
    at_mid_ = m;
  }
  void quote(const QuoteCtx& c, Intent& q) const override { if (c.now < until_) q.pull(); }

 private:
  double n_, win_, pause_, ref_ = 0.0, at_mid_ = kNaN;
  TimeNs at_ = -1, until_ = 0;
};

// Scale the distance between the two quotes.
class Widen final : public Strategy {
 public:
  explicit Widen(double by) : by_(by) {}
  void quote(const QuoteCtx&, Intent& q) const override {
    const double extra = (by_ - 1.0) * 0.5 * (q.ask - q.bid);
    q.bid -= extra; q.ask += extra; q.half += extra;
  }

 private:
  double by_;
};

inline void register_builtins(StrategyRegistry& r) {
  using P = const Params&;
  const ParamDef gamma{"gamma", 0, 0, 10, "risk aversion per unit of currency; 0 = the engine's"};
  const ParamDef lean{"lean", 0.2, 0, 2, "shift per clip of inventory, in half-spreads"};
  r.add({"glft", false, "Optimal stationary quotes; leans on the whole portfolio's risk", {gamma},
         [](P p) { return std::make_unique<GlftStrategy>(p["gamma"]); }});
  r.add({"avellaneda_stoikov", false, "Reservation price and spread from inventory, volatility and a rolling horizon",
         {gamma, {"tau", 30, 1, 600, "horizon, seconds"}},
         [](P p) { return std::make_unique<AvellanedaStoikov>(p["gamma"], p["tau"]); }});
  r.add({"fixed_spread", false, "A fixed share of the market's spread, leaning on inventory",
         {{"frac", 0.6, 0, 5, "our half-spread / market half-spread"}, lean},
         [](P p) { return std::make_unique<FixedSpread>(p["frac"], p["lean"], true); }});
  r.add({"vol_spread", false, "Spread proportional to volatility, leaning on inventory",
         {{"mult", 1, 0.1, 10, "standard deviations of price"}, {"tau", 2, 0.1, 120, "over this many seconds"}, lean},
         [](P p) { return std::make_unique<VolSpread>(p["mult"], p["tau"], p["lean"]); }});
  r.add({"touch", false, "Join or improve the best price while there is edge to fair value",
         {{"improve", 1, 0, 10, "ticks better than the best price"}, {"edge", 1, 0, 50, "minimum edge to fair, ticks"}, lean},
         [](P p) { return std::make_unique<Touch>(p["improve"], p["edge"], p["lean"]); }});
  r.add({"imbalance", true, "Lean towards the heavier side of the book",
         {{"weight", 0.3, -2, 2, "half-spreads at full imbalance"}, {"tau", 0.5, 0.01, 60, "averaging time, seconds"}},
         [](P p) { return std::make_unique<Imbalance>(p["weight"], p["tau"]); }});
  r.add({"trend", true, "Follow the recent move; a negative weight fades it",
         {{"weight", 0.2, -2, 2, "share of the move"}, {"tau", 5, 0.1, 600, "averaging time, seconds"}},
         [](P p) { return std::make_unique<Trend>(p["weight"], p["tau"]); }});
  r.add({"flow", true, "Lean with net aggressive buying or selling",
         {{"weight", 0.3, -2, 2, "half-spreads at one-way flow"}, {"tau", 3, 0.1, 120, "memory, seconds"}},
         [](P p) { return std::make_unique<Flow>(p["weight"], p["tau"]); }});
  r.add({"size_skew", true, "Shrink the size that would add inventory",
         {{"max_clips", 10, 1, 500, "clips held at which that side stops"}},
         [](P p) { return std::make_unique<SizeSkew>(p["max_clips"]); }});
  r.add({"guard", true, "Pull quotes after an outsized move",
         {{"sigmas", 6, 1, 50, "size of the move"}, {"window", 1, 0.05, 60, "measured over, seconds"},
          {"pause", 1, 0.1, 300, "stay out for, seconds"}},
         [](P p) { return std::make_unique<Guard>(p["sigmas"], p["window"], p["pause"]); }});
  r.add({"widen", true, "Scale the spread", {{"by", 1.5, 0.1, 20, "multiple of the spread"}},
         [](P p) { return std::make_unique<Widen>(p["by"]); }});
}

}  // namespace strat

inline StrategyRegistry& strategies() {
  static StrategyRegistry r = [] {
    StrategyRegistry x;
    strat::register_builtins(x);
    return x;
  }();
  return r;
}

}  // namespace amm
