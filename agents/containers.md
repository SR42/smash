# smash under a container's memory limit (cgroup v2)

From upstream #121 (the monitor, the policy and the measurements); the code in
the compressor and the store is this branch's. **Nothing here has been
measured on this branch under a real limit**: that takes root (a cgroup with
`memory.high`, swap, zswap), and the list at the end says what is and is not
verified.

Code: `src/util/cgroup_monitor.h` (finding the cgroup, parsing, the pure
`decide()`), `CompressorThread::cgroupInit`, `cgroupTick`, `pageResident`,
`CompressStore::keepWarm`. Tests: `test_cgroup_monitor`,
`test_cgroup_policy_{full,large_only}`, `test_cgroup_off`,
`test_cgroup_nonresident` ([tests.md](tests.md)). Harness:
`bench/run_cgroup_compare.py`. Kubernetes example:
`examples/k8s/smash-preload.yaml` (never applied to a cluster, upstream or
here; it downloads a release asset of the upstream repository, like the rest
of the packaging: name the release that carries the library you mean).

## Overview (moved from CLAUDE.md, 2026-12-23)

From upstream #121 (monitor, policy, measurements); the compressor and store code is this branch's. Details: [agents/containers.md](containers.md).

- `cgroupInit()` (in `start()`) finds the process's cgroup v2 chain and whether any level has `memory.high`/`memory.max`. **With no limit the policy is off and nothing below runs.** Otherwise `cgroupTick()` samples the chain at the top of each tick (`src/util/cgroup_monitor.h`: raw system calls, stack buffers, no malloc) and the pure `cgroup::decide()` gives a level that holds for 10 samples.
- **Whenever a limit is found**, Phase 2 leaves alone a page `mincore` says is not in memory (`pageResident`, one call per 512-page window per worker per tick): the snapshot would bring it back in, and a page that is out costs the cgroup nothing. `SMASH_CGROUP_SKIP_SWAPPED=2`, the default since upstream #135; `1` is the rule before it, only at a pressure level, where the tick after the level's hold swapped every skipped page back in at once.
- **Under 25 % headroom** every store's resident pages that hold live blobs are read, one byte each, so reclaim takes other pages (`CompressStore::keepWarm`: zswap rejects compressed data, so a reclaimed store page goes to the swap device), and while the level is none, store pages that are out are asked back with `MADV_WILLNEED` within a budget. **Under 10 %, or PSI memory `some avg10` at 10 % or more** is a pressure level; there `SMASH_CGROUP_WARM_MS=N` repeats the walk every N ms between ticks (`maybeSubTickWarm`, each pass followed by a pause of nine times its length). **Upstream defaults to 20; this branch to off**: a container whose page cache fills its limit is at a level for good, and the passes then cost up to a tenth of a CPU whether or not it has swap for a store page to go to.
- `keepWarm` never reads a page that is not resident, and takes no lock (the chain is walked as `usage()` and `trim()` walk it). Nothing runs while the kill switch is off (no tick).
- Upstream's opt-ins `SMASH_CGROUP_EARLY` and `SMASH_CGROUP_SPILL`, both measured worse there, are not here. `-DSMASH_FINE_1K_CLASSES=ON` (build option, off; from upstream #135) gives 60 size classes, 16 per doubling between 1 and 2 KiB: a Redis 1 KiB value takes 1088 B, not 1152.
- **Verified here only against a fake cgroup directory** (`SMASH_CGROUP_ROOT`; `test_cgroup_*`). Behaviour under a real limit is upstream's measurement on its own library: a capped run needs root (`bench/run_cgroup_compare.py`).

## The problem

A container's memory is charged to a cgroup: `memory.current` counts anonymous
memory, page cache, kernel memory and the zswap pool, and `memory.high` /
`memory.max` cap it. Upstream measured three things under such a cap (EPYC
9R14, kernel 6.12, zswap with zstd, a swap file on NVMe; SQLite capped at
250M/400M, Redis at 160M/240M):

1. **The blob store goes to disk, glibc's data does not.** Store pages hold
   zstd output; zswap cannot compress them again and rejects them, so reclaim
   writes them to the swap device. Per SQLite run the host's `pswpin` rose by
   0 under glibc and by 27-32 thousand pages under smash, and the only
   incompressible swapped pages a pagemap probe found were in the store. A
   cold access then costs a disk read and a decompression, where glibc's
   costs one decompression from zswap in memory.
2. **The compressor swaps pages in to compress them.** A page the kernel has
   already swapped out is read back by `compressPage`'s snapshot. `bench_rss`
   (256 MiB, cap 160M): 93 thousand `zswpin` per run under smash, 159 under
   glibc.
