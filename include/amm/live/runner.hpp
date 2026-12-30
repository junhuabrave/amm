// Drives the engine from a stream of normalised events, with orders going to
// either venue:
//
//   paper    (default) a PaperVenue matches them in-process against the market
//            data. Live use pipes events in from a venue adapter; replay reads
//            a recorded file, and re-runs give identical results.
//   gateway  (RunnerOptions::orders set) order lines go to a gateway process
//            that sends them to the venue and writes execution reports back
//            into the event stream (gateway.hpp).
//
// Every order passes the pre-trade RiskGate first, in both modes. In gateway
// mode the runner also: waits for the gateway's "ready" before quoting; takes
// over positions the venue reports at startup; trips the kill switch on a
// position mismatch with the venue, a gateway going down, the engine's loss
// limit or a kill file appearing; filters our own resting orders out of the
// displayed book; and writes a state snapshot for the reconciler.
#pragma once
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <istream>
#include <map>
#include <ostream>
#include <string>
#include <vector>

#include "amm/live/config.hpp"
#include "amm/live/events.hpp"
#include "amm/live/gateway.hpp"
#include "amm/live/paper.hpp"
#include "amm/live/risk_gate.hpp"
#include "amm/snapshot.hpp"

namespace amm::live {

struct RunnerOptions {
  double status_every_s = 0.0;     // 0 = no periodic status
  double timer_s = 0.1;
  std::ostream* record = nullptr;  // journal of every event received
  std::ostream* log = nullptr;     // status lines and fills
  bool log_fills = false;
  // gateway mode
  std::ostream* orders = nullptr;  // order lines to the gateway; null = paper
  std::string kill_file;           // halt as soon as this file exists
  std::ostream* ui = nullptr;      // market, quote, position and fill snapshots (JSON lines) for the app
  double ui_every_s = 0.25;
  std::ostream* state = nullptr;   // state snapshots (JSON lines) for the reconciler
  double state_every_s = 1.0;
  // Health metrics in Prometheus text format, replaced as a whole on every
  // write so that a scraper never reads half a file. Empty = off.
  std::string metrics_file;
  double metrics_every_s = 15.0;   // market time
  double stale_after_s = 5.0;      // a book older than this is not a market to quote on
  double position_tolerance = 1e-9;  // venue vs own position, units
  // A venue position report can arrive before the fill that explains it
  // (Binance sends account and order updates separately), so only a
  // mismatch lasting this long stops trading.
  double position_grace_s = 3.0;
};

class Runner {
 public:
  Runner(const LiveConfig& cfg, RunnerOptions opt)
      : opt_(opt), paper_(cfg.paper_latency_s),
        gate_(opt.orders ? static_cast<Venue*>(&gw_) : static_cast<Venue*>(&paper_), cfg.risk),
        eng_(cfg.engine, &gate_) {
    build_engine(cfg, eng_);
    const size_t n = eng_.instruments();
    paper_.resize(n);
    paper_.set_post_only(cfg.paper_post_only);
    std::vector<double> maxq(n), mult(n);
    std::vector<std::string> feeds(n);
    for (size_t i = 0; i < n; ++i) {
      maxq[i] = cfg.instruments[i].max_order_qty > 0 ? cfg.instruments[i].max_order_qty : cfg.instruments[i].in.max_pos;
      mult[i] = cfg.instruments[i].in.mult;
      feeds[i] = cfg.instruments[i].feed;
      maker_fee_.push_back(cfg.instruments[i].maker_fee);
      taker_fee_.push_back(cfg.instruments[i].taker_fee);
    }
    gate_.resize(n, maxq, mult);
    gw_.attach(opt.orders, feeds);
    tops_.assign(n, TopOfBook{});
    acct_.assign(n, Account{});
    venue_pos_.assign(n, kNaN);
    mismatch_since_.assign(n, -1);
    for (size_t i = 0; i < n; ++i) {
      if (by_feed_.count(cfg.instruments[i].feed))
        throw std::runtime_error("feed symbol used twice: " + cfg.instruments[i].feed);
      by_feed_[cfg.instruments[i].feed] = static_cast<InstrumentId>(i);
    }
    paper_.set_fill_handler([this](const Fill& f) { on_fill(f); });
    paper_.set_cancel_handler([this](InstrumentId i, OrderId o) { on_done(i, o); });
  }

