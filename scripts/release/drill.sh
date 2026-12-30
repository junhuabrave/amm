#!/bin/sh
# Rollback drill: can the previous version take over from this one, using the
# configuration and market journal that this one leaves behind?
set -eu
PKG=$(realpath "$1")
PREV=$(git rev-parse HEAD^1)
WORK=$(mktemp -d)
trap 'git worktree remove --force "$WORK/prev" 2>/dev/null || true; rm -rf "$WORK"' EXIT
tar -C "$WORK" -xzf "$PKG"
NEW="$WORK/amm"
"$NEW/build/amm_record_sim" --out "$WORK/market.csv" --seed 5 --duration 120
"$NEW/build/amm_run" --config "$NEW/config/sim.ini" --replay "$WORK/market.csv" --record "$WORK/session.csv" > /dev/null

git worktree add -q --detach "$WORK/prev" "$PREV"
echo "previous version: $PREV"
cmake -S "$WORK/prev" -B "$WORK/prev/build" > /dev/null
cmake --build "$WORK/prev/build" --target amm_run -j > /dev/null
START=$(date +%s)
for c in config/*.ini; do  # every current config must still load
  "$WORK/prev/build/amm_run" --config "$NEW/$c" --replay /dev/null > /dev/null || { echo "FAILED: the previous version cannot read $c"; exit 1; }
done
"$WORK/prev/build/amm_run" --config "$NEW/config/sim.ini" --replay "$WORK/session.csv" > "$WORK/out.txt" \
  || { echo "FAILED: the previous version cannot replay this session"; exit 1; }
grep "paper P&L" "$WORK/out.txt"
echo "the previous version took over in $(($(date +%s) - START)) s, using current configs and this version's journal"
