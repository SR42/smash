#!/bin/sh
# Log/output sinks under multiple processes (ctest: test_log_sinks,
# test_log_sinks_large_only). Runs tests/log_sinks_test.cpp under
# interposition; it forks one child and fork+execs another with the same
# environment, all three sharing plain (no %p) sink paths. Asserts:
#   - SMASH_PRESSURE_LOG is non-empty and holds a meta line and tick lines
#     with a numeric pf= field for EVERY process (appended, none lost);
#   - SMASH_REPORT holds every process's report;
#   - SMASH_METRICS_FILE is never replaced by another process's snapshot:
#     the first writer keeps the path, the others write <path>.<pid>;
#   - two sinks pointed at one path don't destroy each other's records
#     (the snapshot sink is refused with a warning);
#   - SMASH_PRESSURE_LOG=stderr writes tick lines to stderr.
#   check_log_sinks.sh <libsmash> <log_sinks_test> <SMASH_LARGE_ONLY> <workdir>
set -u
lib=$1 prog=$2 lo=$3 dir=$4
rm -rf "$dir" && mkdir -p "$dir" || exit 1
fail() {
    echo "FAIL: $*"
    for f in "$dir"/*; do echo "--- $f"; head -c 3000 "$f"; echo; done
    exit 1
}

if [ "$(uname -s)" = Darwin ]; then
    # ALLOC8_NO_STRIP=1: alloc8 otherwise drops DYLD_INSERT_LIBRARIES from
    # the environment so exec'd children run without smash.
    set -- env DYLD_INSERT_LIBRARIES="$lib" MallocNanoZone=0 ALLOC8_NO_STRIP=1
else
    set -- env LD_PRELOAD="$lib"
fi
common="SMASH_LARGE_ONLY=$lo SMASH_DEFER_PHASES_MS=0 SMASH_COLD_TIMEOUT_SEC=1"

# ── 1. parent + fork child + exec'd child, one path per sink ──────────────
"$@" $common SMASH_PRESSURE_LOG="$dir/pressure.log" SMASH_REPORT="$dir/report.txt" \
    SMASH_METRICS_FILE="$dir/metrics.prom" SMASH_METRICS_INTERVAL_SEC=1 \
    "$prog" "$dir" 2>"$dir/stderr.1" || fail "workload exited $?"

[ -s "$dir/pressure.log" ] || fail "SMASH_PRESSURE_LOG is empty"
[ -f "$dir/clobbered" ] && fail "metrics file replaced by another process's snapshot (pids $(sort -u "$dir/clobbered" | tr '\n' ' '))"
for tag in parent fork exec; do
    [ -f "$dir/pid.$tag" ] || fail "no pid.$tag"
    pid=$(cat "$dir/pid.$tag")
    grep -q "^meta pid=$pid " "$dir/pressure.log" || fail "pressure log: no meta line for $tag ($pid)"
    nt=$(grep -c -E "^tick pid=$pid .* pf=[0-9]+ " "$dir/pressure.log")
    [ "$nt" -gt 0 ] || fail "pressure log: no tick line with pf= for $tag ($pid)"
    grep -q "^\[smash report\] pid=$pid " "$dir/report.txt" || fail "report: none for $tag ($pid)"
done
bad=$(grep -v -E '^(meta|tick|occ|cls|hist) pid=[0-9]+ ' "$dir/pressure.log" | head -n 3)
[ -z "$bad" ] || fail "pressure log: torn/foreign line(s): $bad"
ppid=$(cat "$dir/pid.parent")
grep -q "pid=\"$ppid\"" "$dir/metrics.prom" || fail "metrics.prom is not the parent's"
# The exec'd child runs a compressor, so it writes metrics: to its own file.
# (The single-threaded fork child has no compressor thread and writes none.)
epid=$(cat "$dir/pid.exec")
[ -f "$dir/metrics.prom.$epid" ] || fail "no metrics.prom.$epid for the exec'd child"
grep -q "pid=\"$epid\"" "$dir/metrics.prom.$epid" || fail "metrics.prom.$epid is not the exec'd child's"
fpid=$(cat "$dir/pid.fork")
if [ -f "$dir/metrics.prom.$fpid" ]; then
    grep -q "pid=\"$fpid\"" "$dir/metrics.prom.$fpid" || fail "metrics.prom.$fpid is not the fork child's"
fi
ls "$dir"/*.tmp.* >/dev/null 2>&1 && fail "temp file left behind"

# ── 2. three sinks on ONE path: appended records must survive ─────────────
"$@" $common SMASH_PRESSURE_LOG="$dir/same.log" SMASH_REPORT="$dir/same.log" \
    SMASH_METRICS_FILE="$dir/same.log" SMASH_METRICS_INTERVAL_SEC=1 \
    "$prog" --quick "$dir" 2>"$dir/stderr.2" || fail "same-path run exited $?"
qpid=$(cat "$dir/pid.quick")
grep -q -E "^tick pid=$qpid .* pf=[0-9]+ " "$dir/same.log" || fail "same path: tick lines destroyed"
grep -q "^\[smash report\] pid=$qpid " "$dir/same.log" || fail "same path: report destroyed"
grep -q "^smash_info" "$dir/same.log" && fail "same path: metrics snapshot replaced the shared file"
grep -q "SMASH_METRICS_FILE.*same path as SMASH_" "$dir/stderr.2" || fail "same path: no warning"

# ── 3. SMASH_PRESSURE_LOG=stderr ──────────────────────────────────────────
"$@" $common SMASH_PRESSURE_LOG=stderr "$prog" --quick "$dir" 2>"$dir/stderr.3" ||
    fail "stderr run exited $?"
qpid=$(cat "$dir/pid.quick")
grep -q -E "^tick pid=$qpid .* pf=[0-9]+ " "$dir/stderr.3" || fail "SMASH_PRESSURE_LOG=stderr: no tick lines"

echo "PASS: log sinks (SMASH_LARGE_ONLY=$lo)"