  bool gateway_mode() const { return opt_.orders != nullptr; }

  void run(std::istream& in) {
    std::string line;
    MdEvent ev;
    while (std::getline(in, line)) {
      if (parse_event(line, ev)) on_event(ev);
      else if (!line.empty() && line[0] != '#') ++bad_lines_;
    }
  }

  void on_event(const MdEvent& ev) {
    if (opt_.record) *opt_.record << format_event(ev) << '\n';
    if (ev.type == 'S') { change_strategy(ev.sym, ev.text); return; }
    const bool report = ev.type == 'A' || ev.type == 'F' || ev.type == 'D' || ev.type == 'G';
    InstrumentId id = kNoInstrument;
    if (!report) {
      const auto it = by_feed_.find(ev.sym);
      if (it == by_feed_.end()) { ++unknown_; return; }
      id = it->second;
    } else if (!gateway_mode()) {
      return;  // execution reports in a journal replayed on paper: not ours
    }
    if (first_ts_ < 0) first_ts_ = ev.ts;
    now_ = std::max(now_, ev.ts);
    ++events_;
    if (!opt_.metrics_file.empty()) count_ready_time();
    gate_.set_time(now_);
    if (warm_ && !gateway_mode()) paper_.on_time(now_);
    switch (ev.type) {
      case 'B': {
        TopOfBook t{ev.a, ev.c, ev.b, ev.d, now_};
        tops_[id] = t;
        gate_.set_reference(id, t.mid());
        if (!warm_) { try_start(); break; }
        if (gateway_mode() && !loopback_) {
          // Own orders are part of the displayed size; take them out. If we
          // are the whole touch, the next level is unknown from top of book,
          // and passing the book on would let fair value follow our own quote.
          const double ob = gw_.own_at(id, Side::Buy, t.bid), oa = gw_.own_at(id, Side::Sell, t.ask);
          t.bid_sz -= ob; t.ask_sz -= oa;
          if ((ob > 0 && t.bid_sz <= 1e-12) || (oa > 0 && t.ask_sz <= 1e-12)) { ++alone_at_touch_; break; }
        } else {
          paper_.on_book(id, t);  // the market may run over our resting quotes first
        }
        eng_.on_book(id, t);
        break;
      }
      case 'T':
        if (warm_ && !gateway_mode()) paper_.on_trade(id, ev.a, ev.b, ev.c);
        if (warm_) eng_.on_trade(id, ev.a, ev.b, ev.c > 0 ? Side::Buy : Side::Sell, now_);
        break;
      case 'C':
        if (warm_) eng_.on_composite(id, ev.a, now_);
        else pending_composite_[id] = ev.a;
        break;
      case 'A': gw_.on_ack(parse_id(ev.sym)); break;
      case 'F': {
        Fill f;
        if (gw_.on_fill(parse_id(ev.sym), ev.a, ev.b, now_, f, ev.c > 0)) on_fill(f);
        break;
      }
      case 'D': {
        InstrumentId inst;
        const OrderId oid = parse_id(ev.sym);
        if (gw_.on_done(oid, inst)) on_done(inst, oid);
        if (ev.text.rfind("rejected", 0) == 0) ++venue_rejects_;
        break;
      }
      case 'P':
        if (!gateway_mode()) break;
        venue_pos_[id] = ev.a;
        break;
      case 'G':
        if (ev.sym == "ready") gw_ready_ = true;
        else if (ev.sym == "loopback") loopback_ = true;  // dry run: our orders are not in the market's book
        else if (ev.sym == "down" && warm_) trip("gateway down");
        if (!warm_) try_start();
        break;
      default: break;
    }
    if (!opt_.metrics_file.empty() && now_ >= next_metrics_) {
      write_metrics_file();
      next_metrics_ = now_ + ns(opt_.metrics_every_s);
    }
    if (!warm_) return;
    if (eng_.halted() && !gate_.killed()) trip("engine loss limit");
    if (gateway_mode()) check_positions();
    if (now_ >= next_timer_) {
      eng_.on_timer(now_);
      next_timer_ = now_ + ns(opt_.timer_s);
      const double v = pnl();  // drawdown sampled on the timer clock
      peak_pnl_ = std::max(peak_pnl_, v);
      max_dd_ = std::max(max_dd_, peak_pnl_ - v);
      if (!opt_.kill_file.empty() && !gate_.killed()) {
        std::error_code ec;
        if (std::filesystem::exists(opt_.kill_file, ec)) trip("kill file " + opt_.kill_file);
      }
    }
    if (opt_.ui && now_ >= next_ui_) {
      write_ui(*opt_.ui);
      next_ui_ = now_ + ns(opt_.ui_every_s);
    }
    if (opt_.state && now_ >= next_state_) {
      write_state(*opt_.state);
      next_state_ = now_ + ns(opt_.state_every_s);
    }
    if (opt_.status_every_s > 0 && opt_.log && now_ >= next_status_) {
      status(*opt_.log);
      next_status_ = now_ + ns(opt_.status_every_s);
    }
  }

