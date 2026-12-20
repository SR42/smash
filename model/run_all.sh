#!/bin/bash
# Re-check every model in this directory.
#   bash model/run_all.sh <tla2tools.jar> [logdir] [workers]
# TLC runs every *.cfg against its module (module = cfg name up to the first
# '_'), from a scratch copy so TLC artifacts never land here. Terminating
# (bounded, run-to-completion) models are run with -deadlock; the others keep
# deadlock checking on (a cfg with a "\* CHECK-DEADLOCK" line overrides
# that: the model then allows stuttering only in its intended final states). Then every *.lean is checked with `lean` and its
# `#print axioms` lines are reported. Env: TLC_TIMEOUT (s, default 1800),
# SKIP_TLC=1, SKIP_LEAN=1, ONLY=<Module> (TLC only that module),
# EXCLUDE="<cfg base names>" (skip those cfgs).
set -u
JAR=${1:?usage: run_all.sh <tla2tools.jar> [logdir] [workers]}
MD=$(cd "$(dirname "$0")" && pwd)
LOG=${2:-$MD/../tmp/model-logs}
W=${3:-8}
LEAN=${LEAN:-$HOME/.elan/bin/lean}
TERMINATING="SmashDeferredProtNone SmashExternalRace SmashRestoreThirdParty SmashNonDeferredFail SmashForkRestore SmashUffdMoveBack SmashLockToken SmashUffdPublish SmashTrimHandoff SmashAltStackPin SmashAllocSettle SmashAllocScan SmashSigChain"
mkdir -p "$LOG"
if [ "${SKIP_TLC:-0}" != 1 ]; then
  WORK=$(mktemp -d "${TMPDIR:-/tmp}/smash-tlc.XXXX")
  cp "$MD"/*.tla "$MD"/*.cfg "$WORK"/
  for cfg in "$WORK"/*.cfg; do
    base=$(basename "$cfg" .cfg); mod=${base%%_*}
    [ -f "$WORK/$mod.tla" ] || mod=$base
    [ -n "${ONLY:-}" ] && [ "$mod" != "$ONLY" ] && continue
    case " ${EXCLUDE:-} " in *" $base "*) echo "TLC | $base | skipped (EXCLUDE)"; continue;; esac
    extra=""; case " $TERMINATING " in *" $mod "*) extra=-deadlock;; esac
    # A cfg containing the line "\* CHECK-DEADLOCK" keeps deadlock checking on.
    grep -qF "CHECK-DEADLOCK" "$cfg" && extra=""
    t0=$(date +%s)
    ( cd "$WORK" && perl -e 'alarm shift; exec @ARGV' "${TLC_TIMEOUT:-1800}" \
        java -XX:+UseParallelGC -Xmx16g -jar "$JAR" -workers "$W" $extra \
        -metadir "$WORK/meta-$base" -config "$base.cfg" "$mod.tla" ) > "$LOG/$base.log" 2>&1
    rc=$?; t1=$(date +%s)
    res=$(grep -E "is violated|No error has been found|Deadlock reached|^Error:" "$LOG/$base.log" | head -1)
    [ -z "$res" ] && [ $rc -ne 0 ] && res="TIMEOUT/killed (rc=$rc), not exhausted"
    cnt=$(grep -oE "[0-9,]+ distinct states found" "$LOG/$base.log" | tail -1)
    dep=$(grep -oE "depth of the complete state graph search is [0-9]+" "$LOG/$base.log" | grep -oE "[0-9]+$")
    tl=$(grep -cE "^State [0-9]+:" "$LOG/$base.log")
    echo "TLC | $base | $res | $cnt | depth=${dep:--} | trace=$tl | $((t1-t0))s"
  done
  rm -rf "$WORK"
fi
if [ "${SKIP_LEAN:-0}" != 1 ]; then
  for f in "$MD"/*.lean; do
    out=$("$LEAN" "$f" 2>&1); rc=$?
    errs=$(echo "$out" | grep -c "error")
    echo "LEAN | $(basename "$f") | rc=$rc errors=$errs"
    echo "$out" | grep "axioms" | sed 's/^/LEAN |   /'
  done
fi
