#!/bin/sh
# test_report_fork (this branch): a fork child's SMASH_REPORT starts at the
# fork, and stop() writes the metrics file one last time.
#   check_report_fork.sh <libsmash> <report_fork_test> <workdir>
# report_fork_test checks the child's report itself. The metrics interval is
# an hour, so the file is written twice at most: at the first tick, before
# anything is compressed, and by stop() at exit. Compressions in it are the
# last write's.
set -u
lib=$1 prog=$2 dir=$3
rm -rf "$dir" && mkdir -p "$dir" || exit 1
fail() { echo "FAIL: $*"; exit 1; }
env LD_PRELOAD="$lib" SMASH_LARGE_ONLY=1 SMASH_COLD_TIMEOUT_SEC=1 SMASH_DEFER_PHASES_MS=0 \
    SMASH_REPORT="$dir/report.%p" SMASH_METRICS_FILE="$dir/metrics.%p.prom" \
    SMASH_METRICS_INTERVAL_SEC=3600 "$prog" "$dir" || fail "report_fork_test exited $?"
best=0
for m in "$dir"/metrics.*.prom; do
    [ -f "$m" ] || fail "no metrics file"
    n=$(sed -n 's/^smash_compressions_total \([0-9]*\)$/\1/p' "$m")
    [ "${n:-0}" -gt "$best" ] && best=$n
done
[ "$best" -gt 0 ] || fail "the metrics file shows no compressions: stop() did not write it"
echo "PASS: the last metrics write shows $best compressions"