  // From an 'S' event. A bad request is reported and changes nothing: it must
  // never stop a session. `sym` is an instrument, its feed symbol, or "*".
  std::string change_strategy(const std::string& sym, const std::string& spec) {
    std::string err = "unknown instrument '" + sym + "'";
    if (sym == "*") err = eng_.set_strategy_all(spec);
    else
      for (size_t i = 0; i < eng_.instruments(); ++i) {
        const InstrumentId id = static_cast<InstrumentId>(i);
        const auto f = by_feed_.find(sym);
        if (eng_.instrument(id).symbol == sym || (f != by_feed_.end() && f->second == id)) {
          err = eng_.set_strategy(id, spec);
          break;
        }
      }
    last_error_ = err;
    if (opt_.log) *opt_.log << "strategy " << sym << ": " << (err.empty() ? spec : "REFUSED, " + err) << '\n';
    return err;
  }

  // Stop trading: no new orders, cancel everything resting.
  void trip(const std::string& why) {
    if (gate_.killed()) return;
    gate_.kill(why);
    if (!eng_.halted()) eng_.halt();
    if (gateway_mode()) gw_.kill(why);
    if (opt_.log) *opt_.log << "KILL: " << why << '\n';
  }

  // Mark-to-market P&L from the runner's own account of the fills, valued at
  // the market mid (engine fair value for instruments without a book).
  double pnl() const {
    double v = 0.0;
    for (size_t i = 0; i < acct_.size(); ++i) v += inst_pnl(static_cast<InstrumentId>(i));
    return v;
  }
  double inst_pnl(InstrumentId i) const {
    const double mark = tops_[i].valid() ? tops_[i].mid() : (warm_ ? eng_.fair(i) : 0.0);
    return acct_[i].cash + (acct_[i].pos != 0.0 ? acct_[i].pos * eng_.instrument(i).mult * mark : 0.0);
  }
  double position(InstrumentId i) const { return acct_[i].pos; }
  double peak_position(InstrumentId i) const { return acct_[i].peak; }  // largest |position| reached
  uint64_t fills() const { return fills_; }
  double volume() const { return volume_; }
  double fees() const { return fees_; }  // paid (negative: rebates received); already in pnl()
  double max_drawdown() const { return max_dd_; }  // of P&L sampled every timer_s
  uint64_t events() const { return events_; }
  bool warm() const { return warm_; }
  double elapsed_s() const { return first_ts_ < 0 ? 0.0 : secs(now_ - first_ts_); }
  Engine& engine() { return eng_; }
  const Engine& engine() const { return eng_; }
  RiskGate& gate() { return gate_; }
  const RiskGate& gate() const { return gate_; }
  const PaperVenue& venue() const { return paper_; }
  const GatewayVenue& gateway() const { return gw_; }
  uint64_t orders_sent() const { return gateway_mode() ? gw_.orders_sent() : paper_.orders_sent(); }
  uint64_t cancels_sent() const { return gateway_mode() ? gw_.cancels_sent() : paper_.cancels_sent(); }
  uint64_t alone_at_touch() const { return alone_at_touch_; }

