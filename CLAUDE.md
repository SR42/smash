# CLAUDE.md - Project Guide for Claude Code

## What is smash?

A compression-aware memory allocator that transparently compresses cold pages to reduce RSS. It interposes on malloc/free via alloc8 and uses signal-based fault handling to decompress on access.

## Build

```bash
# alloc8 is cloned automatically via FetchContent on first configure.
# To use a local checkout instead: cmake .. -DALLOC8_DIR=/path/to/alloc8
mkdir build && cd build
cmake .. && make -j$(nproc)

# With benchmarks
cmake .. -DSMASH_BUILD_BENCH=ON && make -j$(nproc)
```

## Test

```bash
cd build && ctest --output-on-failure
```

All tests must pass (`ctest` lists them; some are macOS-only). CI (`.github/workflows/ci.yml`) runs the full suite on `ubuntu-latest` (x86-64), `ubuntu-24.04-arm` (aarch64 — an aarch64-only uffd SIGBUS once slipped past x86-only CI) and `macos-latest` on every push and PR, plus a `stress` job (long `soak_test` in both modes with the kill switch toggling, `fork_stress_test` for issue #61, and a ThreadSanitizer build of the in-process unit tests, all gating). Every Linux/macOS test job also runs a **regression coverage gate** (`tests/ci/check_regression_coverage.py` on ctest's `--output-junit`): each fixed bug's regression test must be registered, run and pass on the platforms the bug affects, with no exit-77 skip and no `SKIP` in its output (ctest hides a passing test's output, so a test that returns 0 after skipping looks like a pass). Add a row to its `REQUIRED` table with every fix. `nightly.yml` (daily, ~1 h per job) repeats that set 3x, runs `bench/fork_stress_loop.sh` 20x per mode and a 5-minute soak per mode, with and without `SMASH_TRACK_EXTERNAL=1`. The safety tests (`test_safety`, `test_kill_switch_*`, `test_watchdog_*`, `test_slo_controller*`, `test_soak*`, `test_fork_stress*`) are described in [agents/safety.md](agents/safety.md). Many of the tests are end-to-end under `DYLD_INSERT_LIBRARIES` / `LD_PRELOAD`:

- `test_arena_routing` guards call-site arena routing — the invariant behind the paper's compression-homogeneity claim. Runs a program with 32 distinct noinline allocation sites under interposition and asserts, via the exported `smash_arena_for(ptr)` query, that they do **not** all collapse into one arena. This is the regression guard for the LTO/wrapper return-address bug: under dynamic interposition the return address seen inside the allocator can point into the wrapper library instead of the app, collapsing every call site into one arena (homogeneity 0%). Fast and deterministic (no compressor): full mode routes 256 B allocations through the slab, and `SMASH_CPU_ARENA=0` + default thread-hash-off make the arena a pure function of the return address, so a buggy capture yields exactly 1 distinct arena. Verified as a real discriminator (injecting a constant RA makes it fail with `distinct_arenas=1`). Must run under interposition — a direct-linked call would never exercise the wrapper path where the bug lives.

- `test_external_mapping` (uses a live compressor) exercises the `SMASH_TRACK_EXTERNAL=1` registration path. The ctest invocation sets the env var; without it the test would silently no-op (registration path gated).
- `test_external_patterns` / `test_external_patterns_large_only` are the **same executable** (`external_patterns_test.cpp`, `SMASH_TRACK_EXTERNAL=1`, run in both malloc modes) covering what bundled allocators, CPython arenas and coroutine libraries do to tracked memory: each case first drives its region to compressed (PROT_NONE per `/proc/self/maps` / `mach_vm_region`, or — Linux uffd reclaim — not resident per `/proc/self/pagemap`), then applies `madvise(DONTNEED/FREE)` (must read zero / old-or-zero), partial `munmap`, `MAP_FIXED` anon and file over it, `mremap`, `mprotect`, an app guard page, `fork`, `MAP_SHARED|MAP_ANON` (never compressed), `sbrk` growth, a fully signal-masked reader thread, `mlock`, an untouched `MAP_NORESERVE` reservation, `MADV_HUGEPAGE`, a suspended `makecontext` coroutine stack, aging near `vm.max_map_count`, 2 GiB of 1 MiB mmap/munmap churn (slot recycling), and the hazard guards: RWX (`exec`) and `MAP_LOCKED` regions never compressed, `MADV_WIPEONFORK` (child must read zeros), `MADV_DONTFORK`, `MADV_POPULATE_WRITE` on compressed pages, `MADV_GUARD_INSTALL` (skips < 6.13), the app's own userfaultfd (`appuffd`), and fork with scattered compressed pages (`forkvma`: the parent's VMA count must settle back; `forkcap`: near `vm.max_map_count`, the child must read every page). `EXTPAT_KEEPGOING=1` reports every failing case instead of stopping at the first; `external_patterns_test <case>` runs one.
- `test_iouring_pin` / `test_iouring_liburing` (+ `_large_only`, Linux): an io_uring fixed buffer registered behind libsmash's back must still receive `READ_FIXED` data after going cold (uffd mode: `UFFDIO_MOVE` refuses the pinned pages; skips 77 in classic mode), and liburing's `io_uring_register_buffers` of a compressed buffer must succeed (built only when liburing is found).
- `-DSMASH_TEST_FORCE_TRACK_EXTERNAL=ON` runs every test with `SMASH_TRACK_EXTERNAL=1` (CI job `te-forced`, all three platforms).
- `test_stdio_first_fill` / `_large_only` open, read and close a file with pauses past the cold timeout, so a stream's lazily-malloc'd stdio buffer is a recycled chunk on a compressed page; libc's internal `read()` into it must not fail the stream (see agents/syscall-compat.md).
- `test_malloc_compression` and `test_large_only_compression` are the **same executable** (`mode_compression_test.cpp`) run twice, differing only in `SMASH_LARGE_ONLY` (`0` = full, `1` = large-only — the production-supported config). The mode is read from the env at runtime, never a compile flag, so the two modes execute byte-identical assertions and cannot drift apart in coverage. The body allocates large chunks (≥ 1 MiB, so they clear `kLargeAllocVmThreshold` and enter the compressible VmRegion in **both** modes) interleaved with small chunks (≤ 16 KiB — smash slab in full mode, system passthrough in large-only). It sleeps past `SMASH_COLD_TIMEOUT_SEC`, sends `SIGUSR2`, parses `compressed=N` from the stats line, asserts `N > 0`, then verifies a byte-exact read-back of **both** classes — proving full-mode slab integrity / large-only passthrough is never corrupted, and that fault-decompress restores the compressed large chunks. (Registered via the `add_mode_compression_test(name, large_only)` helper in `tests/CMakeLists.txt`.)
- `test_observe_full` / `test_observe_large_only` (same executable, `observe_mode_test.cpp`, `SMASH_LARGE_ONLY=0/1`) run under `SMASH_MODE=observe` and assert from the `SMASH_OBSERVE_REPORT` JSON that cold regions are projected, a hot region is not, rewriting a projected region counts refaults, SIGUSR2 stats show `compressed=0 shadow=0`, RSS keeps every page, and all data reads back. `test_observe_projection_full` / `_large_only` (`observe_projection_test.cpp`) check the projection's refault-backoff hold and, on Linux, its referenced-bits read signal. `test_smash_estimate` / `test_smash_estimate_referenced` (Linux only) run `smash-estimate -- estimate_target` unprivileged. See [agents/estimator.md](agents/estimator.md).
- `test_cgroup_policy_full` and `test_cgroup_policy_large_only` are one executable (`cgroup_policy_test.cpp`) run in both modes with `SMASH_CGROUP_ROOT` pointing at a fake cgroup directory written by the `cgroup_fake_setup` fixture (`tests/make_fake_cgroup.cmake`: memory.current 1 MiB under a 100 MiB memory.max). Asserts the stats line reports `cg=2` (policy active, critical level), that resident idle pages still compress (`compressed>0`), and a byte-exact read-back. `test_cgroup_monitor` unit-tests the parsers, the pure `decide()` policy and the Monitor on a fake pod/container tree.
- `test_peak_fill` and `test_peak_fill_large_only` are the same executable (`peak_fill_test.cpp`) run with `SMASH_LARGE_ONLY=0/1` and `SMASH_EAGER_FILL=1` at the **default** cold timeout. It writes 192 MiB of compressible data in 1 MiB chunks paced over 8 s (each chunk written once) and asserts the RSS growth over the fill stays below 0.65x the bytes written, then verifies every byte. Measured: 0.41 (the x86-64 test host) / 0.31 (macOS) with eager fill, 1.00 with `SMASH_EAGER_FILL=0` (so the bound discriminates: without eager compression nothing can go cold before the fill ends).
- `test_compression_ratio` (in-process, direct-linked, no compressor thread) compresses a realistically-compressible page with LZ4 and zstd and asserts the achieved ratio against the paper's RQ2 figures (evaluation.tex: LZ4 4.7–12.3×, zstd-1 8.8–20.4×). Two-tier: a hard floor that fails the test (2.5× LZ4 / 4× zstd — catches "stored uncompressed" regressions) plus a WARN if it falls short of the paper's best-case number. Also asserts byte-exact roundtrip. Unlike `test_malloc_compression` (which only checks compression *happened*), this pins the codec *ratio*.

