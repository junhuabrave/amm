#!/usr/bin/env python3
"""Which Binance perpetuals could a market maker earn a living on?

    python3 feeds/scan_markets.py                       # 20 minutes, the 14 widest liquid markets
    python3 feeds/scan_markets.py --minutes 60 --maker-fee 0.0002 --csv data/scan.csv
    python3 feeds/scan_markets.py --config-for XYZUSDT > config/xyz.ini   # starter config to record with

A wide spread is not an edge: wide markets are usually wide because prices
run over whoever is quoting. So the scan measures what resting orders that
were actually hit went on to earn:

    kept(h) = the fill price against the mid price h seconds later

for every public trade, seen from the maker's side, in basis points (1 bp =
0.01%), averaged with each trade capped at --clip so one whale does not decide
the answer. Take the maker fee off and what is left is the average maker's
profit per unit traded. Error bars come from one-minute blocks, because trades
within a minute move together.

It is an average over all makers, including those at the front of the queue and
faster than you: read it as the best case, not a forecast. "record it" means
the market deserves a proper recording, nothing more.

Public REST data only: no account, no key, no orders. It stays well inside
Binance's request limit and stops if told to slow down.
"""
import argparse
import bisect
import csv
import math
import statistics
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import json

import common

BASE = "https://fapi.binance.com/fapi/v1"
HORIZONS = (5, 30, 60)
WEIGHT_PAUSE = 1600  # of 2400 a minute


class RateLimited(Exception):
    pass