  void status(std::ostream& os) const {
    os << std::fixed << std::setprecision(1) << "[t+" << elapsed_s() << "s] pnl " << std::setprecision(2) << pnl()
       << "  risk " << eng_.risk() << "  fills " << fills_ << (eng_.halted() ? "  HALTED" : "") << '\n';
  }

  void write_ui(std::ostream& os) {
    SnapshotView v;
    v.t = elapsed_s();
    v.pnl = pnl();
    v.halted = eng_.halted() || gate_.killed();
    v.error = gate_.killed() ? gate_.kill_reason() : last_error_;
    for (size_t i = 0; i < acct_.size(); ++i) {
      v.inst_pnl.push_back(inst_pnl(static_cast<InstrumentId>(i)));
      v.inst_fills.push_back(acct_[i].fills);
    }
    write_snapshot(os, eng_, v, tape_);
    os << std::endl;
    tape_.clear();
  }

  // One JSON line: what the engine believes it holds and has resting.
  void write_state(std::ostream& os) const {
    os << std::setprecision(12) << "{\"ts\":" << now_ << ",\"killed\":" << (gate_.killed() ? "true" : "false")
       << ",\"pnl\":" << pnl() << ",\"positions\":{";
    for (size_t i = 0; i < acct_.size(); ++i)
      os << (i ? "," : "") << '"' << eng_.instrument(i).symbol << "\":" << acct_[i].pos;
    os << "},\"open\":[";
    bool first = true;
    if (gateway_mode())
      for (const auto& [oid, o] : gw_.orders()) {
        if (o.ioc) continue;
        os << (first ? "" : ",") << "{\"id\":" << oid << ",\"sym\":\"" << eng_.instrument(o.inst).symbol
           << "\",\"side\":\"" << (o.side == Side::Buy ? 'B' : 'S') << "\",\"px\":" << o.px << ",\"left\":" << o.left
           << ",\"acked\":" << (o.acked ? "true" : "false") << '}';
        first = false;
      }
    os << "]}\n";
    os.flush();
  }

  // Share of session time in which the engine could quote: started, not
  // killed, and every order-book instrument with a book no older than
  // `stale_after_s`. Counted only when metrics are on.
  double session_s() const { return secs(session_ns_); }
  double ready_s() const { return secs(ready_ns_); }

  // Prometheus text format. Values follow market time only, so a replay
  // writes the same file as the session it was recorded from.
  void write_metrics(std::ostream& os) const {
    const auto head = [&](const char* name, const char* type, const char* help) {
      os << "# HELP " << name << ' ' << help << "\n# TYPE " << name << ' ' << type << '\n';
    };
    const auto one = [&](const char* name, const char* type, const char* help, double v) {
      head(name, type, help);
      os << name << "{service=\"amm\"} " << v << '\n';
    };
    const auto each = [&](const char* name, const char* type, const char* help, auto value) {
      head(name, type, help);
      for (size_t i = 0; i < acct_.size(); ++i)
        os << name << "{service=\"amm\",instrument=\"" << label(eng_.instrument(static_cast<InstrumentId>(i)).symbol)
           << "\"} " << value(static_cast<InstrumentId>(i)) << '\n';
    };
    os << std::setprecision(15);
    one("amm_session_seconds_total", "counter", "Market time since the first event.", session_s());
    one("amm_ready_seconds_total", "counter", "Session time in which the engine could quote on fresh books.", ready_s());
    one("amm_up", "gauge", "1 while started and not killed.", warm_ && !gate_.killed() ? 1 : 0);
    one("amm_last_event_timestamp_seconds", "gauge", "Venue time of the last event.", secs(now_));
    one("amm_events_total", "counter", "Market and execution events handled.", static_cast<double>(events_));
    one("amm_bad_lines_total", "counter", "Input lines that could not be parsed.", static_cast<double>(bad_lines_));
    one("amm_orders_total", "counter", "Orders sent to the venue or the paper matcher.", static_cast<double>(orders_sent()));
    one("amm_cancels_total", "counter", "Cancels sent.", static_cast<double>(cancels_sent()));
    one("amm_fills_total", "counter", "Fills received.", static_cast<double>(fills_));
    one("amm_pnl", "gauge", "Marked P&L net of fees, account currency.", pnl());
    one("amm_max_drawdown", "gauge", "Largest fall in P&L from its peak.", max_dd_);
    each("amm_position", "gauge", "Position in units.", [&](InstrumentId i) { return position(i); });
    each("amm_book_age_seconds", "gauge", "Age of the last book; -1 before the first.",
         [&](InstrumentId i) { return tops_[i].valid() ? secs(now_ - tops_[i].ts) : -1.0; });
    head("amm_pretrade_refusals_total", "counter", "Orders refused by the pre-trade gate, by reason.");
    for (int r = 1; r < static_cast<int>(Reject::Count); ++r)
      os << "amm_pretrade_refusals_total{service=\"amm\",reason=\"" << reject_name(static_cast<Reject>(r)) << "\"} "
         << gate_.rejected(static_cast<Reject>(r)) << '\n';
  }