- `test_report` / `test_report_large_only` run `tests/report_test.cpp` (compress, fault back, exit) under interposition with `SMASH_REPORT=path` + `SMASH_METRICS_FILE=path`, and `tests/check_report.sh` asserts the report shows compressions, decompression faults and latency quantiles, and that the Prometheus file is well-formed, histogram-consistent and written atomically (no `.tmp.` left).
- `test_launcher` / `test_launcher_large_only` drive `build/bin/smash` (`tests/check_launcher.sh`): library discovery relative to the script, preload, `--report` (including the zero-compression hint for a short process), `smash stats` refusing a target without `SMASH_STATS_SIGNAL=1` and delivering with `--stats-signal`, and the macOS SIP warning.
- `test_profile_*` (6 environments, one binary) pin `SMASH_PROFILE` resolution: profile values apply, explicit variables win, `balanced` equals unset.
After ctest, CI also runs `bench/run_quick_ci.py` which drives `bench_rss` (in-process: 64 MiB compressible alloc → ≥30 % peak-RSS reduction at t=10 s) and `bench_sqlite --quick` under the preloaded libsmash (≥5 % cooling-phase RSS reduction). Local baselines are ~46 % and ~13 % respectively, so the thresholds are well below noise; a real regression in the compressor or the malloc-interposed path will trip them. Configured with `-DSMASH_BUILD_BENCH=ON -DSMASH_BUILD_BENCH_DEPS=OFF -DSMASH_BUILD_BENCH_ALLOCATORS=OFF` so the CI build skips Redis/memcached/RocksDB/tcmalloc/jemalloc/hoard/mesh/etc. — only the smash-internal benches are needed.

### Verifying paper claims end-to-end (`bench/verify_paper_claims.py`)

`run_quick_ci.py` is a regression tripwire; `verify_paper_claims.py` is the explicit "do we still match the paper?" harness. It computes serve/cool-phase RSS reduction (`1 − min_rss/peak_rss`) and checks each workload against the paper's per-app figure with a two-tier scheme: a conservative hard floor fails the run; a shortfall vs the published number only WARNs (a shortfall usually means the bench profile undershoots the full paper workload — the WARN points to `run_paper_experiments.py` for the full-dataset re-check — not a hardware gap). Prints `✓ BEATS paper` when measured ≥ the claim.

- **In-process apps** (`rss`, `sqlite`, `rocksdb`) run their bench binary directly, in **both** full and large-only mode. Large-only on these is a *no-regression* check, not a paper-reduction check: their allocations are < 1 MiB so large-only passes them through to the system allocator (the large-only compression mechanism is proven by `test_large_only_compression`). This is the default app set.
- **External-service apps** (`memcached`, `redis`, `redis_ext`, `redis_patched`) are full-mode only and slower; they're driven through `run_paper_experiments.py` (which owns the server + protocol-client lifecycle) and read back from the JSON it writes. Opt in via `--apps`.

Needs `-DSMASH_BUILD_BENCH=ON`. The build dir is autodetected from `./build*` (newest libsmash with a `bench/` tree); override with `--build-dir` or `$BUILD_DIR`. Examples:
```
python3 bench/verify_paper_claims.py                      # in-process apps, both modes
python3 bench/verify_paper_claims.py --apps redis,memcached   # external services
```
Measured on the EPYC 9R14 (full datasets): memcached 86%, rocksdb 76%, sqlite 64%, redis 54%, redis-ext 64%, redis-patched 55%, redis-ext-patched 77% — five of seven beat the paper, two match.

## Project Structure

```
include/smash/          Public API headers (config.h, smash.h)
src/
  core/                 Allocator core: bootstrap_alloc, size_classes, span, page_map, slab, large_alloc, thread_cache
  vm/                   Virtual memory: platform_mem, vm_region, page_state, fault_handler
  compress/             Compression: compress_engine (LZ4/zstd/zstd+dict), compress_store, compressor_thread
  util/                 Utilities: bitops, spinlock, intrusive_list
  smash_heap.h/.cpp     Main allocator singleton + alloc8 integration
tests/                  Unit + integration tests
bench/                  Benchmarks (throughput, compression ratio, RSS, latency)
```

