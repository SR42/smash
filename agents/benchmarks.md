# Benchmarks — Full Procedures

## Quick Reference: Complete Benchmark Procedure

| Task | Command | Notes |
|------|---------|-------|
| Full paper experiments | `python3 bench/run_paper_experiments.py --runs 3` | From `build/` dir; writes `paper_results/` |
| Compress-only comparison | `python3 bench/run_paper_experiments.py --compress-only-only --runs 3` | 3 configs per app |
| Ablation study | `python3 bench/run_paper_experiments.py --ablation-only --runs 3` | 9 smash variants |
| Quick CI regression | `python3 bench/run_quick_ci.py` | bench_rss + bench_sqlite --quick |
| Paper claims verification | `python3 bench/verify_paper_claims.py` | In-process apps, both modes |
| Allocation speed | `bash bench/run_alloc_speed.sh` | Throughput comparison |
| Standalone RSS comparison | `DYLD_INSERT_LIBRARIES=./libsmash.dylib ./bench/bench_rss` (or `LD_PRELOAD=` on Linux) | Direct RSS measurement via the standard malloc API |
| Figure generation | `python3 bench/plot_results.py <results.json>` | From paper_results/ JSON |
| Key env var for all runners | `SMASH_COLD_TIMEOUT_SEC=1` | Speed up cooling for faster bench cycles |

## Prerequisites

```bash
# Build with benchmarks enabled
cd build
cmake .. -DSMASH_BUILD_BENCH=ON && make -j$(nproc)

# External tool dependencies
brew install memcached redis rocksdb
# Allocator compare also needs: mimalloc, jemalloc, tcmalloc, hoard (built via FetchContent/find_library)
```

`SMASH_BUILD_BENCH=ON` is the master switch. Two sub-flags gate heavy chunks of the bench tree, both default `ON`:

| Flag | Gates |
|------|-------|
| `SMASH_BUILD_BENCH_DEPS` | The `bench_deps` target (Redis, memcached, RocksDB built from source via ExternalProject_Add). |
| `SMASH_BUILD_BENCH_ALLOCATORS` | The allocator-comparison block — mimalloc + jemalloc + tcmalloc + hoard + mesh + diehard + dieharder targets, plus `bench_allocator_compare.py.in`. Pulls in tcmalloc via Bazel (when `bazel`/`bazelisk` is on PATH and glibc >= 2.35) which uses `bench/tcmalloc_patch_build.cmake` to inject a `cc_binary(libtcmalloc_preload.so)` rule into the upstream `//tcmalloc:BUILD` file. |

Paper experiments need both `=ON`. CI regression runs (`.github/workflows/ci.yml`) set both `=OFF` because the quick benches (`bench_rss`, `bench_sqlite`) don't need any of those allocators or external services, and skipping the heavy paths cuts CI build time from ~10 min to ~3 min.

### Preloadable competing allocators (`allocators/`, `make allocators`)

Separate from the flag above (which *links* allocators into `bench_alloc_*`), `allocators/CMakeLists.txt` builds mimalloc / jemalloc / gperftools-tcmalloc / Hoard from source as **shared libraries** collected in `build/allocators/lib/`, so they can be preloaded into an unmodified app exactly where `libsmash` would go. Same arrangement as `~/git/Hoard/allocators`. Gated by `BUILD_MIMALLOC` / `BUILD_JEMALLOC` / `BUILD_TCMALLOC` / `BUILD_HOARD` (or `BUILD_ALL_ALLOCATORS=ON`), all `OFF` by default — nothing is fetched or configured otherwise. Each is an independent ExternalProject, so it never fights with the static mimalloc that `SMASH_BUILD_BENCH_ALLOCATORS` FetchContents. `-DHOARD_DIR=~/git/Hoard` builds a local Hoard checkout (out of tree) instead of cloning.

Interposition, measured both ways (a test program reporting which library its `malloc` resolves to via `dladdr`, plus the malloc zone name on macOS):

