#!/bin/sh
# Prove the package itself, not a rebuild: unpack it, run paper sessions on a
# recorded simulated market, and check what must hold before anyone uses it.
set -eu
PKG=$(realpath "$1")
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
tar -C "$WORK" -xzf "$PKG"
cd "$WORK/amm"
echo "package built from $(cat VERSION)"
./build/amm_record_sim --out market.csv --seed 11 --duration 600

run() { ./build/amm_run --config config/sim.ini --replay market.csv "$@"; }
run > first.txt
run > second.txt
cmp first.txt second.txt || { echo "FAILED: two replays of one market differ"; exit 1; }
FILLS=$(sed -n 's/.*   fills \([0-9]*\) .*/\1/p' first.txt)
[ "${FILLS:-0}" -gt 0 ] || { echo "FAILED: the engine did not trade"; cat first.txt; exit 1; }
echo "replay is repeatable, $FILLS fills"

touch KILL
run --kill-file KILL > killed.txt
grep -q "KILLED: kill file" killed.txt || { echo "FAILED: the kill file did not stop trading"; cat killed.txt; exit 1; }
STOPPED=$(sed -n 's/.*   fills \([0-9]*\) .*/\1/p' killed.txt)
[ "$STOPPED" -lt "$FILLS" ] || { echo "FAILED: still trading after the kill"; exit 1; }
echo "kill switch stops trading ($STOPPED fills instead of $FILLS)"
