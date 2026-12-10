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
| headroom at least 25 % of the limit | none | nothing |
| headroom under 25 % | none | store kept warm; swapped-out store pages asked back within a budget |
| headroom under 10 %, or PSI memory `some avg10` at 10 % or more | elevated | store kept warm; pages that are not in memory are not compressed |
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
- **Skip what is not in memory**: Phase 2 asks `mincore` (one call per 64-page
  window, per worker, per tick: `pageResident`) for each page that has reached
  its floor and passed every other test, and leaves a page that is out to the
  kernel. Its idle count stands, so it is asked about again each tick while
  the level holds.

Variables: `SMASH_CGROUP=0|1` (unset: on when a limit is found; `1` also
prints what was found), `SMASH_CGROUP_ROOT=dir` (take `dir` as the process's
cgroup: tests), `SMASH_CGROUP_HEADROOM_PCT=N` (the elevated mark, default 10;
critical is 3/10 of it), `SMASH_CGROUP_PSI_PCT=N` (default 10), and the three
switches for measuring each part alone, `SMASH_CGROUP_WARM=0`,
`SMASH_CGROUP_SWAPIN=0`, `SMASH_CGROUP_SKIP_SWAPPED=0`. The SIGUSR2 stats gain
a line when the policy is on:

```
[smash cgroup] level=2 headroom_mb=1 pressure_ticks=4 skipped=0 warm_pages=310 readback_pages=0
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
| Tests | the monitor's unit test, the policy at the critical level in both modes | those, and `test_cgroup_off` and `test_cgroup_nonresident` |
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

## What is and is not verified on this branch

Verified here, unprivileged, against a fake cgroup directory
(`SMASH_CGROUP_ROOT`): the limit is found and the level follows
`memory.current`; idle pages in memory are still compressed at the critical
level; pages that are not in memory are left alone and stay out; keep-warm
reads resident store pages and no others; store pages that are out are asked
back only at level none; `SMASH_CGROUP=0` switches all of it off; the
benchmarks without a limit are level with the commit before.

Not verified here, and why:

- **Anything under a real limit**: this host's session cannot create a
  cgroup or set a limit. So: that the policy lowers swap-ins or cold p99 with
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
