#!/bin/sh
# SMASH_REPORT + SMASH_METRICS_FILE end-to-end check (ctest: test_report,
# test_report_large_only). Runs tests/report_test.cpp under interposition and
# asserts on the exit report and the Prometheus metrics file.
#   check_report.sh <libsmash> <report_test> <SMASH_LARGE_ONLY> <workdir>
set -u
lib=$1 prog=$2 lo=$3 dir=$4
rm -rf "$dir" && mkdir -p "$dir" || exit 1
fail() { echo "FAIL: $*"; echo "--- report"; cat "$dir"/report.* 2>/dev/null; exit 1; }

if [ "$(uname -s)" = Darwin ]; then
    set -- env DYLD_INSERT_LIBRARIES="$lib" MallocNanoZone=0
else
    set -- env LD_PRELOAD="$lib"
fi
"$@" SMASH_LARGE_ONLY="$lo" SMASH_DEFER_PHASES_MS=0 SMASH_COLD_TIMEOUT_SEC=1 \
    SMASH_REPORT="$dir/report.%p" SMASH_METRICS_FILE="$dir/metrics.%p.prom" \
    SMASH_METRICS_INTERVAL_SEC=1 SMASH_METRICS_RSS_PARTS=1 "$prog" || fail "workload exited $?"

report=$(ls "$dir"/report.* 2>/dev/null | head -n 1)
metrics=$(ls "$dir"/metrics.*.prom 2>/dev/null | head -n 1)
[ -n "$report" ] || fail "no report file (SMASH_REPORT=path with %p)"
[ -n "$metrics" ] || fail "no metrics file (SMASH_METRICS_FILE with %p)"
cat "$report"

want_mode=full; [ "$lo" = 1 ] && want_mode=large_only
grep -q "^\[smash report\] pid=.* mode=$want_mode " "$report" || fail "header/mode"
ncomp=$(sed -n 's/.*compressed over the run: \([0-9]*\) pages.*/\1/p' "$report")
[ "${ncomp:-0}" -gt 0 ] || fail "compressed over the run = ${ncomp:-?}"
nf=$(sed -n 's/.*decompression faults: \([0-9]*\).*/\1/p' "$report")
[ "${nf:-0}" -gt 0 ] || fail "decompression faults = ${nf:-?}"
# This branch: the count is of faults that restored a page from its blob. A
# fault brings back up to 5 pages (itself and the prefetch window), and at
# least half of 32 MiB was compressed when the read-back began; a count taken
# from another kind of fault (a dozen watch faults in full mode) is far below.
[ $(( nf * 5 * $(getconf PAGESIZE) )) -ge $(( 4 * 1024 * 1024 )) ] || fail "only $nf decompression faults for 32 MiB read back"
grep -q 'service time p50 <= [0-9]* us, p99 ' "$report" || fail "latency quantiles"
grep -q 'RSS: peak ' "$report" || fail "RSS line"
grep -q 'deepest drop: ' "$report" || fail "no RSS drop recorded on a compressing run"
grep -q 'hint: nothing was compressed' "$report" && fail "zero-compression hint on a compressing run"

# Metrics: every sample line is `name{labels} value`, comments are HELP/TYPE.
bad=$(grep -v -E '^# (HELP|TYPE) smash_[a-z_]+ ' "$metrics" |
      grep -v -E '^smash_[a-z_]+(\{[a-z_]+="[^"]*"(,[a-z_]+="[^"]*")*\})? [-+0-9.eE]+$|^smash_fault_service_seconds_bucket\{le="\+Inf"\} [0-9]+$')
[ -z "$bad" ] || fail "malformed metrics lines: $bad"
val() { sed -n "s/^$1 \([0-9.]*\)$/\1/p" "$metrics"; }
[ "$(val smash_compressions_total)" -gt 0 ] || fail "smash_compressions_total"
[ "$(val smash_fault_service_seconds_count)" -gt 0 ] || fail "histogram count"
inf=$(sed -n 's/^smash_fault_service_seconds_bucket{le="+Inf"} \([0-9]*\)$/\1/p' "$metrics")
[ "$inf" = "$(val smash_fault_service_seconds_count)" ] || fail "+Inf bucket != _count"
grep -q "^smash_config_large_only $lo\$" "$metrics" || fail "smash_config_large_only"
# This branch: the run's bytes in and out, the compressor's CPU time and the
# managed bytes come from counters of their own; each must have moved.
inb=$(val smash_compress_input_bytes_total); outb=$(val smash_compress_output_bytes_total)
[ "${inb:-0}" -gt 0 ] || fail "smash_compress_input_bytes_total = ${inb:-?}"
[ "${outb:-0}" -gt 0 ] && [ "$outb" -lt "$inb" ] || fail "output bytes ${outb:-?} not in (0, input $inb)"
grep -q 'compressed over the run: [0-9]* pages, .* -> .* ([0-9.]*x); ' "$report" || fail "no ratio in the report"
positive() { awk -v v="${1:-0}" 'BEGIN { exit !(v + 0 > 0) }'; }
positive "$(val smash_compressor_cpu_seconds_total)" || fail "smash_compressor_cpu_seconds_total not above 0"
positive "$(sed -n 's/.*compressor CPU: \([0-9.]*\) s.*/\1/p' "$report")" || fail "compressor CPU 0 in the report"
[ "$(val smash_managed_bytes)" -gt 0 ] || fail "smash_managed_bytes"
# RSS by owner (SMASH_METRICS_RSS_PARTS=1, from upstream #134): every part
# is there, smash's metadata and its store are resident, and on Linux the
# parts stay below the RSS. Counted with mincore they did not: a read of
# never-written metadata maps the shared zero page, which mincore reports
# and RSS does not hold.
part() { sed -n "s/^smash_rss_part_bytes{part=\"$1\"} \([0-9]*\)$/\1/p" "$metrics"; }
for p in data_live data_shadow data_pending_madvise data_compressed_resident data_empty \
         store_header store_data metadata other; do
    [ -n "$(part $p)" ] || fail "smash_rss_part_bytes{part=$p} missing"
done
[ "$(part metadata)" -gt 0 ] || fail "metadata part is 0"
[ "$(part store_header)" -gt 0 ] || fail "store_header part is 0"
if [ "$(uname -s)" = Linux ]; then
    [ "$(part other)" -gt 0 ] || fail "accounted RSS parts exceed the RSS (other = 0)"
fi
# This branch: the 32 MiB the workload read back are somewhere, a frame the
# scan of the arena found or a page that was compressed again since. With no
# scan of the arena every data part was 0 and all of the above still held.
data=$(( $(part data_live) + $(part data_shadow) + $(part data_pending_madvise) + $(part data_compressed_resident) ))
[ $(( data + $(val smash_compressed_bytes) )) -ge $(( 32 * 1024 * 1024 )) ] ||
    fail "data parts $data + compressed $(val smash_compressed_bytes) below the 32 MiB live"
[ "$data" -le "$(val smash_resident_bytes)" ] || fail "data parts $data above the RSS"
ls "$dir"/*.tmp.* >/dev/null 2>&1 && fail "temp file left behind (rename not atomic?)"
echo "PASS: report + metrics (SMASH_LARGE_ONLY=$lo)"