  // A disk problem is reported once and never stops a session.
  void write_metrics_file() {
    if (opt_.metrics_file.empty()) return;
    const std::string tmp = opt_.metrics_file + ".tmp";
    std::ofstream f(tmp, std::ios::trunc);
    write_metrics(f);
    f.close();
    std::error_code ec;
    if (f) std::filesystem::rename(tmp, opt_.metrics_file, ec);
    if ((!f || ec) && !metrics_failed_ && opt_.log) *opt_.log << "metrics: cannot write " << opt_.metrics_file << '\n';
    metrics_failed_ = !f || ec;
  }

  void summary(std::ostream& os) const {
    os << "\nsession: " << std::fixed << std::setprecision(1) << elapsed_s() << " s of market data, " << events_
       << " events (" << unknown_ << " for unknown symbols, " << bad_lines_ << " unparsable lines)\n";
    if (!warm_) {
      os << "engine never started:";
      if (gateway_mode() && !gw_ready_) os << " the gateway never reported ready;";
      os << " no book received yet for";
      for (size_t i = 0; i < tops_.size(); ++i)
        if (eng_.instrument(i).proto == Protocol::Clob && !tops_[i].valid()) os << " [" << eng_.instrument(i).symbol << "]";
      os << '\n';
      return;
    }
    const EngineStats& st = eng_.stats();
    os << (gateway_mode() ? "venue P&L " : "paper P&L ") << std::setprecision(2) << pnl() << " (net of fees paid "
       << fees_ << ")   fills " << fills_
       << " (hedges " << st.hedge_fills << ")   volume " << std::setprecision(0) << volume_ << "   orders "
       << orders_sent() << "   cancels " << cancels_sent() << std::setprecision(1) << " ("
       << orders_sent() / std::max(1e-9, elapsed_s()) << " orders/s)"
       << (gate_.killed() ? "   KILLED: " + gate_.kill_reason() : "") << '\n';
    if (gate_.rejected_total() || gate_.ioc_self_cross()) {
      os << "pre-trade refusals:";
      for (int r = 1; r < static_cast<int>(Reject::Count); ++r)
        if (gate_.rejected(static_cast<Reject>(r))) os << ' ' << reject_name(static_cast<Reject>(r)) << ' ' << gate_.rejected(static_cast<Reject>(r));
      if (gate_.ioc_self_cross()) os << "   hedges crossing our own quote " << gate_.ioc_self_cross();
      os << '\n';
    }
    if (!gateway_mode() && paper_.post_only_rejects())
      os << "post-only quotes rejected for taking liquidity: " << paper_.post_only_rejects() << '\n';
    if (gateway_mode())
      os << "gateway: venue rejects " << venue_rejects_ << "   unknown reports " << gw_.unknown_reports()
         << "   overfills " << gw_.overfills() << "   book updates held (alone at touch) " << alone_at_touch_ << '\n';
    os << '\n';
    os << std::left << std::setw(22) << "instrument" << std::right << std::setw(12) << "position" << std::setw(12) << "peak |pos|" << std::setw(8)
       << "fills" << std::setw(14) << "P&L" << std::setw(14) << "mkt bid" << std::setw(14) << "mkt ask"
       << std::setw(14) << "our bid" << std::setw(14) << "our ask" << '\n';
    for (size_t i = 0; i < acct_.size(); ++i) {
      const InstrumentId id = static_cast<InstrumentId>(i);
      const Quote q = eng_.make_quote(id);
      os << std::left << std::setw(22) << eng_.instrument(id).symbol << std::right << std::setprecision(4)
         << std::setw(12) << acct_[i].pos << std::setw(12) << acct_[i].peak << std::setw(8) << acct_[i].fills << std::setprecision(2) << std::setw(14)
         << inst_pnl(id) << std::setprecision(6) << std::defaultfloat;
      auto px = [&](bool on, double v) { os << std::setw(14); if (on) os << v; else os << "-"; };
      px(tops_[i].valid(), tops_[i].bid); px(tops_[i].valid(), tops_[i].ask);
      px(q.bid_on, q.bid); px(q.ask_on, q.ask);
      os << std::fixed << '\n';
    }
  }

