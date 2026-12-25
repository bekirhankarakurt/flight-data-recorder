#!/usr/bin/env bash
# End-to-end check of the fdr command line: record, inspect, export, replay,
# tear a write, recover. Usage: cli_smoke.sh /path/to/fdr
set -euo pipefail

fdr=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
rec=$work/rec

fail() { echo "FAIL: $*" >&2; exit 1; }

"$fdr" record "$rec" --start-us 1700000000000000 --rate 200 --count 3000 --segment-kib 64 \
  | grep -q '^recorded 3000 records' || fail "record"

"$fdr" info "$rec" | grep -q '^records:    3000$' || fail "info record count"
"$fdr" info "$rec" | grep -q '^segments:   2$' || fail "info segment count"

rows=$("$fdr" export "$rec" --from +1s --to +1.02s | wc -l)
[ "$rows" -eq 6 ] || fail "export window expected 6 lines (header + 5), got $rows"

"$fdr" export "$rec" --channel 1 -o "$work/ch1.csv" | grep -q 'exported 1000 records' \
  || fail "export channel filter"

"$fdr" export "$rec" --channel 1 --decode lat:i32,lon:i32,alt:i32 -o "$work/gps.csv" 2>"$work/gps.err" \
  | grep -q 'exported 1000 records' || fail "typed export"
[ ! -s "$work/gps.err" ] || fail "typed export warned about matching records"
[ "$(head -1 "$work/gps.csv")" = timestamp_us,channel,length,lat,lon,alt ] || fail "typed header"
sed -n 2p "$work/gps.csv" | grep -Eq '^1700000000005000,1,12,39900000[0-4],32600000[0-4],1000000$' \
  || fail "typed values"
"$fdr" export "$rec" --channel 1 --decode lat:i32 2>&1 >/dev/null \
  | grep -q '^warning: 1000 of 1000 records are not 4 bytes long' || fail "layout mismatch warning"
for bad in "--decode a:u8" "--channel 1 --decode a:u9" "--channel 1 --decode a:u8,a:u8" \
  "--channel 1 --decode"; do
  set +e
  # shellcheck disable=SC2086
  "$fdr" export "$rec" -o "$work/bad.csv" $bad >/dev/null 2>&1
  status=$?
  set -e
  [ "$status" -eq 64 ] || fail "'$bad' gave exit $status instead of 64"
  [ ! -e "$work/bad.csv" ] || fail "'$bad' created an output file"
done

"$fdr" replay "$rec" --speed max --to +50ms 2>/dev/null | wc -l | grep -q '^12$' \
  || fail "replay window"

"$fdr" recover "$rec" --dry-run >/dev/null || fail "clean recording reported damaged"

last=$(ls "$rec" | tail -1)
truncate -s -9 "$rec/$last"
set +e
"$fdr" recover "$rec" --dry-run >/dev/null
status=$?
set -e
[ "$status" -eq 2 ] || fail "torn write not detected (exit $status)"
"$fdr" recover "$rec" | grep -q '^records:          2999$' || fail "recover"
"$fdr" recover "$rec" --dry-run >/dev/null || fail "recording still damaged after recover"

"$fdr" record "$rec" --count 10 | grep -q '^recorded 10 records' || fail "resume after recover"
"$fdr" info "$rec" | grep -q '^records:    3009$' || fail "records after resume"

# A recording that ends in the future can still be extended with the default start time.
"$fdr" record "$work/future" --start-us 4000000000000000 --count 5 >/dev/null
"$fdr" record "$work/future" --count 5 | grep -q '^recorded 5 records' || fail "default start after future data"

# Ring-buffer mode: the oldest segments go, everything else in the directory stays.
ring=$work/ring
mkdir "$ring"
echo keep > "$ring/notes.txt"
"$fdr" record "$ring" --start-us 1700000000000000 --count 3000 --segment-kib 4 --max-total-kib 16 \
  > "$work/ring.out" || fail "record with retention"
grep -Eq '^retention removed [1-9][0-9]* segments \([0-9]+ bytes\), 0 failures$' "$work/ring.out" \
  || fail "retention summary"