## Architecture

- **Header-only internals**: Most code lives in headers under `src/`. Only `smash_heap.cpp` is compiled.
- **BootstrapAlloc**: All internal metadata allocated from a bump allocator (never calls malloc). Critical for avoiding reentrancy in the fault handler.
- **Arena-based allocation**: 4 arenas (`kNumArenas`). `callsiteArena()` hashes the application's allocation call site to route allocations from the same call site to the same arena. The return address comes from `alloc8_caller_ra` — an initial-exec TLS hint stored by alloc8's wrapper entries (`replace_malloc`, `custommalloc`, `operator new`, ...), read via `appCallerRA()`. Never use `__builtin_return_address(N)` inside smash for routing: the frame count between the app and smash depends on inlining/LTO/tail-call decisions and silently collapses all call sites into one (debug with `SMASH_ARENA_TRACE=1`). Pages within an arena contain similar data → better compression ratios. `Slab slabs_[kNumArenas * kNumClasses]` flat 2D array.
- **Zero-on-free (deferred)**: All zeroing is deferred to the compressor thread's `zeroFreeSlots()` — no zeroing occurs in the `free()` critical path. Uses non-temporal stores (`ntZeroMemory`) to avoid cache pollution. This makes partial pages compress well (zero runs → high compression ratios).
- **PageState machine**: EMPTY → ACTIVE → ACTIVE_MONITORING → COMPRESSING → COMPRESSED → ACTIVE. CAS transitions ensure safe coordination between compressor thread and fault handler.
- **CompressEngine**: Supports LZ4, zstd, and zstd+dictionary. Algorithm packed in top 2 bits of `CompressedPageInfo::comp_size`. All zstd contexts pre-allocated via `ZSTD_customMem` routing to BootstrapAlloc.
- **Algorithm tiering (single-shot, ROI-driven)**: ROI model picks fast tier (zstd-1 by default; LZ4 if `SMASH_USE_LZ4`) or deep tier (zstd-9) per page **at initial compression time**. There is no later upgrade path; once a page is compressed, the chosen blob stays as-is until the page is decompressed by access. `AlgoProfile` carries `algo + zstd_level` so the calibrated profile reflects what's actually run; calibration in `compression_roi.h::calibrate()` benchmarks the actual fast-tier algorithm.
- **Adaptive per-bucket cost**: `SizeClassStats` tracks observed compression microseconds per tier (EMA, fixed-point). After 8 samples per (bucket, tier), the ROI model substitutes observed cost for the calibrated estimate via `selectProfile(..., observed_costs_us)`.
- **Parallel compressor**: Coordinator thread + worker threads. Chunk bitmap (`live_chunks_[]`) skips EMPTY pages. Sharded `CompressStore` (8 shards) eliminates lock contention. Per-worker compression contexts (LZ4 state, ZSTD CCtx, scratch buffers, SizeClassStats).
- **Adaptive worker count via Little's Law**: each tick the compressor sets active workers to `N = ⌈λ/μ⌉` where `λ` is pages-eligible/tick and `μ` is per-worker pages-compressed/tick (both EMA-smoothed). Workers pre-allocated up to `kMaxCompressorWorkers`; helpers lazily `pthread_create`'d on first scale-up.
- **Per-fault-slot DCtx**: Each of the 128 fault slots has its own `ZSTD_DCtx*`, fixing data race between concurrent decompressions from app threads and prefetch. The workspace is reserved at init and the context built in place (`ZSTD_initStaticDCtx`, no allocation) on the slot's first use (`slotDCtx()`), so unused slots cost no RSS.
- **Per-origin sliding-window stats**: `SizeClassStats` keyed by `(arena, size_class, worker)` — `sc_stats[kNumArenas * kNumClasses]` per worker, indexed via `statsIndex(arena, sc)`. Each bucket holds a 64-entry ratio window (0–255) plus per-tier compression-time EMAs. Aggregating across arenas would wash out the homogeneity arena routing produces. The arrays are demand-zero; only a worker's own compressions write its array. Values the coordinator publishes for every worker (budget efficiency/hint) live in the shared `bucket_pub_` table — writing them into all `kMaxCompressorWorkers` arrays made idle workers' arrays resident.
- **Metadata footprint**: `Span` is 64 bytes (static_assert; spans reach the VmRegion tables via `g_span_vm`). Contiguous-arena spans live only in VmRegion's flat page→Span table, not also in PageMap's radix tree. External pages are indexed by a radix directory (not a hash). Page locks are one 32-bit owner word per page. Build with `-DSMASH_DEBUG_STATS=ON` for a per-item metadata breakdown in the metrics file (`smash_debug_meta_bytes`, with `SMASH_METRICS_RSS_PARTS=1`); every BootstrapAlloc call names its item.
- **Signal handler path**: No malloc allowed. Decompression uses pre-allocated per-slot contexts only.

## Allocation Fast Path

Small `malloc`/`free`/`calloc`/`realloc` are served by lean entry points (`SmashFastRedirect` in `smash_heap.cpp`) that alloc8's `xx*` functions call directly; everything else tail-calls the full `SmashHeap` path, which handles every mode.