 private:
  struct Account { double pos = 0.0, cash = 0.0, peak = 0.0, fees = 0.0; uint64_t fills = 0; };

  // Adds the time since the previous event, judged by the state it was spent
  // in: call before the new event changes anything. A silent feed therefore
  // counts as ready only until its books go stale.
  void count_ready_time() {
    if (counted_to_ < 0) counted_to_ = now_;
    session_ns_ += now_ - counted_to_;
    if (warm_ && !gate_.killed()) {
      TimeNs until = now_;
      for (size_t i = 0; i < tops_.size(); ++i)
        if (eng_.instrument(static_cast<InstrumentId>(i)).proto == Protocol::Clob)
          until = std::min(until, tops_[i].ts + ns(opt_.stale_after_s));
      ready_ns_ += std::max<TimeNs>(0, until - counted_to_);
    }
    counted_to_ = now_;
  }
  static std::string label(const std::string& s) {
    std::string out;
    for (char c : s) {
      if (c == '\\' || c == '"') out += '\\';
      if (c == '\n') out += "\\n"; else out += c;
    }
    return out;
  }

  static OrderId parse_id(const std::string& s) { return std::strtoull(s.c_str(), nullptr, 10); }

  // Venue-reported positions against our own, after the grace period.
  void check_positions() {
    for (size_t i = 0; i < acct_.size(); ++i) {
      const double v = venue_pos_[i];
      if (!(v == v) || std::fabs(v - acct_[i].pos) <= opt_.position_tolerance) { mismatch_since_[i] = -1; continue; }
      if (mismatch_since_[i] < 0) mismatch_since_[i] = now_;
      if (now_ - mismatch_since_[i] >= ns(opt_.position_grace_s) && !gate_.killed())
        trip("position mismatch on " + eng_.instrument(static_cast<InstrumentId>(i)).symbol + ": venue " +
             std::to_string(v) + ", ours " + std::to_string(acct_[i].pos));
    }
  }

