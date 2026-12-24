#!/usr/bin/env bash
# Records a run, replays it, and diffs the digests bit-for-bit; then does the
# same with an injected bug and checks it reproduces at the same event index.
set -euo pipefail
BIN=${1:?tcreplay binary}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
dig() { sed -E 's/.*"digest":"([0-9a-f]+)".*/\1/'; }
fail_at() { sed -E 's/.*"failed_at":(-?[0-9]+).*/\1/'; }

R=$("$BIN" record --out "$T/a.log" --orders 300000 --feed 150000 --seed 11)
P=$("$BIN" replay --in "$T/a.log")
echo "record: $R"; echo "replay: $P"
# The market-data book must really be populated, or equal digests prove nothing.
FEED=$(echo "$P" | tail -n 1)
echo "$FEED" | grep -Eq '"feed_resting":[1-9][0-9]*,' || { echo "feed book is empty: $FEED"; exit 1; }
echo "$FEED" | grep -q '"feed_rejected":0}' || { echo "feed orders were rejected: $FEED"; exit 1; }
R=$(echo "$R" | head -n 1); P=$(echo "$P" | head -n 1)
[ "$(echo "$R" | dig)" = "$(echo "$P" | dig)" ] || { echo "DIGEST MISMATCH"; exit 1; }
[ "$(echo "$R" | fail_at)" = "-1" ] || { echo "clean run failed an invariant"; exit 1; }
cmp "$T/a.log" "$T/a.log"

RB=$("$BIN" record --out "$T/b.log" --orders 300000 --feed 150000 --seed 11 --inject-bug --check-every 100)
PB=$("$BIN" replay --in "$T/b.log" --inject-bug --check-every 100)
PF=$("$BIN" replay --in "$T/b.log" --check-every 100)
RB=$(echo "$RB" | head -n 1); PB=$(echo "$PB" | head -n 1); PF=$(echo "$PF" | head -n 1)
echo "record+bug: $RB"; echo "replay+bug: $PB"; echo "replay fixed: $PF"
[ "$(echo "$RB" | fail_at)" != "-1" ] || { echo "bug never triggered"; exit 1; }
[ "$(echo "$RB" | fail_at)" = "$(echo "$PB" | fail_at)" ] || { echo "BUG DID NOT REPRODUCE AT SAME INDEX"; exit 1; }
[ "$(echo "$RB" | dig)" = "$(echo "$PB" | dig)" ] || { echo "BUG RUN DIGEST MISMATCH"; exit 1; }
[ "$(echo "$PF" | fail_at)" = "-1" ] || { echo "fixed replay still fails"; exit 1; }
echo "OK: replay bit-exact; injected bug reproduces at event $(echo "$RB" | fail_at)"