def client(base=BASE, sleep=time.sleep):
    """GET returning parsed JSON; slows down on the venue's own usage counter."""
    def get(path):
        req = urllib.request.Request(base + "/" + urllib.parse.quote(path, safe="/?&="),  # some symbols are not ASCII
                                     headers={"User-Agent": common.USER_AGENT})
        try:
            with urllib.request.urlopen(req, timeout=10, context=common.ssl_context()) as r:
                used = int(r.headers.get("X-MBX-USED-WEIGHT-1M") or 0)
                body = json.loads(r.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            if e.code in (418, 429):
                raise RateLimited("Binance asked us to stop (HTTP %d); wait %s s before trying again"
                                  % (e.code, e.headers.get("Retry-After", "60"))) from e
            raise
        if used > WEIGHT_PAUSE:
            sleep(15)
        return body
    return get


def parse_markets(info, tickers, quotes, min_volume):
    """exchangeInfo + 24h tickers -> {symbol: {tick, step, min_notional, volume}} of liquid perpetuals."""
    vol = {t["symbol"]: float(t["quoteVolume"]) for t in tickers}
    out = {}
    for s in info["symbols"]:
        if not s["contractType"].endswith("PERPETUAL") or s["status"] != "TRADING" or s["quoteAsset"] not in quotes:
            continue
        if vol.get(s["symbol"], 0.0) < min_volume:
            continue
        f = {x["filterType"]: x for x in s["filters"]}
        out[s["symbol"]] = {"tick": float(f["PRICE_FILTER"]["tickSize"]), "step": float(f["LOT_SIZE"]["stepSize"]),
                            "min_notional": float(f.get("MIN_NOTIONAL", {}).get("notional", 5)), "volume": vol[s["symbol"]]}
    return out


def parse_books(payload, wanted):
    """bookTicker for all symbols -> {symbol: (mid, half-spread in bp, thinner side in USD)}"""
    out = {}
    for b in payload:
        if b["symbol"] in wanted:
            bid, ask = float(b["bidPrice"]), float(b["askPrice"])
            if 0 < bid < ask:
                out[b["symbol"]] = ((bid + ask) / 2, (ask - bid) / (ask + bid) * 1e4,
                                    min(bid * float(b["bidQty"]), ask * float(b["askQty"])))
    return out


def parse_agg(payload):
    """aggTrades -> [(seconds, price, qty, +1 buyer aggressor / -1 seller)], last id"""
    return [(t["T"] / 1e3, float(t["p"]), float(t["q"]), -1 if t["m"] else 1) for t in payload], \
        (payload[-1]["a"] if payload else None)


def kept(mids, trades, horizon, clip, max_gap=8.0, block=60.0):
    """Average earned by the maker side `horizon` seconds after a trade, bp, with its standard error.

    mids: [(seconds, mid)] in time order. Returns (mean, se, trades used, blocks used).
    """
    times = [m[0] for m in mids]
    blocks = {}
    used = 0
    for t, px, qty, side in trades:
        i = bisect.bisect_left(times, t + horizon)
        if i == len(times) or times[i] - (t + horizon) > max_gap:
            continue
        w = min(px * qty, clip)
        b = blocks.setdefault(int(t // block), [0.0, 0.0])
        b[0] += w * side * (px - mids[i][1]) / px * 1e4
        b[1] += w
        used += 1
    total = sum(b[1] for b in blocks.values())
    n = len(blocks)
    if total <= 0:
        return math.nan, math.nan, 0, 0
    m = sum(b[0] for b in blocks.values()) / total
    if n < 2:
        return m, math.nan, used, n
    var = sum((b[0] - m * b[1]) ** 2 for b in blocks.values()) / total ** 2 * n / (n - 1)
    return m, math.sqrt(var), used, n


def verdict(net, se, trades, blocks):
    if trades < 200 or blocks < 10 or not math.isfinite(se):
        return "too few trades"
    if net - 2 * se > 0:
        return "record it"
    if net + 2 * se < 0:
        return "no"
    return "unclear"


def scan(get, a, clock=time.time, sleep=time.sleep, log=lambda s: None):
    markets = parse_markets(get("exchangeInfo"), get("ticker/24hr"), a.quote, a.min_volume * 1e6)
    offset = get("time")["serverTime"] / 1e3 - clock()  # stamp books with the venue's clock, as trades are
    pre = {}
    for _ in range(a.warmup):
        for s, b in parse_books(get("ticker/bookTicker"), markets).items():
            pre.setdefault(s, []).append(b[1])
        sleep(2)
    half = {s: statistics.median(v) for s, v in pre.items()}
    ranked = sorted(half, key=half.get, reverse=True)
    fee = a.maker_fee * 1e4
    log("%d liquid markets; %d have a half-spread above the %.2f bp maker fee" % (len(half), sum(h > fee for h in half.values()), fee))
    pick = [s.upper() for s in a.symbols] or ranked[:a.top] + [s for s in ("BTCUSDT", "ETHUSDT") if s in half and s not in ranked[:a.top]]
    missing = [s for s in pick if s not in markets]
    if missing:
        raise SystemExit("not a trading perpetual above the volume floor: " + ", ".join(missing))
    mids = {s: [] for s in pick}
    quotes = {s: [] for s in pick}
    trades = {s: [] for s in pick}
    last = {}
    gaps = set()
    start = clock()
    end = start + a.minutes * 60
    next_trades = start
    book_at = -math.inf

    def books():
        nonlocal book_at
        book_at = clock()
        for s, b in parse_books(get("ticker/bookTicker"), mids).items():
            mids[s].append((clock() + offset, b[0]))
            quotes[s].append(b[1:])

    while clock() < end + max(HORIZONS) + 5:
        t0 = clock()
        books()
        if t0 >= next_trades and t0 < end + 30:
            next_trades = t0 + 30
            for s in pick:
                if clock() - book_at >= 2:
                    books()  # fetching trades takes a while on a slow link: keep the prices coming
                for page in range(4):
                    q = "aggTrades?symbol=%s&limit=1000" % s
                    rows, newest = parse_agg(get(q + ("&fromId=%d" % (last[s] + 1) if s in last else "")))
                    if newest is None:
                        break
                    first = s not in last
                    last[s] = newest
                    if first:
                        break  # the first page only sets the cursor
                    trades[s] += rows
                    if len(rows) < 1000:
                        break
                else:
                    gaps.add(s)
                    del last[s]  # too busy to follow every trade: resume from now, sampling
            log("%3.0f%%  %d trades" % (min(100, 100 * (clock() - start) / (a.minutes * 60)), sum(map(len, trades.values()))))
        sleep(max(0.0, 2 - (clock() - t0)))
    out = []
    for s in pick:
        k = {h: kept(mids[s], trades[s], h, a.clip) for h in HORIZONS}
        m, se, n, blocks = k[30]
        price = mids[s][-1][1] if mids[s] else math.nan
        out.append({"symbol": s, "volume_musd": markets[s]["volume"] / 1e6,
                    "half_spread_bp": statistics.median(q[0] for q in quotes[s]) if quotes[s] else math.nan,
                    "tick_bp": markets[s]["tick"] / price * 1e4, "touch_usd": statistics.median(q[1] for q in quotes[s]) if quotes[s] else math.nan,
                    "trades_min": len(trades[s]) / a.minutes, "kept_5s_bp": k[5][0], "kept_30s_bp": m, "kept_60s_bp": k[60][0],
                    "se_bp": se, "net_bp": m - fee, "verdict": verdict(m - fee, se, n, blocks), "sampled": s in gaps})
    out.sort(key=lambda r: -r["net_bp"] if math.isfinite(r["net_bp"]) else math.inf)
    return out


def table(rows, fee):
    lines = ["%-16s %9s %9s %7s %10s %9s | %7s %7s %7s | %16s  %s" % (
        "market", "vol $m/d", "half-spr", "tick", "at touch $", "trades/m", "5 s", "30 s", "60 s", "after fee +/- se", "verdict")]
    for r in rows:
        lines.append("%-16s %9.0f %9.2f %7.2f %10.0f %9.1f | %7.2f %7.2f %7.2f | %7.2f +/- %4.2f  %s%s" % (
            r["symbol"], r["volume_musd"], r["half_spread_bp"], r["tick_bp"], r["touch_usd"], r["trades_min"],
            r["kept_5s_bp"], r["kept_30s_bp"], r["kept_60s_bp"], r["net_bp"], r["se_bp"], r["verdict"], " (sampled)" if r["sampled"] else ""))
    lines += ["", "Prices in basis points. 5/30/60 s: what makers kept, on average, that long after being hit.",
              "After fee: the 30 s figure less a %.2f bp maker fee. Best case for a newcomer: it includes the" % (fee * 1e4),
              "fastest makers and the front of the queue. One scan is one mood of the market: repeat it at",
              "other hours, and expect about one false 'record it' in 40 markets tested."]
    return "\n".join(lines)


CONFIG = """; Starter config for {syms}, written by feeds/scan_markets.py --config-for.
; Tick, lot, sizes and vol come from the venue. A0 and k0 are PLACEHOLDERS:
; record a session, run amm_calibrate on it, and paste what it prints.
; maker_fee / taker_fee: put in your own tier's rates.

[engine]
strategy = glft + size_skew max_clips=10
gamma = 0.005
hedge_band = 15
risk_limit = 60
max_loss = 100
min_quote_life_ms = 30000
wait_cancel_ack = true
fees_in_quotes = true

[paper]
latency_ms = 50
post_only = true
"""


def starter_config(get, symbols, clip, maker_fee, taker_fee):
    markets = parse_markets(get("exchangeInfo"), get("ticker/24hr"), ("USDT", "USDC"), 0)
    books = parse_books(get("ticker/bookTicker"), set(symbols))
    text = CONFIG.format(syms=", ".join(symbols))
    for s in symbols:
        if s not in markets or s not in books:
            raise SystemExit("not a trading perpetual: " + s)
        m, (mid, half, _) = markets[s], books[s]
        closes = [float(k[4]) for k in get("klines?symbol=%s&interval=1m&limit=500" % s)]
        moves = [b - a for a, b in zip(closes, closes[1:])]
        vol = math.sqrt(sum(x * x for x in moves) / max(1, len(moves)) / 60)
        size = max(1, math.ceil(max(clip, 1.2 * m["min_notional"]) / mid / m["step"] - 1e-9)) * m["step"]
        num = lambda x: "%.10g" % x
        text += ("\n[factor {f}]\nlevel = {mid}\nvol = {vol}\n\n[instrument {s}-PERP]\nfeed = BINANCE-PERP:{s}\nclass = crypto_perp\n"
                 "maker_fee = {mf}\ntaker_fee = {tf}\ntick = {tick}\nlot = {lot}\nmult = 1\nquote_size = {q}\nmax_pos = {p}\n"
                 "A0 = 0.2\nk0 = {k}\npricer = linear {f}\nref_for = {f}\nhedges = {f}\n").format(
            f=s, s=s, mid=num(mid), vol=num(vol or m["tick"]), mf=num(maker_fee), tf=num(taker_fee), tick=num(m["tick"]), lot=num(m["step"]),
            q=num(size), p=num(20 * size), k="%.6g" % (1 / max(half * 1e-4 * mid, m["tick"] / 2)))
    return text


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("symbols", nargs="*", help="scan exactly these instead of the widest liquid ones")
    ap.add_argument("--minutes", type=float, default=20)
    ap.add_argument("--top", type=int, default=14, help="how many of the widest markets to follow (at most 25)")
    ap.add_argument("--min-volume", type=float, default=10, help="24 h volume floor, million USD")
    ap.add_argument("--quote", nargs="+", default=["USDT", "USDC"], help="quote currencies; your fee may differ between them")
    ap.add_argument("--maker-fee", type=float, default=0.0002, help="fraction of notional: 0.0002 = 0.02%%")
    ap.add_argument("--taker-fee", type=float, default=0.0005, help="only written into --config-for")
    ap.add_argument("--clip", type=float, default=500, help="your order size, USD")
    ap.add_argument("--csv", help="also write the table here")
    ap.add_argument("--config-for", nargs="+", metavar="SYMBOL", help="print a starter config for these markets and exit")
    a = ap.parse_args()
    a.warmup = 30
    if a.minutes <= 0 or not 1 <= a.top <= 25 or len(a.symbols) > 25:
        ap.error("--minutes must be positive, and at most 25 markets can be followed")
    get = client()
    try:
        if a.config_for:
            sys.stdout.write(starter_config(get, [s.upper() for s in a.config_for], a.clip, a.maker_fee, a.taker_fee))
            return
        rows = scan(get, a, log=lambda s: print(s, file=sys.stderr, flush=True))
    except RateLimited as e:
        raise SystemExit(str(e))
    except (urllib.error.URLError, OSError) as e:
        raise SystemExit("cannot reach Binance: %s" % e)
    except KeyboardInterrupt:
        raise SystemExit("stopped")
    print(table(rows, a.maker_fee))
    if a.csv:
        with open(a.csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(rows[0]))
            w.writeheader()
            w.writerows(rows)


if __name__ == "__main__":
    main()
