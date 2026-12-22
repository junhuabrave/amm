#!/usr/bin/env python3
"""The app on live or recorded market data: paper trading only.

    python3 app/serve.py --config config/binance_perp.ini \\
        --feed "python3 feeds/binance_ws.py --perp BTCUSDT ETHUSDT"
    python3 app/serve.py --config config/sim.ini --replay data/sim.csv --speed 10
    # then open http://127.0.0.1:8765

Runs amm_run, pipes the feed into it, and shows its snapshots on the same page
as the in-browser simulation. Strategy changes made on the page are written
into the event stream, so --record keeps them and a replay repeats them.

There is no path from here to a real order: amm_run is started without
--orders, so orders are matched in-process. The server listens on 127.0.0.1
only and refuses control requests that do not carry the page's own token.
"""
import argparse
import collections
import hmac
import json
import os
import re
import secrets
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TOKEN = secrets.token_urlsafe(24)


class Session:
    def __init__(self, a):
        self.dir = tempfile.mkdtemp(prefix="amm-app-")
        self.kill_file = os.path.join(self.dir, "KILL")
        fifo = os.path.join(self.dir, "ui")
        os.mkfifo(fifo)
        cmd = [a.amm_run, "--config", a.config, "--ui", fifo, "--kill-file", self.kill_file, "--status", "60"]
        if a.record:
            cmd += ["--record", a.record]
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, text=True, bufsize=1)
        self.feed = None
        if a.feed:
            self.feed = subprocess.Popen(shlex.split(a.feed), stdout=subprocess.PIPE, text=True, bufsize=1, cwd=ROOT)
        self.write_lock = threading.Lock()
        self.cond = threading.Condition()
        self.history = collections.deque(maxlen=1200)  # (sequence number, snapshot line)
        self.seq = 0
        self.ended = False
        self.args = a
        for f, x in ((self.read_ui, (fifo,)), (self.pump, ())):
            threading.Thread(target=f, args=x, daemon=True).start()

    def send(self, line):
        with self.write_lock:
            self.proc.stdin.write(line if line.endswith("\n") else line + "\n")
            self.proc.stdin.flush()

    def pump(self):
        try:
            if self.feed:
                for line in self.feed.stdout:
                    self.send(line)
            else:
                first = start = None
                with open(self.args.replay) as f:
                    for line in f:
                        ts = line.split(",", 1)[0]
                        if ts.isdigit() and int(ts) > 0:
                            if first is None:
                                first, start = int(ts), time.monotonic()
                            wait = (int(ts) - first) * 1e-9 / self.args.speed - (time.monotonic() - start)
                            if wait > 0.002:
                                time.sleep(wait)
                        self.send(line)
        except (BrokenPipeError, ValueError):
            pass
        with self.write_lock:
            try:
                self.proc.stdin.close()
            except BrokenPipeError:
                pass

    def read_ui(self, fifo):
        with open(fifo) as f:
            for line in f:
                with self.cond:
                    self.seq += 1
                    self.history.append((self.seq, line.strip()))
                    self.cond.notify_all()
        with self.cond:
            self.ended = True
            self.cond.notify_all()

    def after(self, seq, timeout):
        with self.cond:
            if self.seq <= seq and not self.ended:
                self.cond.wait(timeout)
            return [x for x in self.history if x[0] > seq], self.ended

    def stop(self):
        for p in (self.feed, self.proc):
            if p and p.poll() is None:
                p.send_signal(signal.SIGTERM)


def control_line(body):
    """An 'S' event from a request, or ValueError. One line, no smuggled events."""
    sym, spec = body.get("sym"), body.get("spec")
    if not isinstance(sym, str) or not isinstance(spec, str):
        raise ValueError("sym and spec must be strings")
    if not re.fullmatch(r"[^,\r\n]{1,80}", sym) or not re.fullmatch(r"[a-z0-9_=.+\- ]{1,400}", spec):
        raise ValueError("malformed sym or spec")
    return "0,S,%s,%s" % (sym, spec)


def handler(session, catalog, port):
    hosts = {"127.0.0.1:%d" % port, "localhost:%d" % port}

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def reply(self, code, body, kind="application/json"):
            data = body if isinstance(body, bytes) else body.encode()
            self.send_response(code)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            if self.headers.get("Host") not in hosts:  # DNS rebinding
                return self.reply(403, "{}")
            if self.path == "/":
                with open(os.path.join(HERE, "index.html"), encoding="utf-8") as f:
                    page = f.read()
                tag = "<script>window.AMM_LIVE=%s</script>" % json.dumps({"token": TOKEN, "catalog": catalog}).replace("<", "\\u003c")
                page = page.replace('<script src="engine.js"></script>', tag)
                return self.reply(200, page, "text/html; charset=utf-8")
            if self.path == "/stream":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                seq = 0
                try:
                    while True:
                        new, ended = session.after(seq, 10)
                        for seq, line in new:
                            self.wfile.write(("data: %s\n\n" % line).encode())
                        if ended:
                            self.wfile.write(b"event: end\ndata: {}\n\n")
                            return
                        if not new:
                            self.wfile.write(b": waiting\n\n")
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    return
            self.reply(404, "{}")

        def do_POST(self):
            if self.headers.get("Host") not in hosts or not hmac.compare_digest(self.headers.get("X-Token") or "", TOKEN):
                return self.reply(403, "{}")
            try:
                n = int(self.headers.get("Content-Length") or 0)
                if not 0 < n <= 4096:
                    raise ValueError("bad length")
                body = json.loads(self.rfile.read(n))
                if self.path == "/strategy":
                    session.send(control_line(body))
                elif self.path == "/kill":
                    open(session.kill_file, "w").close()
                else:
                    return self.reply(404, "{}")
            except (ValueError, AttributeError) as e:
                return self.reply(400, json.dumps({"error": str(e)}))
            except BrokenPipeError:
                return self.reply(409, json.dumps({"error": "the session has ended"}))
            self.reply(200, "{}")

    return H


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", required=True)
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--feed", help="command that prints normalised events")
    src.add_argument("--replay", help="recorded session to play back")
    ap.add_argument("--speed", type=float, default=1.0, help="replay speed, times real time")
    ap.add_argument("--record", help="journal events and strategy changes to this file")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--amm-run", default=os.path.join(ROOT, "build", "amm_run"))
    a = ap.parse_args()
    if a.speed <= 0:
        ap.error("--speed must be > 0")
    catalog = json.loads(subprocess.check_output([a.amm_run, "--strategies"]))
    session = Session(a)
    server = ThreadingHTTPServer(("127.0.0.1", a.port), handler(session, catalog, a.port))
    server.daemon_threads = True
    print("open http://127.0.0.1:%d  (paper trading; Ctrl-C stops)" % a.port, file=sys.stderr)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        session.stop()


if __name__ == "__main__":
    main()