[ "$(cat "$ring"/fdr-*.seg | wc -c)" -le 16384 ] || fail "size cap exceeded"
[ ! -e "$ring/fdr-000001.seg" ] || fail "oldest segment still present"
[ "$(cat "$ring/notes.txt")" = keep ] || fail "unrelated file touched"
"$fdr" recover "$ring" --dry-run >/dev/null || fail "pruned recording reported damaged"
"$fdr" export "$ring" | tail -1 | grep -q '^1700000029990000,' || fail "newest record lost"
"$fdr" record "$ring" --start-us 1700003600000000 --count 1 --segment-kib 4 --max-age-s 60 >/dev/null
[ "$(ls "$ring"/fdr-*.seg | wc -l)" -eq 1 ] || fail "age cap"

for bad in "--max-total-kib 0" "--max-total-kib -1" "--max-total-kib 1x" "--max-total-kib 7" \
  "--max-total-kib 18014398509481984" "--max-total-kib 18446744073709551616" \
  "--max-age-s 0" "--max-age-s -1" "--max-age-s 18446744073710" "--segment-kib 18014398509481988"; do
  set +e
  # shellcheck disable=SC2086
  "$fdr" record "$work/bad" --segment-kib 4 $bad --count 1 >/dev/null 2>&1
  status=$?
  set -e
  [ "$status" -eq 64 ] || fail "'$bad' gave exit $status instead of 64"
  [ ! -e "$work/bad" ] || fail "'$bad' created a recording"
done

# candump import/export round trip, including a clamped backwards timestamp.
cat > "$work/can.log" <<'EOF'
(1700000000.000001) can0 123#DEADBEEF
(1700000000.000002) can0 00000080#01020304
(1700000000.000003) can0 123#R
(1700000000.000004) can0 123#R4
(1700000000.000005) can0 123##4AABBCC
(1700000000.000006) can0 123##5AABBCC
(1700000000.000007) can0 20000004#08000000AABBCCDD
EOF
"$fdr" record "$work/can" --source candump --input "$work/can.log" --channel 2 \
  > "$work/can.rec" || fail "candump import"
grep -q '^recorded 7 records' "$work/can.rec" || fail "candump import count"
grep -q '^clamped 0 timestamps$' "$work/can.rec" || fail "candump clamp summary"
"$fdr" export "$work/can" --format candump --iface can0 --channel 2 > "$work/can.out" \
  || fail "candump export"
cmp -s "$work/can.log" "$work/can.out" || fail "candump round trip"

"$fdr" export "$work/can" --channel 2 | grep -q '^timestamp_us,channel,length,payload_hex$' \
  || fail "default export is no longer CSV"

printf '%s\n' '(1700000000.000010) can0 123#AA' '(1700000000.000005) can0 123#BB' \
  | "$fdr" record "$work/can-clamp" --source candump --input - \
  | grep -q '^clamped 1 timestamps$' || fail "candump clamp"

printf '%s\n' '(1700000000.000001) can0 123#AA' 'not a candump line' \
  > "$work/can-bad.log"
set +e
"$fdr" record "$work/can-bad" --source candump --input "$work/can-bad.log" \
  >"$work/can-bad.out" 2>"$work/can-bad.err"
status=$?
set -e
[ "$status" -eq 1 ] || fail "malformed candump gave exit $status instead of 1"
grep -q 'candump line 2' "$work/can-bad.err" || fail "malformed candump line number"
"$fdr" info "$work/can-bad" | grep -q '^records:    1$' || fail "records before malformed line"

set +e
"$fdr" export "$work/can" --format candump --decode a:u8 --channel 2 >/dev/null 2>&1
status=$?
set -e
[ "$status" -eq 64 ] || fail "candump with --decode gave exit $status instead of 64"

set +e
"$fdr" record "$work/can-noiface" --source can >/dev/null 2>&1
status=$?
set -e
[ "$status" -eq 64 ] || fail "can without --iface gave exit $status instead of 64"

set +e
"$fdr" record "$work/can-missing" --source can --iface fdrnocan0 >/dev/null 2>"$work/can-missing.err"
status=$?
set -e
[ "$status" -eq 1 ] || fail "missing CAN interface gave exit $status instead of 1"
grep -q 'does not exist' "$work/can-missing.err" || fail "missing CAN interface message"

if "$fdr" nonsense 2>/dev/null; then fail "unknown command accepted"; fi
echo "cli smoke test passed"