- **Linux** (Ubuntu 22.04, glibc 2.35, the EC2 paper box): all four take over `malloc` under `LD_PRELOAD` — mimalloc, jemalloc, tcmalloc (both `libtcmalloc.so` and `libtcmalloc_minimal.so`), Hoard.
- **macOS** (arm64): only mimalloc (installs a malloc zone from a constructor) and Hoard (alloc8 `__interpose`) interpose. jemalloc and gperftools export `malloc` but nothing binds to them under the two-level namespace, and their zone registration is lazy off their own first `malloc` — which therefore never runs. They still build; the `bench_alloc_*` binaries link them directly.

So preload-based allocator comparisons must run on Linux, which is where the paper runs happen anyway.

## Unified Experiment Runner (ablation + compress-only)

```bash
cd build

# Run all experiments (full — for paper-quality results)
python3 ../bench/run_paper_experiments.py --runs 3

# Quick smoke test (smaller datasets, 1 run)
python3 ../bench/run_paper_experiments.py --quick --runs 1

# Ablation only
python3 ../bench/run_paper_experiments.py --ablation-only --runs 3

# Compress-only only
python3 ../bench/run_paper_experiments.py --compress-only-only --runs 3

# Subset of apps
python3 ../bench/run_paper_experiments.py --apps sqlite,rocksdb --runs 3
```

**Ablation configs** (9 variants, each rebuilds libsmash with different CMake defines):
- B1: Default (baseline Smash)
- B0: System malloc (no Smash)
- DICT: With dictionary training (`SMASH_DICT_TRAIN_SAMPLES=16`)
- T1a: No arenas (`SMASH_NUM_ARENAS=1`)
- T1c: Fast tier only (`SMASH_VERY_COLD_TICKS=9999`)
- T2a: No zero-deferred (`SMASH_ABLATION_NO_ZERO_DEFERRED=ON`)
- T1e: No prefetch (`SMASH_PREFETCH_WINDOW=0`)
- T1f: Single worker (`SMASH_COMPRESSOR_WORKERS=1`)
- B2: No compression (`SMASH_COLD_TICKS=9999`)

**Compress-only** tests 3 configs per app: baseline (system malloc), compress-only (`libsmash_compress_only.dylib`), full Smash.

**Output**: `paper_results/ablation_results.json`, `paper_results/compress_only_results.json`, `paper_results/paper_tables.txt`

## Verifying Paper Claims (`bench/verify_paper_claims.py`)

`run_quick_ci.py` is a regression tripwire; `verify_paper_claims.py` is the explicit "do we still match the paper?" harness. It computes serve/cool-phase RSS reduction (`1 - min_rss/peak_rss`) and checks each workload against the paper's per-app figure with a two-tier scheme: a conservative hard floor fails the run; a shortfall vs the published number only WARNs (a shortfall usually means the bench profile undershoots the full paper workload — the WARN points to `run_paper_experiments.py` for the full-dataset re-check — not a hardware gap). Prints `BEATS paper` when measured >= the claim.

- **In-process apps** (`rss`, `sqlite`, `rocksdb`) run their bench binary directly, in **both** full and large-only mode. Large-only on these is a *no-regression* check, not a paper-reduction check: their allocations are < 1 MiB so large-only passes them through to the system allocator (the large-only compression mechanism is proven by `test_large_only_compression`). This is the default app set.
- **External-service apps** (`memcached`, `redis`, `redis_ext`, `redis_patched`) are full-mode only and slower; they're driven through `run_paper_experiments.py` (which owns the server + protocol-client lifecycle) and read back from the JSON it writes. Opt in via `--apps`.

Needs `-DSMASH_BUILD_BENCH=ON`. The build dir is autodetected from `./build*` (newest libsmash with a `bench/` tree); override with `--build-dir` or `$BUILD_DIR`. Examples:
```
python3 bench/verify_paper_claims.py                      # in-process apps, both modes
python3 bench/verify_paper_claims.py --apps redis,memcached   # external services
```
Measured on the EPYC 9R14 (full datasets): memcached 86%, rocksdb 76%, sqlite 64%, redis 54%, redis-ext 64%, redis-patched 55%, redis-ext-patched 77% — five of seven beat the paper, two match.

**Two things in this harness were broken and reported the compressor as dead.**
Both were found by re-running the benchmarks after a compressor change and
asking why a green suite sat next to a failing paper check:

