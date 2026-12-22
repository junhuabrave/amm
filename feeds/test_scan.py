"""Offline tests of the market scanner, on a fake venue with a known answer.

    python3 feeds/test_scan.py
"""
import argparse
import math
import random
import unittest

import scan_markets as sm

# shaped like live responses captured 2026-12-22 (trimmed)
def info(sym, tick="0.000010", step="1", ctype="PERPETUAL", status="TRADING", quote="USDT"):
    return {"symbol": sym, "contractType": ctype, "status": status, "quoteAsset": quote,
            "filters": [{"filterType": "PRICE_FILTER", "tickSize": tick}, {"filterType": "LOT_SIZE", "stepSize": step},
                        {"filterType": "MIN_NOTIONAL", "notional": "5"}]}


class FakeVenue:
    """GOODUSDT: half-spread 10 bp, no impact. BADUSDT: 10 bp, but the price jumps 15 bp in the
    direction of each trade and stays there. BTCUSDT: 0.1 bp. THINUSDT: no volume."""
    SPREAD = {"GOODUSDT": 10, "BADUSDT": 10, "BTCUSDT": 0.1, "THINUSDT": 50}
    IMPACT = {"GOODUSDT": 0, "BADUSDT": 15, "BTCUSDT": 0, "THINUSDT": 0}

    def __init__(self):
        self.now, self.rnd = 1.7e9, random.Random(4)
        self.mid = {s: 100.0 for s in self.SPREAD}
        self.trades = {s: [] for s in self.SPREAD}

    def sleep(self, s):
        for _ in range(int(s * 2)):
            self.now += 0.5
            for x in self.mid:
                self.mid[x] *= 1 + self.rnd.gauss(0, 0.3e-4)
                if self.rnd.random() < 0.3:
                    side = self.rnd.choice((1, -1))
                    px = self.mid[x] * (1 + side * self.SPREAD[x] * 1e-4)
                    self.trades[x].append({"a": len(self.trades[x]), "p": repr(px), "q": "3", "T": int(self.now * 1e3), "m": side < 0})
                    self.mid[x] *= 1 + side * self.IMPACT[x] * 1e-4

    def get(self, path):
        self.now += 0.01
        name = path.split("?")[0]
        arg = dict(p.split("=") for p in path.split("?")[1].split("&")) if "?" in path else {}
        if name == "exchangeInfo":
            return {"symbols": [info(s) for s in self.SPREAD] + [info("OLDUSDT", status="SETTLING"), info("QUSDT", ctype="CURRENT_QUARTER")]}
        if name == "ticker/24hr":
            return [{"symbol": s, "quoteVolume": "1" if s == "THINUSDT" else "5e7"} for s in list(self.SPREAD) + ["OLDUSDT", "QUSDT"]]
        if name == "time":
            return {"serverTime": int(self.now * 1e3)}
        if name == "klines":
            return [[0, "1", "1", "1", repr(100 + (i % 2) * 0.1)] for i in range(500)]
        if name == "ticker/bookTicker":
            return [{"symbol": s, "bidPrice": repr(m * (1 - self.SPREAD[s] * 1e-4)), "askPrice": repr(m * (1 + self.SPREAD[s] * 1e-4)),
                     "bidQty": "10", "askQty": "20"} for s, m in self.mid.items()]
        t = self.trades[arg["symbol"]]
        if "fromId" in arg:
            return t[int(arg["fromId"]):][:int(arg["limit"])]
        return t[-int(arg["limit"]):]