3. **`memory.current` sits at `memory.high`** for every allocator once the
   working set reaches the cap. A saving shows as a lower mean, less swap
   and fewer stalls, not as a lower plateau.

## What the policy does

`cgroupInit()` (in `start()`) reads `/proc/self/cgroup` (the `0::` line) and
walks from the process's cgroup under `/sys/fs/cgroup` up through its
ancestors, keeping the levels that have a limit (a Kubernetes container has
one on its own cgroup and one on the pod's). **With no limit anywhere the
policy is off and nothing below runs**: no file is read again, Phase 2 tests
one flag per range. Otherwise `cgroupTick()`, at the top of each tick, samples
the levels (`memory.high`, `memory.max`, `memory.current`; the tightest
headroom counts), `memory.events` and the leaf's `memory.pressure`, with raw
`openat`/`read`/`close` into stack buffers, and `decide()` gives:

| condition | level | what happens |
|---|---|---|
| headroom at least 25 % of the limit | none | pages that are not in memory are not compressed |
| headroom under 25 % | none | and: store kept warm; swapped-out store pages asked back within a budget |
| headroom under 10 %, or PSI memory `some avg10` at 10 % or more | elevated | store kept warm (between ticks too with `SMASH_CGROUP_WARM_MS`); pages that are not in memory are not compressed |
| headroom under 3 %, or above `memory.high` | critical | the same |

A level holds for 10 samples after the last one that asked for it.

- **Keep warm** (`CompressStore::keepWarm`, every store: the shared one and
  each NUMA node's): one byte is read of every resident store page that holds
  a live blob, so its accessed bit is set and reclaim takes other pages, which
  zswap can compress. A page `mincore` reports as out is never read. A hint:
  the kernel can still take the page.
- **Read back** (the same walk): at level none, runs of live store pages that
  are out get `MADV_WILLNEED`, which starts the read and does not wait for it,
  up to half of the headroom above half the 25 % mark.
- **Skip what is not in memory**: Phase 2 asks `mincore` (one call per
  512-page window, per worker, per tick: `pageResident`) for each page that
  has reached its floor and passed every other test, and leaves a page that
  is out to the kernel. Its idle count stands, so it is asked about again each
  tick. **Whenever a limit is found** (`SMASH_CGROUP_SKIP_SWAPPED=2`, the
  default since upstream #135; `1`: only at a pressure level, which was the
  rule until then; `0`: never). At `1`, the tick after a level's hold ran out
  took every page the kernel had swapped during the fill at once: upstream
  saw 36K `zswpin` in half a second, `memory.current` from 104 MiB to the
  250 MiB cap, and 8K store pages pushed to the swap device by the reclaim
  that followed. A page that is out costs the cgroup nothing.
- **Keep warm between ticks** (`SMASH_CGROUP_WARM_MS=N`, from upstream #135;
  **off unless set here**, 20 upstream): at a pressure level the keep-warm
  walk is repeated every N ms from the coordinator's sleep
  (`maybeSubTickWarm`), resident pages only, nothing asked back. A cgroup at
  its limit has its reclaimer go round the LRU in well under a second, so
  the accessed bit a tick sets does not last until the next. Each pass is
  followed by a pause of nine times what it took.

Variables: `SMASH_CGROUP=0|1` (unset: on when a limit is found; `1` also
prints what was found), `SMASH_CGROUP_ROOT=dir` (take `dir` as the process's
cgroup: tests), `SMASH_CGROUP_HEADROOM_PCT=N` (the elevated mark, default 10;
critical is 3/10 of it), `SMASH_CGROUP_PSI_PCT=N` (default 10), `SMASH_CGROUP_SKIP_SWAPPED=0|1|2`
(default 2), `SMASH_CGROUP_WARM_MS=N` (default 0), and the switches for
measuring a part alone, `SMASH_CGROUP_WARM=0` (the tick's walk and the one
between ticks) and `SMASH_CGROUP_SWAPIN=0`. The SIGUSR2 stats gain a line
when the policy is on (`warm_sub`: passes made between ticks):

```
[smash cgroup] level=2 headroom_mb=1 pressure_ticks=4 skipped=0 warm_pages=310 readback_pages=0 warm_sub=0
```

## Differences from upstream

| | upstream | here |
|---|---|---|
| `SMASH_CGROUP_EARLY=1` (lower cold floor under pressure) | opt-in; measured worse (Redis GET throughput -26 %) | not taken |
| `SMASH_CGROUP_SPILL=1` (blobs to the file-backed spill store at critical) | opt-in; measured worse | not taken |
| `keepWarm` | written for upstream's store | written for this branch's (regions that are bumped, drained and trimmed): no lock, as `usage()` and `trim()` walk the chain; starts on the page the data starts on, which holds the first blobs |
| Stats | `cg=level/headroom/...` on the first line | a line of its own, and a test hook, `smash_cgroup_info` |
| Kill switch | n/a at that commit | while compression is off there is no tick, so no sample and nothing kept warm; there are no blobs then |
| Fake cgroup for the tests | one directory, shared | one per test, written afresh by the test's fixture (one test rewrites `memory.current`) |
| Tests | the monitor's unit test, the policy at the critical level in both modes | those, and `test_cgroup_off`, `test_cgroup_nonresident`, `test_cgroup_window`, `test_cgroup_skip_*`, `test_cgroup_warm_*` |
| `SMASH_CGROUP_WARM_MS` (#135) | 20 by default | off unless set: see "What the second round costs" below |
| A pass between ticks (#135) | the shared store, every N ms whatever a pass takes | every store (each NUMA node's too); a pause of nine times the pass after it, so at most a tenth of the coordinator's time; not while the kill switch is off |
| The residency window | 64 pages | 512: with the skip on whenever a limit is found, every absent page is asked about every tick |
| The `notePageProtNone` fix (a swapped page armed for the read check under userfaultfd) | in #121 | belongs to the userfaultfd mode, which is not on this branch yet; the idle-bitmap arm here announces a `PROT_NONE` page to the handler before the snapshot reads it |

## Upstream's measurements (its library, its host; not repeated here)

Five measured runs and a warm-up per configuration, interleaved, medians.

**SQLite** (`bench_sqlite`, 500K rows, 30 s cooling, 20 s serving; cap
250M/400M)

| | mean `memory.current` MiB | ops/s | cold p99 µs | disk swap-ins |
|---|---:|---:|---:|---:|
| glibc + zswap | 246 | 90938 | 2284 | 0 |
| smash before #121 | 195 | 91601 | 3400 | 29440 |
| smash, no read-back | 185 | 91007 | 3553 | 23675 |
| smash, policy on | 185 | 90753 | 2606 | 25461 |

**Redis** (libc malloc, 300K SETs of 1 KiB, 30 s idle, 300K random GETs; cap
160M/240M): mean memory 157 (glibc + zswap), 115 (smash before), 114 (policy
on) MiB; GET ops/s 50429, 40268, 40639; `zswpin` 104K, 224K, 180K.

**`bench_rss`** (256 MiB, 40 s wait; cap 160M/240M): `zswpin` 159 (glibc),
93283 (smash before), 27361 (policy on); PSI `some` 166, 594, 203 ms.

So against the library before it, the policy took 23 % off SQLite's cold p99
(the read-back is the part that does it), 20 % off Redis's `zswpin` and 71 %
off `bench_rss`'s, with no change in throughput. Against glibc + zswap under
the same cap smash used 25-61 % less memory on average, but SQLite's cold p99
stayed 14 % higher and Redis's GET throughput 19 % lower (smash's footprint
for 1 KiB values is larger without a cap too, so it has more to swap).

Rejected there, each measured: `mlock` on the store (under the Redis cap 124
of 160 MiB became unevictable and everything else thrashed: 842 GET ops/s),
the spill store at the critical level, a lower cold floor under pressure.

## Upstream's second round (#135; its library, its host; not repeated here)

Same host, zswap `zstd/zsmalloc`, same caps, five runs and a warm-up per
configuration, interleaved. A probe of `bench_sqlite` by phase
(`bench/cgroup_phase_probe.py`) found where the disk swap-ins came from: the
swap-in storm when a level's hold ran out (above), and store pages lost
during the cold re-access, when decompression holds memory at the cap.

| SQLite | mean `memory.current` MiB | ops/s | cold p99 µs | disk swap-ins |
|---|---:|---:|---:|---:|
| glibc + zswap | 245.9 | 89853 | 2286 | 0 |
| smash, round 1 policy | 184.9 | 89118 | 2659 | 25911 |
| `SKIP_SWAPPED=2` | 186.3 | 89454 | 1904 | 6113 |
| `WARM_MS=20` | 182.5 | 89866 | 2269 | 11033 |
| both | 186.1 | 90856 | 1777 | 4665 |

| Redis | mean MiB | GET ops/s | GET p99 µs | `zswpin` |
|---|---:|---:|---:|---:|
| glibc + zswap | 156.9 | 50344 | 1471 | 104805 |
| smash, round 1 policy | 115.8 | 39042 | 1623 | 188874 |
| `SKIP_SWAPPED=2` | 112.6 | 39620 | 1615 | 171865 |
| `WARM_MS=20` | 114.6 | 42111 | 1487 | 172162 |
| both | 111.2 | 41638 | 1527 | 161054 |

`bench_rss`: `zswpin` 27557 → 1442 with `SKIP_SWAPPED=2`, 1307 with both.
`SKIP_SWAPPED=2` leaves more in swap (SQLite: `memory.current` +
`memory.swap.current` 404 against 331 MiB), which matters where
`memory.swap.max` is set. Redis's remaining gap to glibc is footprint, not
the store: a 1 KiB value is a 1030 B string, 1152 B in smash's classes and
1040 B in glibc's; the build option `SMASH_FINE_1K_CLASSES` (60 classes,
1088 B for it) gave +5.9 to +8.4 % GET under the cap there, with the
uncapped paper workloads inside their run-to-run range (reductions within
0.1 point, throughput medians 0.7 to 1.8 % lower with every range inside the
default's). `bench/redis_footprint.py` is the uncapped decomposition.

## What the second round costs (measured here, fake cgroup directory)

The compressor's CPU with the data idle and compressed, 10 s, large-only,
8 CPUs:

| | compressor CPU ms/s |
|---|---:|
| 256 MiB of data (store 87 MiB), critical, once a tick | 6.3 |
| the same, `SMASH_CGROUP_WARM_MS=20` (48 passes/s) | 22.0 |
| 2 GiB of data (store 700 MiB), critical, once a tick | 26.2 |
| the same, `SMASH_CGROUP_WARM_MS=20` (29 passes/s: the pause) | 117.3 |
| 8 GiB allocated and never written, half the limit free, `SKIP_SWAPPED=1` | 82.6 |
| the same, `SKIP_SWAPPED=2`, 64-page window | 135.5 |
| the same, `SKIP_SWAPPED=2`, 512-page window | 103.4 |

- A pass over a 700 MiB store takes 3.4 ms (a `mincore` and a read per
  page). Every 20 ms that is 17 % of a CPU, and it grows with the store;
  with the pause it stops at a tenth.
- **Why `SMASH_CGROUP_WARM_MS` is not on by default here.** Headroom is
  `limit - memory.current`, and `memory.current` counts the page cache: a
  container that reads files sits at its limit for good, so "at a pressure
  level" is its steady state, and so is the tenth of a CPU. Where the
  container has no swap (the usual Kubernetes pod) no store page can be
  taken, and the passes buy nothing. Upstream's two benchmarks gained
  (above), under a cap with zswap and a swap file; neither could be run
  here. Set it for a container with swap that is short of memory.
- `SKIP_SWAPPED=2` costs nothing for a page that is in memory beyond the
  window's `mincore`. A page that is absent is asked about every tick: 2.4 ms
  a tick per GiB of memory allocated and never written (6.5 with the
  64-page window), beside the 10 ms per GiB the scan of those pages costs
  with or without a cgroup.

## What is and is not verified on this branch

Verified here, unprivileged, against a fake cgroup directory
(`SMASH_CGROUP_ROOT`): the limit is found and the level follows
`memory.current`; idle pages in memory are still compressed at the critical
level; pages that are not in memory are left alone and stay out; keep-warm
reads resident store pages and no others; store pages that are out are asked
back only at level none; `SMASH_CGROUP=0` switches all of it off; the
benchmarks without a limit are level with the commit before. From #135: with
half the limit free, pages that are not in memory are left alone by default
and taken with `SMASH_CGROUP_SKIP_SWAPPED=1`; with `SMASH_CGROUP_WARM_MS=20`
the store is read some 50 times a second at the critical level, once a tick
at level none, not at all while the kill switch is off or with
`SMASH_CGROUP_WARM=0`, and never between ticks without the variable.

Not verified here, and why:

- **Anything under a real limit**: this host's session cannot create a
  cgroup or set a limit. So: that either setting of #135 does for this
  branch's library what upstream measured for its own, that the policy lowers swap-ins or cold p99 with
  this branch's store (which trims and compacts where upstream's does not),
  that `MADV_WILLNEED` brings a swapped store page back, and what the policy
  costs. `bench/run_cgroup_compare.py` is the harness; it needs root, swap
  and zswap (see its docstring; upstream's steps: cgroup v2 with `memory` in
  the root's `cgroup.subtree_control`, a swap file, zswap with zstd, each
  library under test copied to its own file).
- **A page swapped out for real** in a test: after `MADV_PAGEOUT` a page
  waits in the swap cache, where `mincore` still counts it, until reclaim
  comes by again, which on a host with free memory is never (measured: RSS
  2418 -> 450 pages, `pswpout` +2048, `mincore` 2048 of 2048 in core).
  `test_cgroup_nonresident` uses pages that were never written and a store
  page it drops.
- The policy under `idle`/`yt` tracking and `SMASH_THP_UNIT` (root), with
  `memory.max` alone, without zswap, on cgroup v1 (not supported: nothing is
  found, the policy stays off), and on Kubernetes.