- `bench_rss` ran with **no smash at all**. Its `AppSpec` had
  `needs_preload=False`, on the stale claim that "bench_rss links smash
  statically" — it links only libdl and allocates through the standard malloc
  API, which is why `run_quick_ci.py` preloads it. So the check measured 0%
  against a 30% floor and could never pass.
- The reduction was parsed from a hard-coded `t=10s` line that **cannot exist**
  under this harness's own settings: `MODE_ENV` pins
  `SMASH_COLD_TIMEOUT_SEC=2` and `bench_rss` samples for `cold_timeout + 5` =
  7 s. It now takes the best reduction across the window and passes
  `--wait 20`, both for the reasons `run_quick_ci.py` already documents (the
  reclaim pipeline is multi-tick and its timing slips under load — measured
  72% at t=6s on one run and nothing inside the 7 s window on the next).

After the fix, three runs report 71.0% for `bench_rss` and 67.9% for sqlite.
The rocksdb rows need `-DSMASH_BUILD_BENCH_DEPS=ON`, which the CI build (and
any build following the Benchmarks section above) does not set.

**The benchmark that does discriminate compressor work is `bench_sqlite`.**
`bench_rss` saturates — 72% for every library built in this session, before and
after the syscall batching — while sqlite separates them cleanly: **60.7–60.8%
before the PROT_READ arm batching and 67.7–67.9% after**, two runs each. Use it,
not `bench_rss`, to tell whether a compressor change did anything.

`bench_churn_reheat` exits 140 (SIGUSR2) unless `SMASH_STATS_SIGNAL=1` is set:
it signals itself for the stats dump, and with the handler off by default the
disposition kills it. That happens **with no preload at all**, so it is the
benchmark's own requirement, not a smash fault.

## Application Benchmark Shell Scripts

Individual app benchmarks with detailed output (A/B comparison tables):

```bash
cd build

# RocksDB (compares baseline, smash, rocksdb-lz4, rocksdb-zstd, smash+lz4)
bash bench/bench_rocksdb.sh [--quick]

# Memcached (fill -> cool -> serve -> cold re-access)
bash bench/bench_memcached.sh [--quick]

# Redis
bash bench/bench_redis.sh [--quick]

# Multi-allocator comparison on Redis/Memcached
bash bench/bench_redis_alloc.sh
bash bench/bench_memcached_alloc.sh
```

## Peak RSS comparison (`bench/run_peak_compare.py`)

From upstream #125. glibc against smash, `SMASH_EAGER_FILL=1`, `SMASH_PEAK_GUARD=1` and both, in randomized interleaved rounds, full and/or large-only mode. RSS is sampled from `/proc/<pid>/statm` every 20 ms until the benchmark prints `METRIC workload_done` (teardown is left out); the peak is the larger of the samples' maximum and the benchmark's own `VmHWM` (`METRIC hwm_rss_mb`); avgRSS is the area under the samples over the duration. smash runs write `SMASH_PRESSURE_LOG` and report compressions, faults back and shadow discards. Benchmarks: `sqlite` (`--sqlite-rows`, `--sqlite-batch` commits every N rows), `rss` (a paced fill written once: `--rss-total-mb`, `--rss-fill-sec`), `rocksdb`. Linux only. `bench_sqlite --batch`, `bench_rss --fill-sec` and the two METRIC lines came with it; the benchmarks' defaults are unchanged. Results: [docs/PEAK.md](../docs/PEAK.md).

```
python3 bench/run_peak_compare.py --build-dir build --bench sqlite --sqlite-rows 1000000 --runs 5 \
    --configs glibc,smash,smash_eager,smash_guard,smash_both --modes full --json peak.json
```

## Allocator Substrate Comparison (RQ5)

Standalone benchmark measuring page compressibility across allocators:

```bash
cd build

# Run the configured Python runner
python3 bench/bench_allocator_compare.py

# Or run individual allocator benchmarks directly
./bench/bench_alloc_system --data json --size 64 --count 100000
./bench/bench_alloc_mimalloc --data kv --size 256
# With Smash interposition:
DYLD_INSERT_LIBRARIES=./libsmash.dylib ./bench/bench_alloc_system --data mixed --size 128
```