class Scan(unittest.TestCase):
    def args(self, **k):
        d = dict(symbols=[], minutes=20, top=2, min_volume=10, quote=["USDT"], maker_fee=0.0002, clip=500, warmup=5)
        d.update(k)
        return argparse.Namespace(**d)

    def test_known_answers(self):
        v = FakeVenue()
        rows = {r["symbol"]: r for r in sm.scan(v.get, self.args(), clock=lambda: v.now, sleep=v.sleep)}
        self.assertEqual(set(rows), {"GOODUSDT", "BADUSDT", "BTCUSDT"})  # too thin, settling and dated ones are out
        g, b, r = rows["GOODUSDT"], rows["BADUSDT"], rows["BTCUSDT"]
        self.assertAlmostEqual(g["half_spread_bp"], 10, delta=0.05)
        self.assertLess(abs(g["net_bp"] - 8), 4 * g["se_bp"])     # 10 earned - 2 fee
        self.assertEqual(g["verdict"], "record it")
        self.assertLess(abs(b["net_bp"] + 7), 4 * b["se_bp"])     # same spread, run over: 10 - 15 - 2
        self.assertNotEqual(b["verdict"], "record it")
        self.assertLess(abs(r["net_bp"] + 1.9), 4 * r["se_bp"])
        self.assertIn("GOODUSDT", sm.table(list(rows.values()), 0.0002))

    def test_kept_by_hand(self):
        mids = [(float(t), 100.0 if t < 40 else 100.1) for t in range(0, 200)]
        m, _, n, _ = sm.kept(mids, [(1.0, 100.05, 1, 1)], 30, 500)    # sold at 100.05, mid 100 later
        self.assertAlmostEqual(m, 0.05 / 100.05 * 1e4)
        m, _, n, _ = sm.kept(mids, [(20.0, 100.05, 1, 1)], 30, 500)   # mid 100.1 later: lost
        self.assertAlmostEqual(m, -0.05 / 100.05 * 1e4)
        self.assertEqual(sm.kept(mids, [(190.0, 100, 1, 1)], 30, 500)[2], 0)  # no price that late: not used
        # a whale counts no more than a full clip
        a = sm.kept(mids, [(1.0, 100.05, 1e6, 1), (20.0, 100.05, 5, 1)], 30, 500)[0]
        self.assertAlmostEqual(a, 0.0, places=6)

    def test_trades_are_not_lost_or_repeated(self):
        v = FakeVenue()
        seen = []
        orig = sm.parse_agg
        sm.parse_agg = lambda p: (seen.extend((t["a"], t["p"]) for t in p) or orig(p))
        try:
            sm.scan(v.get, self.args(symbols=["GOODUSDT"], minutes=5), clock=lambda: v.now, sleep=v.sleep)
        finally:
            sm.parse_agg = orig
        ids = [a for a, _ in seen]
        self.assertGreater(len(ids), 50)
        self.assertEqual(ids, list(range(ids[0], ids[0] + len(ids))))

    def test_client_encodes_symbols_and_stops_when_limited(self):
        import io, urllib.error, urllib.request
        seen = []
        class Resp(io.BytesIO):
            headers = {"X-MBX-USED-WEIGHT-1M": "2000"}
        def ok(req, **k):
            seen.append(req.full_url)
            return Resp(b"[]")
        def limited(req, **k):
            raise urllib.error.HTTPError(req.full_url, 429, "slow down", {"Retry-After": "7"}, None)
        orig, naps = urllib.request.urlopen, []
        try:
            urllib.request.urlopen = ok
            self.assertEqual(sm.client(sleep=naps.append)("aggTrades?symbol=\u9f99\u867eUSDT&limit=5"), [])
            self.assertTrue(seen[0].endswith("aggTrades?symbol=%E9%BE%99%E8%99%BEUSDT&limit=5"))
            self.assertEqual(naps, [15])  # close to the limit: wait
            urllib.request.urlopen = limited
            with self.assertRaises(sm.RateLimited):
                sm.client()("time")
        finally:
            urllib.request.urlopen = orig

    def test_verdict_needs_evidence(self):
        self.assertEqual(sm.verdict(5, 1, 50, 20), "too few trades")
        self.assertEqual(sm.verdict(5, 1, 500, 20), "record it")
        self.assertEqual(sm.verdict(1, 1, 500, 20), "unclear")
        self.assertEqual(sm.verdict(-5, 1, 500, 20), "no")
        self.assertEqual(sm.verdict(5, math.nan, 500, 1), "too few trades")

    def test_starter_config(self):
        v = FakeVenue()
        text = sm.starter_config(v.get, ["GOODUSDT"], 500, 0.0002, 0.0005)
        self.assertIn("feed = BINANCE-PERP:GOODUSDT", text)
        self.assertIn("quote_size = 5\n", text)
        self.assertIn("max_pos = 100\n", text)
        self.assertIn("vol = 0.01290994449", text)  # 0.1 a minute / sqrt(60)


if __name__ == "__main__":
    unittest.main()