- **One gate:** the per-thread `g_fast_tc` is non-null only when the lean path is valid (full mode, no free diagnostics, heap constructed). No per-call heap-state, mode or diagnostics checks.
- **free() without touching the Span:** the VmRegion keeps a 2-byte page tag (small flag, arena, size class) beside the flat page→Span table, so free picks the thread-cache lane with one load.
- **Thread cache:** 16 lanes × depth 16 (`SMASH_CACHE_LANES` to change); counts in a compact array separate from the pointers.
- **Linking:** `LINKER:-Bsymbolic` binds the wrappers' calls to `xxmalloc`/`xxfree` locally (direct jump, no PLT). The old `"-Bsymbolic"` form went to the compiler driver as `-B symbolic` and never reached ld.
- **Large blocks (16 KiB–8 MiB)** are cached on free with their Span descriptors (`LargeAlloc`'s `LargeBlockCache`) instead of being munmap'd or decommitted. Sizes round to 8 steps per power of two; idle buckets are purged after 2 compressor ticks.
- **Empty slab spans** stay resident for 2 compressor ticks before `madvise` (they leave compressor tracking immediately), under a process-wide cap.
- **Background threads** (compressor helpers, VmRegion decommit drainer) block on a `Waker` (condition variable) instead of polling with `usleep(100)`; `Spinlock` yields after a bounded spin.

Measured on x86-64 (Xeon 8175M) and Graviton3, glibc 2.35: faster than glibc on every microbenchmark (e.g. malloc+free pairs 0.78×/0.86×, 16 KiB–1 MiB churn 0.22×/0.09×), g++ -O2 compile at parity, Python churn 0.67×/0.64×; `bench_rss`/`bench_sqlite` RSS reductions unchanged.

## Operability: profile, exit report, metrics, launcher

- `SMASH_PROFILE=latency|balanced|memory` (config.h `kProfileSettings`): readers of a profile-covered variable call `envOrProfile()` instead of `getenv()`; an explicit variable always wins and `balanced` supplies nothing. A profile's cold timeout moves `cold_ticks_floor` without setting `cold_ticks_overridden` (the ROI gate stays on). Values and reasoning: [agents/env-vars.md](agents/env-vars.md), which also classifies every `SMASH_*` variable.
- `src/util/run_stats.h`: always-on relaxed counters, including the decompression-fault latency histogram recorded at the end of `handleFault`'s COMPRESSED case (lock wait + decompress + restore + prefetch; atomics and `clock_gettime` only, so async-signal-safe), compressions/bytes, ratio rejects, per-compressor-thread CPU (each thread publishes its own `CLOCK_THREAD_CPUTIME_ID`) and per-tick RSS samples. Reset in the fork child.
- `SMASH_REPORT=1|path`: `CompressorThread::writeReport()` from an atexit handler registered before the stop() handler (LIFO, so it runs after the threads are joined). `SMASH_METRICS_FILE=path`: `writeMetricsFile()` from the coordinator after each tick once `SMASH_METRICS_INTERVAL_SEC` has passed, and once more in `stop()`; temp file + `rename`, buffer from BootstrapAlloc.
- `bin/smash.in` → `build/bin/smash` (configure_file); `install()` puts it in `${prefix}/bin` and libsmash in `${prefix}/lib` (packaging relies on these paths).

## Estimating savings (`SMASH_MODE=observe`, `smash-estimate`)

See [agents/estimator.md](agents/estimator.md): observe-mode lifecycle, risk model and projection model (refault-backoff hold, referenced-bits read signal), the `smash-estimate <pid>` tool (`tools/smash-estimate/`, Linux, idle / soft-dirty / referenced methods, per-segment idle ages, smash footprint model; use `--window 21 --points 7`), `smash_rss_part_bytes` (`SMASH_METRICS_RSS_PARTS=1`), and `bench/validate_estimator.py` (sqlite / memcached / kvstore, with an RSS-by-component decomposition) for comparing both against a real run.

## Syscall & Buffered I/O Compatibility

See [agents/syscall-compat.md](agents/syscall-compat.md) for details on EFAULT-driven decompress-and-retry, DYLD interposition limitations, buffered-I/O carve-outs, and the full list of interposed functions per platform.

## Containers / cgroup v2 memory limits (`SMASH_CGROUP`)

At start the compressor finds the process's cgroup v2 chain (`/proc/self/cgroup`; container and pod levels) and, if any level has a `memory.high`/`memory.max`, samples it once per tick (`src/util/cgroup_monitor.h`: raw syscalls, stack buffers, no malloc). When headroom drops below 25% of the limit it keeps resident CompressStore pages warm in the kernel LRU and, while there is still spare room, reads swapped-out store pages back with `MADV_WILLNEED` (`CompressStore::keepWarm`: zswap rejects already-compressed pages, so a swapped blob page goes to the disk swap device). Under pressure (headroom < 10%, or PSI memory some avg10 ≥ 10%) it also skips compressing pages `mincore()` says are swapped out. See [agents/containers.md](agents/containers.md) for the measurements, rejected alternatives (mlock, spill, early compression) and `bench/run_cgroup_compare.py`. Kubernetes example: `examples/k8s/smash-preload.yaml`.

## External-Mapping Tracking (`SMASH_TRACK_EXTERNAL`)

Registers private anonymous RW `mmap` / `sbrk` / `mach_vm_allocate` memory so smash compresses memory that never goes through `malloc` — a bundled jemalloc/mimalloc/tcmalloc, CPython obmalloc arenas — with no allocator-specific hooks. Every interposed call that changes tracked memory (`munmap`, `madvise` discard, `mprotect`, `mremap`, `MAP_FIXED`, `mlock`, `sigaltstack`) first runs `CompressorThread::detachExternalRange` (free blob / restore / untrack + recycle slot). Policy and shared helpers: `src/external_track.h`. On Linux 6.8+ (uffd on) each run of tracked pages is registered with smash's userfaultfd for MISSING faults and reclaimed with `UFFDIO_MOVE` like the arena — no VMA splits (Valkey + bundled jemalloc: 57K → ~140 VMAs, 17–24 % → 84–85 % reduction); never-touched pages are zero-page-mapped at registration, discard `madvise` is followed by a refill, pages that leave tracking are unregistered, and an `EBUSY` registration (the app's own uffd) means never compress. Hazard guards: `ioctl(UFFDIO_REGISTER)`, liburing buffer registration, `MADV_WIPEONFORK/DONTFORK/GUARD_INSTALL`, `MADV_POPULATE_*`, macOS `minherit`. Default: unset = auto, on iff uffd reclaim is active (decided in SmashHeap init by `vm::teDecide` from `uffdReclaimPlanned()`, before the VmRegion is published, so nothing is registered ahead of the decision); off on macOS / Linux < 6.8 / uffd unavailable; `=1`/`=0` force. Shown in the stats line, `SMASH_REPORT` and `smash doctor`; `test_te_auto*` guard it. See [agents/external-tracking.md](agents/external-tracking.md) for the filter rules, the lifecycle table, the round-2 uffd design, the hazard table (what is and isn't detectable), the TE-forced CI matrix, dev measurements and what is still not covered.

Not external-specific but found there: `pthread_sigmask` / `sigprocmask` are interposed to keep `SIGSEGV`/`SIGBUS` unblockable (a thread that blocks them — jemalloc's background thread blocks everything — is killed by the kernel on its first decompression fault).

## Deployment Safety (kill switch, watchdog, SLO controller)

See [agents/safety.md](agents/safety.md). Summary: `smash_disable()` / `SMASH_DISABLE_SIGNAL` / `SMASH_CONTROL_FILE` / the watchdog post a request to `safety::g_request` (`src/compress/safety.h`); the coordinator applies it at the top of `tick()` (`killSwitchTick`). Disabled = no phases; `makeInert()` restores every page one at a time under its page lock (the fault handler's pattern — never several page locks across an mprotect), clears uffd-wp, and sweeps the kernel's map of the arena for leftover non-RW ACTIVE pages. `smash_disable()` returns once inert. Watchdog (`SMASH_WATCHDOG_FAULT_RATE` window-averaged, `SMASH_WATCHDOG_P99_US`, `SMASH_WATCHDOG_DECOMP_FAIL`, all opt-in) trips it with one stderr line; `SMASH_MAX_FAULT_RATE` instead scales `effectiveColdFloor()` (×2 per over-budget tick, −1/8 per tick under half budget, ≤255×). Phases poll `tickAbortRequested()` (fork pause or pending disable) every 16 chunks. Never add a code path that protects or compresses a page outside `tick()` without also gating it on `ks_disabled_`.

## Production Configuration

For applications with concurrent threads and significant slab/small-object traffic (e.g., neuron-cc, walrus C++ backend), the production-supported configuration is:

```
LD_PRELOAD=/path/to/libsmash.so PYTHONMALLOC=malloc SMASH_LARGE_ONLY=1
```

Full mode (without `SMASH_LARGE_ONLY=1`) is **experimental**.

```
SMASH_DEFER_MADVISE=1   # default ON; do not disable in production
```

Defers `madvise(MADV_DONTNEED)` to a per-tick sweeper that only runs after a page has been quiescent for `SMASH_DEFER_MADVISE_TICKS=N` ticks (default 50, ≈500 ms). Closes a separate corruption race where in-flight loads/stores from a writer's stale TLB observed a recently-DROPPED page and saw zeros.

See [agents/neuron-cc-investigation.md](agents/neuron-cc-investigation.md) for the full investigation into TOCTOU race fix, async-signal-safety bugs, DEEPBIND/islpy failures, and libwalrus tcmalloc conflicts.

## Large-Only Mode (`SMASH_LARGE_ONLY=1`)

For applications with their own small-object allocator (e.g., Python 3.13+ uses mimalloc), set `SMASH_LARGE_ONLY=1` to only manage large allocations (> `kMaxSmallSize` = 16KB):

- `malloc(size <= 16KB)` → system malloc passthrough
- `malloc(size > 16KB)` → Smash's `LargeAlloc` → VmRegion (compressible)
- `free(ptr)` checks `page_map_`; non-Smash pointers forwarded to system free
- `getSize(ptr)` checks `page_map_` first (returns Smash size class or `span->large_size`); falls back to system `malloc_size`/`malloc_usable_size` only for non-Smash pointers

### Resolving original system malloc on macOS

On macOS, `dlsym(RTLD_NEXT, "malloc")` returns the interposed wrapper — DYLD interposition is truly global and cannot be bypassed via dlsym (even `dlopen("libsystem_malloc.dylib") + dlsym` returns the wrapper). To get the real system malloc, `SystemAllocFns::findOriginal()` scans the `__interpose` Mach-O section at runtime. On ARM64e (Apple Silicon), this section lives in `__AUTH_CONST` (not `__DATA`) due to pointer authentication. Each entry is `{replacement, original}` — match by replacement address, read the original.

## macOS Page Reclamation

`mprotect(PROT_NONE)` does NOT release physical memory on macOS — the RSS drop visible in `task_info` is a reporting artifact. To actually reclaim physical pages, use `MADV_FREE_REUSABLE` (madvise hint 7), which is what jemalloc and WebKit use. `MADV_FREE_REUSABLE` requires pages to be accessible (PROT_READ or PROT_RW); it fails with EPERM on PROT_NONE pages.

The compressor flow calls `decommitPages()` (MADV_FREE_REUSABLE) **before** `mprotect(PROT_NONE)`, after the page data has been copied to the scratch buffer. On Linux, `MADV_DONTNEED` works regardless of protection.

## macOS arm64 / arm64e

libsmash is built **fat** (arm64 + arm64e) so it can interpose into both ordinary and PAC (arm64e) processes; the benchmark binaries are built **arm64-only** because they are the app under test and must load arm64-only preloads. See [agents/macos-arm64e.md](agents/macos-arm64e.md) for the full mechanism, the exec-vs-load trap (macOS ≤ 15 SIGKILLs third-party arm64e; macOS 26 runs it), and the debugging pitfalls.

## macOS Per-Thread State (TSD slot, `SMASH_TSD_SLOT`)

On Mach-O every `thread_local` access from a dylib calls `_tlv_get_addr` — `tls_model("initial-exec")` has no effect (there is no static TLS model) — and each distinct variable a function touches is its own call. Smash's malloc/free fast path touched eight of them plus alloc8's caller-RA hint, which made `_tlv_get_addr` the hottest non-waiting frame in allocation-heavy programs.

On Apple silicon (arm64/arm64e) the hot per-thread fields therefore live in one `ThreadState` (`smash_heap.h`) whose pointer sits in pthread TSD slot `SMASH_TSD_SLOT_INDEX` (default **89**, `__PTK_FRAMEWORK_OLDGC_KEY9`, the slot mimalloc uses: reserved by libpthread for the long-gone Objective-C GC, never handed out by `pthread_key_create`). A read is `mrs tpidrro_el0` + load; see `src/util/tsd_slot.h`. x86-64 macOS keeps the `thread_local`s: the `%gs` equivalent could not be validated (smash is unstable on x86-64 under Rosetta with or without it, and no Intel Mac was available).

- The old names (`g_thread_cache`, `g_free_cache_*`, `g_arena_stack_base`, `g_full_mode_cached`) are macros for `threadState()->field`, so call sites are unchanged. Linux and x86-64 macOS keep the `thread_local`s.
- **Lifecycle:** a null slot means "not set up": `threadStateSlow()` pops a recycled `ThreadState` or carves one from `BootstrapAlloc` (never malloc), installs it, and arms a pthread-key destructor. At thread exit the destructor drains a still-live thread cache (GCD workers never pass through alloc8's `pthread_create` trampoline, so they get no `xxthread_cleanup`), clears the slot, and pushes the state on a free list. A later destructor that allocates simply gets a fresh state (pthread re-runs destructors). The free-list lock is handled in the atfork handlers.
- **Caller hint:** `tsd_slot.h` is force-included into every libsmash TU, including alloc8's wrappers, and defines `ALLOC8_CALLER_RA_HOOK`, so the wrappers store the return address in `ThreadState::caller_ra` (first field) instead of alloc8's `thread_local`. Requires an alloc8 with `ALLOC8_HAS_CALLER_RA_HOOK` — the build `#error`s otherwise, because the hint would silently never be written and call-site arenas would collapse.
- **Conflicts:** the slot is unofficial. If the main thread's slot already holds something that is not a `ThreadState` (magic check) when smash's constructor runs — e.g. a second malloc replacement using the same slot — smash aborts with a message rather than corrupt both. There is deliberately no runtime fallback switch: the fast path reads the slot unconditionally. Pick another slot with `-DSMASH_TSD_SLOT_INDEX=N` or disable with `-DSMASH_TSD_SLOT=OFF`. A `thread_local` fallback state exists only for `BootstrapAlloc` exhaustion.
- **Test:** `test_tsd_thread` (1024 short-lived pthreads, GCD workers, an app destructor that allocates during exit, fork with live threads) checks reuse via the exported `smash_tsd_stats()`.
- Measured (M1 Max): malloc+free microbench 41.4 → 24.7 ns/op; jaq 24.3 → 18.0 s; minijinja, stylua, rhai 10–13% faster.

## Key Conventions

- Never allocate from the managed heap inside smash internals — use BootstrapAlloc
- Data pages never contain metadata (bitmap-based free tracking, pointer arrays in thread cache)
- Fine-grained locking: per-slab spinlocks, per-page spinlocks. No global heap lock. 4 arenas reduce slab lock contention.
- `PageLockTable::tryLock()` used for prefetch to avoid deadlock
- Fork gate (`src/util/fork_gate.h`): any page transition an application thread runs (restore, pin settle, detach, drain) must be inside a `ForkGateScope`, entered BEFORE the page lock. `SmashHeap::lock()` closes it and waits for in-flight sections, so `fork()` never lands between "page accessible" and "ACTIVE published" (child would inherit an accessible page marked COMPRESSED → lost writes / zero page; `tests/fork_restore_race_test.cpp`). Compressor threads never wait at the gate (exempt, or `tryEnter` + retry next tick in `makeInert` / the waiter-scan pin); `pauseForFork` instead waits for their tick to finish, uncapped
- Compressor startup: constructor at priority 201 (after alloc8 pthread hooks at 200) calls `xxthread_init()` twice on macOS, once on Linux, ensuring the compressor starts even for non-ObjC programs (e.g., Python) and single-threaded programs
- Fork child compressor: `resetForFork()` (atfork child) only marks it not-started; it restarts on the child's first thread creation (`threadInit`) or on an allocation once the child is 100 ms old (`respawnAfterFork`, checked in `malloc()`/`mallocSlow()`; `resetForFork()` clears the forking thread's `g_fast_tc` so thread-cache hits reach that check). On Linux the thread route needs `pthread_create@GLIBC_2.34` exported (alloc8's `linux_threads_glibc234.cpp`, enabled via `ALLOC8_GLIBC_SYMVER_DEFINITIONS` in CMakeLists.txt): glibc >= 2.34 binaries reference that version, and without it application threads bypass alloc8's interposer (no `xxthread_init`/`xxthread_cleanup`). `tests/fork_child_compressor_test.cpp`
- Fault handler handles ACTIVE state (not just ACTIVE_MONITORING) to cover the race where Phase 3's batched mprotect overwrites a per-page PROT_RW restoration
- ThreadCache `drain()`/`drainAll()` bucket pointers by `span->arena_id` before returning to correct arena's slab

## Dependencies

- **alloc8**: Interposition framework (cloned via FetchContent; override with `-DALLOC8_DIR=`)
- **LZ4 v1.9.4**: Fast compression (fetched via CMake FetchContent)
- **Zstandard v1.5.6**: Dictionary compression (fetched via CMake FetchContent)

Benchmark-only deps (built by `-DSMASH_BUILD_BENCH_DEPS=ON`, all vendored via
ExternalProject into `build/bench/deps/`): Redis 8.0.2, Valkey 9.1.0,
memcached 1.6.34, RocksDB v9.8.4, LevelDB 1.23, and **Snappy 1.2.1** — vendored
so LevelDB builds with SST compression enabled and `bench_leveldb` links a
static libsnappy.a (no reliance on a system libsnappy).

## Benchmarks

See [agents/benchmarks.md](agents/benchmarks.md) for the full benchmark procedure, paper experiments, application-specific configuration, and result provenance.

Most common commands:

```bash
cd build
ctest --output-on-failure                                   # unit + integration tests
python3 ../bench/run_quick_ci.py                            # CI regression (bench_rss + bench_sqlite)
python3 bench/verify_paper_claims.py                        # verify paper figures
python3 bench/run_peak_compare.py --bench sqlite            # peak/avgRSS: glibc vs smash vs eager/guard (docs/PEAK.md)
python3 ../bench/run_paper_experiments.py --runs 3          # full paper experiments
```

## Releases

Drop-in `libsmash` binaries are published to GitHub Releases by `.github/workflows/release.yml`. Publishing a Release (not a bare tag, not `workflow_dispatch`) is what triggers the build and attaches the assets (Linux x86-64/aarch64 `.so` plus `.deb`/`.rpm`/`.tar.gz` packages, macOS arm64 `.dylib`, macOS fat `.zip`, `SHA256SUMS.txt`) and pushes the `FROM scratch` image `ghcr.io/<owner>/smash:<tag>`. The CMake `install()` rules define the layout every channel shares (`lib/libsmash.{so,dylib}`, `bin/smash`, `include/smash/`); CPack config is `cmake/SmashCPack.cmake`, the Homebrew formula `packaging/homebrew/smash.rb`, the image `packaging/docker/Dockerfile`. See [agents/releases.md](agents/releases.md) for the full procedure, the glibc-floor rationale, the macOS arm64/arm64e split, and the packaging details.

```bash
gh release create vX.Y.Z-alpha --target master --prerelease \
  --title "libsmash vX.Y.Z-alpha" --notes "…"     # publishing triggers the build
```

## Config Tuning

Key constants in `include/smash/config.h`:
- `kColdTicks = 2`: Ticks without access before fast-tier compression considered
- `kVeryColdTicks = 60`: Cold-tick threshold for the deep-tier (zstd-9) profile in the ROI model
- `kMinCompressRatio = 0.75`: Only store if compressed < 75% of original
- `kPrefetchWindow = 2`: Pages prefetched in each direction on fault under `SMASH_PREFETCH=fixed` (the default policy is adaptive; see below)
- `kPrefetchMaxWindowDefault = 8`: Largest adaptive prefetch window (`SMASH_PREFETCH_MAX`)
- `kDictTrainSamples = 0`: Pages before dictionary training (disabled by default; dicts net-negative)
- `kNumArenas = 4`: Call-site arena count (must be power of 2)
- `kCompressorWorkers = 2`: Initial compression worker count
- `kMaxCompressorWorkers = 8`: Cap for adaptive worker scaling (Little's Law)
- `kCompressStoreShards = 8`: CompressStore lock shards
- `kChunkSize = 64`: Pages per chunk for scan bitmap
- `kLargeAllocVmThreshold = 64KB`: Only large allocs of at least this size go in VmRegion (`SMASH_LARGE_VM_KB=N` overrides it)

Runtime environment variables (full classified list: [agents/env-vars.md](agents/env-vars.md)):
- `SMASH_PROFILE=latency|balanced|memory`: Defaults for the expert knobs; explicit variables win
- `SMASH_REPORT=1|path`, `SMASH_METRICS_FILE=path`, `SMASH_METRICS_INTERVAL_SEC=N`: Exit report and Prometheus metrics file (`%p` = pid)
- `SMASH_DISABLE_SIGNAL=SIG` / `SMASH_ENABLE_SIGNAL=SIG`: opt-in kill-switch signals (no signal is taken by default)
- `SMASH_CONTROL_FILE=path`: polled each tick; first word `disable`/`enable` (edge-triggered)
- `SMASH_START_DISABLED=1`: start inert
- `SMASH_WATCHDOG_FAULT_RATE=N`, `SMASH_WATCHDOG_P99_US=N`, `SMASH_WATCHDOG_DECOMP_FAIL=N` (default off), `SMASH_WATCHDOG_WINDOW=N` (default 5), `SMASH_WATCHDOG_MIN_SAMPLES=N` (default 20): fail-open watchdog
- `SMASH_MAX_FAULT_RATE=N`: refault budget for the SLO controller (cold-threshold multiplier shown as `cold_floor=`/`slo_x256=` in the stats line)
- `SMASH_LARGE_ONLY=1`: Large-only mode — small allocations (≤16KB) pass through to system malloc. Production-supported config for concurrent workloads
- `SMASH_DEFER_MADVISE=1`: Default ON. Defers `madvise(MADV_DONTNEED)` to a per-tick sweeper after `SMASH_DEFER_MADVISE_TICKS` quiescent ticks (default 50). Load-bearing for correctness; do not disable in production
- `SMASH_DEFER_MADVISE_TICKS=N`: Number of ticks (default 50, ≈500 ms) a page must be quiescent before sweeper madvises it
- `SMASH_MODE=observe`: Dry-run mode — normal allocator + cold detection, pages compressed into scratch and discarded (never PROT_NONE / madvised / modified); reports projected savings, ratio histogram, refault estimate. `SMASH_OBSERVE_REPORT=path` (JSON), `SMASH_OBSERVE_INTERVAL=N` (seconds, default 10, 0 = exit only). Disables uffd and every PROT_NONE arm; uses soft-dirty when the kernel really sets it (probed — arm64 doesn't), else Phase 3 PROT_READ. See agents/estimator.md
- `SMASH_MODE=compress_only`: Compress-only mode — track pages without replacing malloc
- `SMASH_TRACK_EXTERNAL=0|1`: Register application-direct `mmap` / `sbrk` / `mach_vm_allocate` memory (private anon RW) so the compressor sees it — the way to reach bundled allocators. Unset = auto: on iff uffd reclaim is active (Linux 6.8+), off otherwise (see "External-Mapping Tracking" above)
- `SMASH_EXT_UFFD=0`: keep external pages on the classic `PROT_NONE` reclaim even when uffd is on (default 1: uffd MOVE reclaim, no VMA splits)
- `SMASH_ALTSTACK=0|1`: Per-thread 64 KiB alternate signal stack + `SA_ONSTACK` for the fault handler (required when coroutine stacks can be compressed). Default: on iff `SMASH_TRACK_EXTERNAL=1`, or unset on Linux
- `SMASH_DEFER_PHASES_MS=N`: Skip Phase 2 (compress) + Phase 3 (monitor) for the first N ms after start. Useful for workloads that establish IPC channels at startup with buffers in smash-managed pages (Firefox sweet spot is 30000)
- `SMASH_MOZ_REPLACE=0`: Decline Firefox's replace-malloc hook. libsmash exports `replace_init` (`src/integrations/moz_replace_malloc.inc`); a Firefox built with `--enable-replace-malloc` (Nightly; NOT release) calls it at mozjemalloc init, and smash then serves mozjemalloc's malloc/calloc/realloc/free/memalign family while mozjemalloc becomes smash's "system allocator" (pinned `g_system_alloc`) for foreign pointers and large-only small blocks. Without it, preloading smash into Firefox mixes allocators: on macOS XUL frees system-framework blocks (smash's) with mozjemalloc and the parent crashes; on Linux the executable's mozjemalloc wins symbol lookup so Firefox's own code never reaches smash. Test: `test_moz_replace_{full,large_only,declined}` (Linux, `tests/moz_replace_host.cpp`)
- `SMASH_WAIT_PIN=0`: Disable futex-wait pinning (Linux). By default the pthread / semaphore wait interposers keep the pages under a waited-on sync object resident, because a kernel-restarted futex wait (signal, SIGSTOP/SIGCONT, ptrace attach) would read a reclaimed page with EFAULT and glibc aborts. See [agents/syscall-compat.md](agents/syscall-compat.md)
- `SMASH_WAIT_SCAN=0`: Disable the per-tick futex-waiter scan (Linux): it pins the pages under futex words that threads are blocked on outside any interposed call (glibc-internal locks, inline syscalls) and under held robust mutexes. See [agents/syscall-compat.md](agents/syscall-compat.md)
- `SMASH_NO_MONITOR=1`: Disable Phase 3 (PROT_READ access tracking) entirely. Trades cold-detection accuracy for compatibility with code paths that synchronously check page protection
- `SMASH_EMPTY_RESIDENT_MB=N`: Cap on empty slab spans kept resident (decommit deferred up to 2 compressor ticks). Default 1/32 of physical memory, clamped to [64 MiB, 1 GiB]; `0` decommits at once
- `SMASH_LARGE_CACHE_MB=N`: Byte cap of the freed large-block cache (16 KiB–8 MiB blocks). Default 32; `0` disables it
- `SMASH_PRESSURE_LOG=<path>|stderr`: Measurement only. Appends one `tick` line per compressor tick (compressed population L, entries λ, exits by kind, compressor CPU, fault/decompress time on app threads, phase wall-vs-CPU stretch, Linux PSI cpu, loadavg, RSS) and, at exit, `hist` lines of how long each compression lasted (log2 ms buckets) by exit kind: refault_read / refault_write / shadow_discard / freed / censored (still compressed). Summarize with `scripts/pressure_report.py LOG [--ticks]` (Little's Law L/λ vs measured residence, GB·s saved per CPU·s, scarcity). Workload: `bench/bench_pressure.c` (cold vs churn × idle vs saturated cores). Costs a 4-byte stamp per reserved page (MAP_NORESERVE) and an O(committed) scan per tick, so leave it off in production
- `SMASH_COLD_TIMEOUT_SEC=N`: Override cold timeout at runtime
- `SMASH_CGROUP=0|1`: cgroup v2 memory-limit policy. Unset = on when a limit is found; `0` = off; `1` = on and log the detection result to stderr
- `SMASH_CGROUP_ROOT=dir`: Treat `dir` as the process's own cgroup directory (tests use a fake tree)
- `SMASH_CGROUP_HEADROOM_PCT=N`: Headroom (% of the limit) below which the policy engages (default 10; critical at 3/10 of it)
- `SMASH_CGROUP_PSI_PCT=N`: PSI memory `some` avg10 percentage that counts as critical regardless of headroom (default 10)
- `SMASH_CGROUP_WARM=0`, `SMASH_CGROUP_SWAPIN=0`, `SMASH_CGROUP_SKIP_SWAPPED=0`: Ablate the store keep-warm / store read-back / swapped-page skip
- `SMASH_CGROUP_EARLY=1`: Opt in to compressing sooner under pressure (lowered cold floor). Off by default: cost Redis GET throughput under a cap
- `SMASH_CGROUP_SPILL=1`: Opt in to routing new blobs to the file-backed spill store at critical pressure. Off by default: measured worse
- `SMASH_CGROUP_SKIP_SWAPPED=0|1|2`: When a cgroup memory limit is detected, skip compressing swapped-out pages: `2` (default) whenever capped, `1` only at a pressure level, `0` never. Measured: agents/containers.md "Round 2".
- `SMASH_CGROUP_WARM_MS=N`: Under cgroup pressure, repeat the store keep-warm every N ms between ticks (default 20; `0` = once per tick). With the defaults, capped SQLite cold p99 ~1800 µs vs ~2660 with both off and ~2285 for glibc+zswap at the same memory (x86-64 test host, agents/containers.md "Round 2").
- Build option `-DSMASH_FINE_1K_CLASSES=ON`: 16 size classes per doubling in 1–2 KiB (60 classes). Redis 1 KiB values take 1088 B instead of 1152; capped Redis GET +5.9–8.4%; uncapped paper workloads unchanged (check_paper_regression passes, reductions within 0.1 pt). Off by default pending a defaults decision
- `SMASH_COOLING_CLOSE_TICKS=N`: Cooling-page closing threshold (default `getColdTicks()/2`; `0` disables). Slab allocation prefers warm/EMPTY pages over pages whose cold streak ≥ N, and redirects to a decommitted empty span (never a new one) when the front span has only cooling/compressed free slots. Allocator-induced re-heats are counted in the `reheat=` field of the SIGUSR2 stats line (`SMASH_STATS_SIGNAL=1`); the telemetry threshold stays at the default even when closing is disabled, so A/B runs can measure prevented re-heats. Note: objects recycled through the thread cache bypass slab placement entirely — the app's writes into recycled objects re-heat their pages regardless of this policy
- `SMASH_EAGER_FILL=1`: Eager fill compression (opt-in). While the heap grows by ≥ max(4 MiB, 1/64 of committed) per tick, pages first committed during the growth are fill pages; one that then stays unwritten for a whole tick is compressed at floor 1 instead of the cold floor. Once per page (a refault or shadow discard returns it to the normal policy); eager refaults do not feed the per-bucket backoff; if > 1/4 of eager compressions come back (after 256) it switches itself off. `SMASH_EAGER_FILL_TAIL=N` (default 1) keeps it on N ticks after growth stops. Measured (x86-64 test host, docs/PEAK.md): alone it wins on write-once fills (paced fill peak −57%) and is neutral on 1M-row SQLite, whose fill rewrites ~1/4 of eager-compressed pages; with `SMASH_PEAK_GUARD=1` it lowers peak and avgRSS on every SQLite size measured, but costs 8% serve throughput at 3M rows in one transaction. `tick` lines of `SMASH_PRESSURE_LOG` carry `eager=` / `eager_back=`
- `SMASH_PEAK_GUARD=1`: Peak guard (opt-in). Every compression into shadow also draws on a per-tick budget of (VmHWM − RSS) blob bytes (min 4 MiB, eager pages included), so a cold wave cannot lift RSS above the process's own high-water mark
- `SMASH_PREFETCH=adaptive|fixed|off`: Fault prefetch policy (default adaptive). Adaptive prefetches only along a detected sequential fault stream (`prefetchWindow()` in compressor_thread.h: 16-entry stream table, tryLock'd, async-signal-safe), forward, window 2→4→…→`SMASH_PREFETCH_MAX` (default 8), across span boundaries (`SMASH_PREFETCH_SPAN_ONLY=1` restricts to the span). Random faults prefetch nothing, except in buckets whose probe faults are usually followed by an adjacent fault (≥40%, e.g. SQLite leaf+neighbour lookups), which get the fixed ±2 window (`SMASH_PREFETCH_SPECULATE=0` disables). Streams also prefetch inside large allocations (whose interior pages have no page-map Span, so the fixed policy never did). Prefetched pages with no access seen recompress at the base cold floor, skipping the recompression/bucket back-off (`SMASH_PREFETCH_FAST_RECOMPRESS=0` reverts). Counters: `prefetch` line in `SMASH_REPORT`, `smash_prefetch_*` in `SMASH_METRICS_FILE`
- `SMASH_VERY_COLD_TICKS=N`: Override deep-tier cold-tick threshold (ROI model). `9999` disables the deep tier entirely (fast tier only; no effect in the default build, which has no deep tier). `test_very_cold_off_*` guard it: it used to drop the zstd-1 fast tier as well, which turned all compression off.
- `SMASH_ROI_THRESHOLD=N`: Override ROI cutoff (default 1024)
- `SMASH_FAST_COMP_MBS_HI/LO`, `SMASH_FAST_DECOMP_MBS_HI/LO`: Override fast-tier calibration
- `SMASH_DEEP_COMP_MBS_HI/LO`, `SMASH_DEEP_DECOMP_MBS_HI/LO`: Override deep-tier calibration
- `SMASH_CALIBRATE=always|never`: Force/skip startup calibration
- `SMASH_CALIBRATION_FILE=path`: Cache and reload calibration
