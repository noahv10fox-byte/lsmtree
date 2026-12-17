#!/bin/sh
set -eu
BIN=${1:-./lsmtree}
DIR=$(mktemp -d /tmp/lsmtree-cli-XXXXXX)
trap 'rm -rf "$DIR"' EXIT

fail() { echo "integration: $*" >&2; exit 1; }

# Basic CLI workflow
"$BIN" "$DIR/db" put alpha one
"$BIN" "$DIR/db" put beta two
"$BIN" "$DIR/db" put gamma three
[ "$("$BIN" "$DIR/db" get beta)" = "two" ] || fail "get beta"
"$BIN" "$DIR/db" delete alpha
if "$BIN" "$DIR/db" get alpha >/dev/null 2>&1; then fail "deleted key still present"; fi
if "$BIN" "$DIR/db" get missing >/dev/null 2>&1; then fail "missing key returned success"; fi

# Reopen and scan
out=$("$BIN" "$DIR/db" scan)
printf '%s\n' "$out" | grep -q '^beta	two$' || fail "scan beta"
printf '%s\n' "$out" | grep -q '^gamma	three$' || fail "scan gamma"
printf '%s\n' "$out" | grep -q '^alpha' && fail "scan shows deleted key"

# Put many keys to force flushes and leveled compaction
i=0
while [ $i -lt 600 ]; do
    "$BIN" "$DIR/bulk" put "k$i" "value-$i" >/dev/null
    i=$((i + 1))
done
[ "$("$BIN" "$DIR/bulk" get k599)" = "value-599" ] || fail "bulk get"
"$BIN" "$DIR/bulk" compact
stats=$("$BIN" "$DIR/bulk" stats)
printf '%s\n' "$stats" | grep -q 'flushes=' || fail "stats output"
[ "$("$BIN" "$DIR/bulk" get k0)" = "value-0" ] || fail "bulk get after compact"
"$BIN" "$DIR/bulk" verify | grep -q 'verify ok' || fail "verify after compact"
prefix=$("$BIN" "$DIR/bulk" scan k59)
printf '%s\n' "$prefix" | wc -l | grep -q '11' || fail "prefix scan count"

# Error codes
"$BIN" "$DIR/db" bogus >/dev/null 2>&1 && fail "unknown command should fail"
rc=0
"$BIN" "$DIR/db" >/dev/null 2>&1 || rc=$?
[ "$rc" = "2" ] || fail "usage exit code $rc"

# Corrupt SST is quarantined, not fatal
SST=$(ls "$DIR/bulk"/sst/*.sst | head -1)
printf 'XXXX' | dd of="$SST" bs=1 seek=10 conv=notrunc 2>/dev/null
"$BIN" "$DIR/bulk" verify >/dev/null 2>&1 && fail "verify should detect corrupt sst"
"$BIN" "$DIR/bulk" stats >/dev/null || fail "open after corrupt sst"
[ -n "$(ls "$DIR/bulk"/sst/*.corrupt 2>/dev/null)" ] || fail "corrupt file not quarantined"

# Benchmark command runs
"$BIN" "$DIR/bench" bench 200 --nosync | grep -q 'puts=200' || fail "bench output"
echo "lsmtree integration tests passed"