  // The engine starts once every order-book instrument has a market, so no
  // instrument is ever priced off a configured (stale) factor level. In
  // gateway mode the gateway must also be ready (it has cancelled leftover
  // orders and reported positions); those positions are taken over first.
  void try_start() {
    for (size_t i = 0; i < tops_.size(); ++i)
      if (eng_.instrument(i).proto == Protocol::Clob && !tops_[i].valid()) return;
    if (gateway_mode() && !gw_ready_) return;
    warm_ = true;
    eng_.start(now_);
    for (size_t i = 0; i < tops_.size(); ++i) {
      const double q = venue_pos_[i];
      if (!(q == q) || q == 0.0) continue;
      const double mark = tops_[i].valid() ? tops_[i].mid() : eng_.fair(static_cast<InstrumentId>(i));
      eng_.seed_position(static_cast<InstrumentId>(i), q, mark);
      acct_[i].pos = q;
      acct_[i].peak = std::fabs(q);
      acct_[i].cash = -q * mark * eng_.instrument(i).mult;
      if (opt_.log) *opt_.log << "taking over position " << eng_.instrument(i).symbol << ' ' << q << " at " << mark << '\n';
    }
    next_timer_ = now_ + ns(opt_.timer_s);
    next_status_ = now_ + ns(opt_.status_every_s);
    next_state_ = now_;
    if (!gateway_mode()) paper_.on_time(now_);
    for (int pass = 0; pass < 2; ++pass)  // factor reference markets first
      for (size_t i = 0; i < tops_.size(); ++i) {
        const Instrument& in = eng_.instrument(i);
        if (in.proto != Protocol::Clob || (in.ref_for_factor != kNoFactor) != (pass == 0)) continue;
        TopOfBook t = tops_[i];
        t.ts = now_;
        if (!gateway_mode()) paper_.on_book(static_cast<InstrumentId>(i), t);
        eng_.on_book(static_cast<InstrumentId>(i), t);
      }
    for (const auto& [id, px] : pending_composite_) eng_.on_composite(id, px, now_);
    pending_composite_.clear();
  }

  void on_done(InstrumentId i, OrderId o) {
    gate_.on_done(o);
    if (warm_) eng_.on_cancel_done(i, o);
  }

  void on_fill(const Fill& f) {
    gate_.on_fill(f.oid, f.qty);
    Account& a = acct_[f.inst];
    const double mult = eng_.instrument(f.inst).mult;
    a.pos += sgn(f.side) * f.qty;
    a.peak = std::max(a.peak, std::fabs(a.pos));
    a.cash -= sgn(f.side) * f.qty * f.px * mult;
    const double fee = (f.taker ? taker_fee_[f.inst] : maker_fee_[f.inst]) * f.qty * f.px * mult;
    a.cash -= fee;
    a.fees += fee;
    fees_ += fee;
    ++a.fills;
    ++fills_;
    if (opt_.ui && tape_.size() < 200) tape_.push_back({elapsed_s(), f.inst, f.side, f.px, f.qty, f.hedge});
    volume_ += f.qty * f.px * mult;
    if (opt_.log && opt_.log_fills)
      *opt_.log << "fill " << eng_.instrument(f.inst).symbol << (f.side == Side::Buy ? " BUY " : " SELL ") << f.qty
                << " @ " << f.px << (f.hedge ? " (hedge)" : "") << '\n';
    if (warm_) eng_.on_fill(f);
  }

  RunnerOptions opt_;
  PaperVenue paper_;
  GatewayVenue gw_;
  RiskGate gate_;
  Engine eng_;
  std::map<std::string, InstrumentId> by_feed_;
  std::map<InstrumentId, double> pending_composite_;
  std::vector<TopOfBook> tops_;
  std::vector<Account> acct_;
  std::vector<double> venue_pos_;
  std::vector<TimeNs> mismatch_since_;
  TimeNs now_ = 0, first_ts_ = -1, next_timer_ = 0, next_status_ = 0, next_state_ = 0, next_ui_ = 0, next_metrics_ = 0;
  TimeNs counted_to_ = -1, session_ns_ = 0, ready_ns_ = 0;
  std::vector<TapeFill> tape_;
  std::string last_error_;
  bool warm_ = false, gw_ready_ = false, loopback_ = false, metrics_failed_ = false;
  uint64_t events_ = 0, unknown_ = 0, bad_lines_ = 0, fills_ = 0, venue_rejects_ = 0, alone_at_touch_ = 0;
  double volume_ = 0.0, peak_pnl_ = 0.0, max_dd_ = 0.0, fees_ = 0.0;
  std::vector<double> maker_fee_, taker_fee_;
};

}  // namespace amm::live
