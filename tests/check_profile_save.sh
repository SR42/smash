#!/bin/sh
# The profile file is written at exit, to the path SMASH_PROFILE_FILE named
# when the process started, also when the program has moved its environment
# and written over the old one since (tests/clobber_env.h; ctest:
# test_profile_save_clobbered_env). smash reads the path before main and
# uses it again at exit.
#   check_profile_save.sh <libsmash> <report_test> <workdir>
set -u
lib=$1 prog=$2 dir=$3
rm -rf "$dir" && mkdir -p "$dir/cwd" || exit 1
fail() { echo "FAIL: $*"; ls -la "$dir" "$dir/cwd"; exit 1; }
if [ "$(uname -s)" = Darwin ]; then
    set -- env DYLD_INSERT_LIBRARIES="$lib" MallocNanoZone=0
else
    set -- env LD_PRELOAD="$lib"
fi
( cd "$dir/cwd" && "$@" SMASH_LARGE_ONLY=0 SMASH_DEFER_PHASES_MS=0 SMASH_COLD_TIMEOUT_SEC=1 \
    SMASH_PROFILE_FILE="$dir/profile" SMASH_PROFILE_FILE_SAVE=1 \
    SMASH_METRICS_FILE="$dir/metrics.prom" SMASH_METRICS_INTERVAL_SEC=1 \
    TEST_CLOBBER_ENV=1 "$prog" ) || fail "workload exited $?"
[ -s "$dir/profile" ] || fail "no profile at the path SMASH_PROFILE_FILE named"
# A path read from the overwritten block is a run of the filler byte, or
# empty: the file would be in the working directory, under some such name.
[ -z "$(ls -A "$dir/cwd")" ] || fail "files left in the working directory"
echo "PASS: profile saved at exit ($(wc -c < "$dir/profile") bytes)"