Available allocator binaries: `bench_alloc_{system,mimalloc,jemalloc,tcmalloc,hoard,diehard,dieharder}` and `*_zero` variants.

## Algorithm Comparison (RQ3)

```bash
cd build
./bench/bench_algo_compare    # Compression ratios + throughput across LZ4/zstd/WKdm
```

## In-Process Benchmarks (C++)

```bash
cd build
./bench/bench_sqlite [--quick]    # SQLite in-memory DB benchmark
./bench/bench_rocksdb [--quick]   # RocksDB block cache benchmark
```

## Generating Figures

```bash
cd paper/figures
python3 plot_all.py              # Main figures (rss_reduction, ablation, algo_compare, etc.)
python3 plot_rss_timeline.py     # RSS over time (Figure 7)
python3 plot_cdf.py              # Cold-access latency CDF (Figure 8)
```

## Building the Paper

```bash
cd paper && pdflatex paper && bibtex paper && pdflatex paper && pdflatex paper
```

## Application-Specific Configuration

### Redis

Redis's event loop and background tasks can prevent Smash from compressing pages effectively. By default, Redis touches heap pages frequently via:

- **Event loop timer** (`hz` setting): Runs background tasks at 10 Hz by default
- **Active defragmentation** (`activedefrag`): Scans memory for fragmentation
- **Incremental rehashing** (`activerehashing`): Resizes hash tables incrementally
- **Lazy-free operations**: Background deletion of large objects

To achieve effective compression with Smash, disable these background activities:

```bash
redis-server --port 6379 \
    --hz 1 --dynamic-hz no \          # Minimize event loop frequency
    --activedefrag no \               # Disable active defragmentation
    --activerehashing no \            # Disable incremental rehashing
    --lazyfree-lazy-user-del no \     # Synchronous deletes
    --lazyfree-lazy-expire no \       # Synchronous expirations
    --lazyfree-lazy-eviction no \     # Synchronous evictions
    --maxmemory-policy noeviction \   # Prevent LRU eviction touching pages
    --save "" --appendonly no         # Disable persistence
```

**EC2 benchmark results (200K ops, 2KB values, 20s cooling):**

**Standard workload (SET -> cool -> GET):**
| Config | Fill RSS | Min RSS | Reduction | AUC |
|--------|----------|---------|-----------|-----|
| jemalloc (default) | 333 MB | 332 MB | 0.4% | 6651 MB*s |
| jemalloc (bg disabled) | 334 MB | 333 MB | 0.4% | 6672 MB*s |
| **Smash (bg disabled)** | 382 MB | 204 MB | **47%** | **4388 MB*s** |

**Extended workload (SET -> DELETE 50% -> cool -> GET):**
| Config | Fill RSS | Min RSS | Reduction | AUC |
|--------|----------|---------|-----------|-----|
| jemalloc (bg disabled) | 333 MB | 331 MB | 0.7% | 6623 MB*s |
| Smash (bg disabled) | 386 MB | 637 MB | **-65%** | 12750 MB*s |

Key findings:
- **Disabling background tasks has no effect on jemalloc** (RSS, AUC identical)
- **Standard workload: Smash achieves 47% RSS reduction and 34% lower AUC**
- **Extended workload: Smash shows NEGATIVE benefit** (-65% RSS, +93% AUC) because DELETE operations cause decompression, and the fragmented pages don't re-compress well

Without these flags, Redis's background tasks keep pages warm and Smash cannot compress them effectively.

## OpenFOAM: three cases against glibc and upstream master (2026-12-18)

