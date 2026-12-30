#!/bin/sh
# Prove the package itself, not a rebuild: unpack it, run paper sessions on a
# recorded simulated market, and check what must hold before anyone uses it.
set -eu
PKG=$(realpath "$1")
OBJECTIVE=$(sed -n 's/^ *availability: *\([0-9.]*\).*/\1/p' factory.yaml)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
tar -C "$WORK" -xzf "$PKG"
cd "$WORK/amm"
echo "package built from $(cat VERSION)"
./build/amm_record_sim --out market.csv --seed 11 --duration 600

run() { ./build/amm_run --config config/sim.ini --replay market.csv "$@"; }
run --metrics first.prom > first.txt
run --metrics second.prom > second.txt
cmp first.prom second.prom || { echo "FAILED: two replays of one market report different metrics"; exit 1; }
cmp first.txt second.txt || { echo "FAILED: two replays of one market differ"; exit 1; }
FILLS=$(sed -n 's/.*   fills \([0-9]*\) .*/\1/p' first.txt)
[ "${FILLS:-0}" -gt 0 ] || { echo "FAILED: the engine did not trade"; cat first.txt; exit 1; }
echo "replay is repeatable, $FILLS fills"

value() { sed -n "s/^$1{service=\"amm\"} //p" "$2"; }
awk -v good="$(value amm_ready_seconds_total first.prom)" -v all="$(value amm_session_seconds_total first.prom)" -v want="$OBJECTIVE" \
  'BEGIN { if (all <= 0) { print "FAILED: no session time measured"; exit 1 }
           got = 100 * good / all; printf "service level %.3f%%, objective %s%%\n", got, want
           if (got < want) { print "FAILED: below the objective in factory.yaml"; exit 1 } }'

touch KILL
run --kill-file KILL --metrics killed.prom > killed.txt
grep -q "KILLED: kill file" killed.txt || { echo "FAILED: the kill file did not stop trading"; cat killed.txt; exit 1; }
[ "$(value amm_up killed.prom)" = 0 ] || { echo "FAILED: metrics still say up after the kill"; exit 1; }
STOPPED=$(sed -n 's/.*   fills \([0-9]*\) .*/\1/p' killed.txt)
[ "$STOPPED" -lt "$FILLS" ] || { echo "FAILED: still trading after the kill"; exit 1; }
echo "kill switch stops trading ($STOPPED fills instead of $FILLS)"
