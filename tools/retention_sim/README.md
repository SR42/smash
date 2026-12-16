# Retention-policy trace and simulator

Offline study of when smash should compress a page and when it should keep a
compressed copy around. The model, the results and the measurements are in
[docs/ADAPTIVE_RETENTION.md](../../docs/ADAPTIVE_RETENTION.md).

## 1. Build the trace library

```
cmake -S . -B build-trace -DCMAKE_BUILD_TYPE=Release -DSMASH_RETENTION_TRACE=ON
cmake --build build-trace -j --target smash
```

`SMASH_RETENTION_TRACE` is a measurement build (`src/util/retention_trace.h`):
every compression, refault (read/write bit), shadow discard, free and the start
of every write run on a page that has been compressed once is appended to a
lock-free array and written to `SMASH_RETENTION_TRACE_OUT` (`%p` = pid) once a
tick. A default build contains none of it.

## 2. Collect a trace

Run the workload with a 1 s cold timeout, no refault back-off and no prefetch,
so that every page idle (no write) for ~2 s is compressed and its next access of
any kind, read or write, shows up as a refault:

```
LD_PRELOAD=build-trace/libsmash.so SMASH_RETENTION_TRACE_OUT=/path/ev-%p.bin \
  SMASH_COLD_TIMEOUT_SEC=1 SMASH_RECOMPRESS_BACKOFF=0 SMASH_PREFETCH=off  <workload>
```

`trace_stats.py TRACE` prints event counts per 20 s and the codec cost.

## 3. Replay policies

```
retention_sim.py TRACE --window W0:W1 --jobs 32 --json out.json
frontier.py NAME=out.json ...          # Pareto frontier, J/J_oracle, kept blobs
cross.py NAME=out.json ... [--grep RE] # every policy vs master on every trace
reuse_stats.py TRACE                   # same-snapshot share between compressions
```

`--window` is the part of the trace (seconds since start) that is accounted,
normally the steady/hot phase. The cost model defaults (`--c-comp-fixed-us`,
`--c-fault-us`, `--c-verify-us`) are the measured values in the doc; the
codec cost per bucket comes from the trace itself.

Policies: `master` (cold floor 10 s, the refault back-off with thrash window W,
TAP's refault probation), `fixed` (other cold floors), `bewin` (break-even
thrash window), `ski` (deterministic ski rental per bucket), `skibo` (ski
rental floor plus back-off), `aimd`, `quant` (learned threshold per bucket),
`pi` (CPU-budget controller), `pay` (low floor after a compression that
paid), `two` (two-level per-bucket floor), and kept-blob controllers (`keep`:
none, all, adaptive). The oracle knows every access.

Kept blobs follow #193: a blob is kept after a read refault, the first Phase 1
write after the restore is the restore's own (the trace shows exactly one, 1-4
s later, with the snapshot unchanged 85% of the time) and does not release it,
a later write does, and it is reused if the next snapshot's hash matches.