An application run from outside the tree, kept here for its numbers; nothing in `bench/` drives it. ESI OpenFOAM v2606 (the distribution's package), serial, on a 4-vCPU x86-64 VM with 30 GiB (no AVX, Ubuntu 26.04, glibc 2.43, kernel 7.0, THP `madvise`). The libraries are this branch at `c2f1a7c` and upstream master at `2350f09`, both the default build type, preloaded in full mode. One run at a time, the order rotated each round; wall time and `rusage` from `wait4`, RSS sampled from `/proc/<pid>/status` (the mean is over the samples, the peak is `ru_maxrss`). Every run of a case printed the same last residuals and continuity errors, whatever the allocator.

Cases, all from OpenFOAM's tutorials:

- **rotorDisk**: `incompressible/simpleFoam/rotorDisk` with the background mesh refined to 58 x 108 x 58 (3,504,206 cells after `snappyHexMesh`), 30 iterations of `simpleFoam`. 4.8 GiB peak under glibc.
- **motorBike**: `incompressible/simpleFoam/motorBike` as it ships, meshed serially (353,578 cells), 500 iterations of `simpleFoam`.
- **motorBike mesher**: that case's `snappyHexMesh -overwrite`.
- **damBreak**: `multiphase/interFoam/laminar/damBreak` as it ships (2,268 cells), 501 steps of `interFoam`.

Two things about upstream master decide how its columns read:

- **Master as it stands dies at the start of every OpenFOAM program** (SIGSEGV, stack overflow). `libOpenFOAM.so` defines `malloc` as a wrapper around `__libc_malloc`. `SystemAllocFns::resolve()` takes `dlsym(RTLD_NEXT, "malloc")`, which is that wrapper; libsmash exports `__libc_malloc` too, so the wrapper calls back into smash, and master routes the call to the system allocator again (the caller on record is still glibc's stdio site): `systemCallerMalloc` -> OpenFOAM's `malloc` -> libsmash's `__libc_malloc` -> `systemCallerMalloc`. The "master" runs are master with one change, `resolve()` asking for `__libc_malloc`, `__libc_free`, `__libc_calloc` and `__libc_realloc` first. **This branch had the same defect when these runs were made** (`c2f1a7c`; fixed since, [defect-history.md](defect-history.md), `test_malloc_wrapper*`). On that VM it died under `SMASH_LARGE_ONLY=1` (every small allocation goes to the system allocator there) and ran in full mode, which is the mode of every figure here. In full mode the wrapper took the system allocator's blocks back into the arena instead: the buffer OpenFOAM's `blockMesh` gets for its standard output was in smash's arena under that library and is glibc's with the fix (`smash_in_arena` asked in the debugger: 1 and 0). The cases were run again with the fix on 2026-12-19, below: in full mode nothing moves. The same fix for upstream master is on the branch `fix/system-malloc-wrapper`, cut from it.
- **Under master part of the solver's memory is glibc's.** Its versioned `operator new` entries do not record their caller (this branch's do, `ALLOC8_SET_CALLER_RA`; [defect-history.md](defect-history.md)), so a `new[]` that follows an `fopen` is routed as a stdio allocation: in the debugger a 17.7 MB `new[]` from `polyMesh`'s constructor sits in `systemCallerMalloc` with `fopen64+31` as its caller. Resident in glibc's `[heap]` after a minute of the solver: 357 of 648 MiB on motorBike and 612 of 3,495 MiB on rotorDisk under master, nothing under this branch. Master was not rerun with that corrected.

Medians; percentages against stock glibc. "THP + 40 s" is `SMASH_THP=1 SMASH_COLD_TIMEOUT_SEC=40` (master has no `SMASH_THP`); "glibc THP" is `GLIBC_TUNABLES=glibc.malloc.hugetlb=1`; "run cache" is `SMASH_RUN_CACHE_MIB=128`.

rotorDisk, 2 runs each:

| Run | Wall s | | s / iteration | sys s | Faults (M) | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|---|---|---|
| glibc | 465.6 | | 15.27 | 59 | 69 | 3838 | | 4837 | |
| glibc THP | 381.8 | -18.0 % | 12.57 | 16 | 1.2 | 3937 | +2.6 % | 4924 | +1.8 % |
| master | 601.2 | +29.1 % | 19.89 | 205 | 153 | 3489 | -9.1 % | 4474 | -7.5 % |
| branch | 565.7 | +21.5 % | 18.63 | 200 | 180 | 2904 | -24.3 % | 3888 | -19.6 % |
| master, 40 s | 579.6 | +24.5 % | 19.16 | 186 | 153 | 3521 | -8.2 % | 4442 | -8.2 % |
| branch, 40 s | 577.9 | +24.1 % | 19.00 | 198 | 180 | 2932 | -23.6 % | 4106 | -15.1 % |
| branch, THP + 40 s | 451.6 | -3.0 % | 14.88 | 66 | 18 | 2973 | -22.5 % | 4090 | -15.4 % |

The two THP + 40 s runs took 418 and 485 s, the two "branch, 40 s" runs 555 and 601 s; the others repeated within 1 %.

motorBike solver, 2 runs each:

| Run | Wall s | | s / iteration | sys s | Faults (M) | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|---|---|---|
| glibc | 437.3 | | 0.869 | 18 | 18 | 796 | | 911 | |
| glibc THP | 375.3 | -14.2 % | 0.747 | 4 | 0.04 | 798 | +0.2 % | 913 | +0.2 % |
| master | 431.7 | -1.3 % | 0.856 | 24 | 21 | 764 | -4.0 % | 878 | -3.6 % |
| branch | 572.6 | +30.9 % | 1.140 | 218 | 199 | 571 | -28.2 % | 802 | -11.9 % |
| master, 40 s | 427.8 | -2.2 % | 0.848 | 21 | 21 | 769 | -3.4 % | 868 | -4.7 % |
| branch, 40 s | 610.0 | +39.5 % | 1.214 | 225 | 199 | 590 | -25.8 % | 798 | -12.4 % |
| branch, THP + 40 s | 501.0 | +14.6 % | 0.996 | 125 | 86 | 609 | -23.4 % | 809 | -11.2 % |
| branch, run cache | 470.6 | +7.6 % | 0.935 | 82 | 75 | 599 | -24.6 % | 829 | -9.0 % |
| branch, run cache, THP + 40 s | 421.9 | -3.5 % | 0.837 | 44 | 29 | 633 | -20.5 % | 834 | -8.5 % |
| master, `SMASH_LARGE_CACHE_MB=0` (1 run) | 429.7 | | 0.853 | 24 | 21 | 762 | -4.3 % | 870 | -4.5 % |

glibc's two runs took 425 and 450 s, and a third, beside the last row, 422 s.

motorBike mesher, 2 runs each:

| Run | Wall s | | sys s | Faults (M) | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|---|---|
| glibc | 133.8 | | 1.2 | 1.1 | 536 | | 843 | |
| glibc THP | 121.5 | -9.2 % | 0.4 | 0.02 | 533 | -0.7 % | 844 | +0.1 % |
| master | 149.8 | +12.0 % | 19 | 10 | 667 | +24.3 % | 986 | +16.9 % |
| branch | 152.6 | +14.0 % | 21 | 17 | 409 | -23.7 % | 699 | -17.1 % |
| master, 40 s | 146.0 | +9.1 % | 17 | 10 | 671 | +25.2 % | 977 | +15.9 % |
| branch, 40 s | 154.7 | +15.6 % | 21 | 17 | 419 | -21.9 % | 701 | -16.8 % |
| branch, THP + 40 s | 145.5 | +8.7 % | 12 | 7.6 | 439 | -18.2 % | 715 | -15.1 % |

damBreak, 10 runs each (3 s, 60 MiB: nothing to save, and each library adds a few MiB of its own):

| Run | Wall s | | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|
| glibc | 3.1 | | 60 | | 65 | |
| master | 3.2 | +2.9 % | 66 | +10.6 % | 70 | +7.0 % |
| branch | 3.1 | +0.0 % | 63 | +5.5 % | 69 | +5.0 % |

What they say:

- **The saving is mostly freed memory given back, and the price is the faults that bring it in again.** On the motorBike solver the branch takes 199 M page faults against glibc's 18 M and spends 218 s in the kernel against 18 s: the solver frees and reallocates its work arrays (a scalar field is 2.7 MiB there) every iteration, and a freed arena block takes the release path. The run cache, which is off by default, takes 31 % over glibc down to 8 % for 3.6 points of the saving; with huge pages and a cold floor longer than an iteration the run is level with glibc at 20 % less memory.
- **Master's block cache is not why master is level with glibc on motorBike.** Switched off (`SMASH_LARGE_CACHE_MB=0`, last row), nothing moves, though the switch works: churning 2.7 MiB blocks through master takes 3.5 faults a round with the cache and 1040 without. The memory in question is in glibc's heap (above).
- **rotorDisk**: the branch is 6 % faster than master on 17 % less memory. Against glibc with huge pages, which is 18 % faster than stock glibc for 2.6 % more memory, the branch's best row is still 18 % slower.
- **The mesher** costs the same time under both libraries; master holds 24 % more memory than glibc there and the branch 24 % less.

Not measured: more than two runs of the three long cases; master with its `operator new` entries corrected; a parallel (MPI) run, which that VM's CPU cannot start; arm64. From the second mesher round on, another user's job held one of the four CPUs (the damBreak table, the run-cache rows and the last motorBike row were measured beside it); glibc's third motorBike run is from that period.

### The cases again with the malloc-wrapper fix, and large-only mode (2026-12-19)

The same VM, cases, runner and build type, a day later. "Branch" and "master" are now the two with the fix ([defect-history.md](defect-history.md); for master the branch `fix/system-malloc-wrapper`, which for OpenFOAM resolves the same four functions as the change the master rows above were measured with). "Branch before the fix" is `c2f1a7c` again, the library of the tables above, as the control for the day. Large-only is `SMASH_LARGE_ONLY=1`, which started no OpenFOAM program before the fix. All 96 runs ended with status 0 and each case printed the same last residuals in every run. Another user's job held one of the four CPUs when the queue started and was gone when it ended, four hours later; when it stopped was not recorded. The order was rotated within each round, so the rows of a table met the same conditions.

rotorDisk, 2 runs each:

| Run | Wall s | | s / iteration | sys s | Faults (M) | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|---|---|---|
| glibc | 479.6 | | 15.77 | 63 | 69 | 3835 | | 4837 | |
| branch before the fix | 579.1 | +20.7 % | 19.09 | 202 | 182 | 2892 | -24.6 % | 3877 | -19.8 % |
| branch | 583.4 | +21.6 % | 19.21 | 209 | 181 | 2897 | -24.5 % | 3887 | -19.6 % |
| branch, large-only | 585.8 | +22.1 % | 19.30 | 212 | 180 | 3163 | -17.5 % | 4129 | -14.6 % |
| master | 620.8 | +29.4 % | 20.54 | 217 | 153 | 3508 | -8.5 % | 4381 | -9.4 % |
| master, large-only | 622.6 | +29.8 % | 20.63 | 215 | 153 | 3515 | -8.3 % | 4465 | -7.7 % |

motorBike solver, 2 runs each:

| Run | Wall s | | s / iteration | sys s | Faults (M) | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|---|---|---|
| glibc | 419.6 | | 0.833 | 20 | 18 | 796 | | 911 | |
| branch before the fix | 589.9 | +40.6 % | 1.175 | 237 | 199 | 570 | -28.3 % | 796 | -12.6 % |
| branch | 586.0 | +39.7 % | 1.166 | 230 | 199 | 572 | -28.1 % | 801 | -12.1 % |
| branch, large-only | 582.8 | +38.9 % | 1.160 | 224 | 198 | 653 | -17.9 % | 793 | -12.9 % |
| master | 424.4 | +1.1 % | 0.842 | 25 | 21 | 763 | -4.1 % | 877 | -3.8 % |
| master, large-only | 424.4 | +1.1 % | 0.843 | 24 | 21 | 779 | -2.1 % | 894 | -1.8 % |

Every configuration's second run was 4 to 5 % slower than its first here (glibc 412 and 427 s, the branch 579 and 593 s).

motorBike mesher, 2 runs each:

| Run | Wall s | | sys s | Faults (M) | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|---|---|
| glibc | 122.5 | | 1.4 | 1.3 | 531 | | 843 | |
| branch before the fix | 147.2 | +20.2 % | 21 | 17 | 413 | -22.1 % | 703 | -16.7 % |
| branch | 146.3 | +19.5 % | 21 | 17 | 415 | -21.8 % | 701 | -16.8 % |
| branch, large-only | 145.0 | +18.4 % | 19 | 17 | 444 | -16.4 % | 756 | -10.3 % |
| master | 146.3 | +19.5 % | 19 | 10 | 666 | +25.6 % | 967 | +14.8 % |
| master, large-only | 145.8 | +19.1 % | 16 | 9.1 | 623 | +17.4 % | 886 | +5.1 % |

damBreak, 10 runs each:

| Run | Wall s | | Mean RSS MiB | | Peak RSS MiB | |
|---|---|---|---|---|---|---|
| glibc | 3.1 | | 60 | | 66 | |
| branch before the fix | 3.0 | -0.7 % | 63 | +5.3 % | 69 | +4.6 % |
| branch | 3.0 | -0.5 % | 63 | +5.2 % | 69 | +4.5 % |
| branch, large-only | 3.2 | +3.4 % | 63 | +4.1 % | 68 | +3.3 % |
| master | 3.2 | +3.6 % | 66 | +10.3 % | 70 | +6.6 % |
| master, large-only | 3.1 | +2.5 % | 65 | +8.4 % | 69 | +5.6 % |

What they say:

- **The fix changes no figure in full mode.** Beside the library before it, wall time is within 0.8 % and mean RSS within 0.5 % on every case, inside what two runs of one configuration differ by. What it moves there is the stream buffers and the loader's blocks.
- **Large-only mode costs the branch the same time as full mode and saves a quarter to a third less**: mean RSS 17.5 % under glibc against 24.5 % on rotorDisk, 17.9 against 28.1 on the motorBike solver, 16.4 against 21.8 on the mesher. The page faults are the same in both modes (180 M and 181 M on rotorDisk, 198 M and 199 M on motorBike).
- **Master reads the same in both modes**, and as it did a day earlier: 29 % over glibc on rotorDisk for 8 % less memory, level with glibc on the motorBike solver, and more memory than glibc on the mesher (25.6 % more in full mode, 17.4 % in large-only).
- **The percentages are against the day's glibc**, which was faster than the day before on the motorBike solver (420 s against 437) and the mesher (122.5 against 133.8), slower on rotorDisk (480 against 466). The libraries' own times moved less: the branch before the fix took 566, 573 and 153 s then and 579, 590 and 147 s now. So the branch's 40 % over glibc on the motorBike solver and the table above's 31 % are one library on two days.

Not measured with the fix: the rows with huge pages, a 40 s cold floor or the run cache; more than two runs of the long cases.

## Benchmark Result Provenance

Every results JSON written by `bench/run_paper_experiments.py` (`ablation_results.json`, `compress_only_results.json`) carries:

- **Top-level `_sessions[]`** appended per runner invocation: timestamp_utc, runs_requested, quick flag, apps list, `system_info` (hostname, platform, CPU, cores, mem_gib, page_size, tool versions for cmake/gcc/clang/redis-server/memcached), `smash_env_at_start` (snapshot of all `SMASH_*` env vars), and `bench_params` (the actual keys/value_size/num_clients/cool_sec/server_flags used by each `run_*` function).
- **Per-(app, config) `provenance`**: `cmake_flags`, `smash_env`, `source_hash` (SHA-256 of `src/` + `include/` + top-level `CMakeLists.txt`; catches uncommitted edits), `libsmash_sha256` and `libsmash_mtime`, `git_head` and `git_dirty`.

When `git_head` is `null` (e.g., directory populated via rsync), `source_hash` is the authoritative "what code was measured" value. Helpers live in the runner: `collect_system_info()`, `collect_source_hash()`, `collect_git_info()`, `collect_smash_env()`, `build_provenance()`.

## Benchmark-only dependencies (moved from CLAUDE.md, 2026-12-23)

Benchmark-only deps (built by `-DSMASH_BUILD_BENCH_DEPS=ON`, all vendored via
ExternalProject into `build/bench/deps/`): Redis 8.0.2, Valkey 9.1.0,
memcached 1.6.34, RocksDB v9.8.4, LevelDB 1.23, and **Snappy 1.2.1** — vendored
so LevelDB builds with SST compression enabled and `bench_leveldb` links a
static libsnappy.a (no reliance on a system libsnappy).
