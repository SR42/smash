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

### Sanitizers

`-DSMASH_SANITIZE=undefined` builds smash and its tests with UBSan. Always use a
separate build directory — the sanitized library is neither what you benchmark
nor what you ship.

```bash
cmake -S . -B build-ubsan -DSMASH_SANITIZE=undefined \
      -DALLOC8_DIR=$PWD/build/_deps/alloc8-src
cmake --build build-ubsan -j$(nproc)
cd build-ubsan && UBSAN_OPTIONS=print_stacktrace=1:log_path=/tmp/ubsan ctest
```

The suite, the benches and a stress round are clean (0 findings). Before
believing a clean run, confirm reporting works (a deliberate-UB program must
produce a `log_path` file), and run it as root somewhere, or the idle-bitmap
path is never instrumented. `address` is accepted but useless for the preloaded
library (ASan replaces malloc). Full history, including the GCC `constinit`
codegen bug: [agents/sanitizers.md](agents/sanitizers.md).

## Test

```bash
cd build && ctest --output-on-failure
```

All 679 tests must pass or skip (677 where no `rustc` is installed: `test_futex_rust*`); none are registered `DISABLED`. A skip exits 77 and ctest lists it as skipped: unprivileged on x86-64, 46 skip, 51 with a single NUMA node (idle tracker, THP unit, youngtrace, the ten of upstream #133 that need root or `sudo -n` for the idle bitmap, and `test_tagged_fault*`, which need arm64). `test_libsmash_loads` is the fixture every test requires: when libsmash is missing or not this build's, nothing else runs. Run the suite **as root** too when touching the compressor: idle-page read tracking only exists with root (and `SMASH_WRITE_TRACK=yt` only with the youngtrace module loaded), and CI (`.github/workflows/ci.yml`, `ubuntu-latest` + `macos-latest`, every push and PR; `ubuntu-24.04-arm` too, report-only until it has been seen green; a `stress` job runs the long soak and fork-under-threads forms on both Linux ISAs, and the direct-linked unit tests under ThreadSanitizer, report-only until seen green; a `te-forced` job runs the whole suite with `SMASH_TRACK_EXTERNAL=1` in every test's environment, `-DSMASH_TEST_FORCE_TRACK_EXTERNAL=ON`, report-only too) runs unprivileged. The Linux test jobs end with a gate (`tests/ci/check_regression_coverage.py`, from upstream #168, the table this branch's): each regression test it names must have been registered, run and passed, not skipped. **A fix whose regression test runs unprivileged adds a row there.** After ctest, CI runs `bench/run_quick_ci.py` (`bench_rss` ≥30 %, `bench_sqlite --quick` ≥5 % RSS reduction).

**Before changing a test or its threshold, read its entry in [agents/tests.md](agents/tests.md).** Thresholds encode measurements, several tests are probabilistic (one run is not a verdict), and some harness shapes (sharing a process between phases, `fork()` with smash threads running) reproduce the very symptom under test.

Rules that the investigations behind this suite keep relearning:

- **A new test must be verified as a real discriminator**: break the code it guards (source mutation, or the pre-fix library built with identical flags) and watch it fail, then restore and watch it pass. An env-var toggle is not a valid control when the test overrides that variable itself.
- **Byte-identical results across supposedly different configs mean the flag is inert**, not that the suspect is innocent. `SMASH_DEFERRED_RECLAIM` (default ON) makes many compressor knobs inert.
- **On the free path, `perf` attribution and interleaved A/B timing disagree, and only the timing counts.**
- **`bench_sqlite` tells you whether a compressor change did anything; `bench_rss` saturates at ~72 %.**
- **A churn-only stress proves nothing about the compressor** (blocks are freed before they go cold); hold a live set idle.
- **Exit 77 only when the host cannot run the test or its scenario did not arise; never skip on the symptom the test guards.** A preloaded test that finds no libsmash fails, and so does a wait for compression that times out: a note and a pass on an uncompressed page is a skip too. Until 2026-11-09 skips returned 0 and passed: a block outside the arena, a dead double-free child and an inert test all read as green ([agents/tests.md](agents/tests.md), "Skips and the preload fixture").

## Further documentation

Read the relevant file before working in that area; none of it is loaded automatically.

| File | Contents |
|---|---|
| [agents/tests.md](agents/tests.md) | What every test guards, how it was verified, harness traps; coverage gaps |
| [agents/defect-history.md](agents/defect-history.md) | Fixed defects: bootstrap deadlock, thread-cache leak, shutdown race, `pthread_exit` hang, post-shutdown faults, idle-page tracking, arena exhaustion, metadata arena, write tracking (soft-dirty/uffd) |
| [agents/architecture.md](agents/architecture.md) | How the compressor, arenas, gates, prefetch, hints, placement and NUMA groups work, and why |
| [agents/fast-path.md](agents/fast-path.md) | The lean entries, thread cache, `Span`, size classes, `LargeBlockCache`, code placement |
| [agents/allocation-paths.md](agents/allocation-paths.md) | Which sizes are compressed, `SMASH_LARGE_ALLOC_VM_THRESHOLD`, THP/hugetlb, aligned allocations from the slab, mid-size bins |
| [agents/performance.md](agents/performance.md) | Thread-cache depth, drain path, metadata cost, codec ratio vs data, compression unit size, syscall batching, throughput limits, the `PageRunMap` lock, the ~10 µs >16 KiB churn defect |
| [agents/conventions.md](agents/conventions.md) | Long form of every Key Convention below, with the incident behind it |
| [agents/config.md](agents/config.md) | All `config.h` constants and `SMASH_*` environment variables |
| [agents/sanitizers.md](agents/sanitizers.md) | UBSan rounds, the `__*_chk` gap, the GCC `constinit` bug |
| [agents/syscall-compat.md](agents/syscall-compat.md) | EFAULT retry, interposed functions, `_FORTIFY_SOURCE` aliases |
| [agents/simulator.md](agents/simulator.md) | `smash_sim`: drive the large-block allocator (arenas, free map, decommit queue, run cache) at full rate with stubbed OS calls, per-site lock contention, invariant checks |
| [agents/benchmarks.md](agents/benchmarks.md) | Benchmark procedures, paper experiments, `verify_paper_claims.py`; OpenFOAM against glibc and upstream master |
| [agents/estimator.md](agents/estimator.md) | `SMASH_MODE=observe` (the dry run: stages, trackers, what is not modelled) and `smash-estimate`; both against real runs |
| [agents/safety.md](agents/safety.md) | Kill switch, watchdog, refault budget: what off-and-inert means, how the drain works, differences from upstream, what is not covered |
| [agents/containers.md](agents/containers.md) | `SMASH_CGROUP`: what goes wrong under a cgroup v2 memory limit, what the policy does, upstream's measurements, what is not verified here |
| [agents/external-tracking.md](agents/external-tracking.md), [agents/macos-arm64e.md](agents/macos-arm64e.md), [agents/releases.md](agents/releases.md), [agents/neuron-cc-investigation.md](agents/neuron-cc-investigation.md) | As named |

## Keeping this file short

This file loads in every session. **New detail goes in the `agents/` file for its area; here goes at most a one- or two-line rule**, with the test that guards it. Incidents, measurements and upstream numbers never go here.

## Architecture

Full text, with the measurements: [agents/architecture.md](agents/architecture.md). **Read it before changing the compressor, the gates, prefetch, hints, placement or the NUMA groups.**

- **Header-only internals**: most code lives in headers under `src/`. All internal metadata comes from **BootstrapAlloc** (a bump allocator that never calls malloc).
- **Arenas**: `callsiteArena()` hashes the application's call site, stack depth, size class and thread id, so similar data shares pages. Debug routing with `SMASH_ARENA_TRACE=1`.
  - Never use `__builtin_return_address(N)` inside smash for routing: the frame count depends on inlining. Use `appCallerRA()`.
  - **Every allocating entry smash defines itself must call `ALLOC8_SET_CALLER_RA()`** before `xxmalloc`/`xxmemalign`.
- **PageState machine**: EMPTY → ACTIVE → ACTIVE_MONITORING → COMPRESSING → COMPRESSED → ACTIVE, by CAS.
- **Zeroing is deferred** to the compressor thread (`zeroFreeSlots()`), never done in `free()`.
- **Codec**: chosen once, at compression time (zstd-1 or zstd-9 by ROI; LZ4 with `SMASH_CODEC=lz4`). There is no later upgrade.
- **Signal handler path**: no malloc. Decompression uses the per-fault-slot contexts only (128 slots, built at first use).
- **ROI gate**: every 64th declined page goes to the codec anyway (`kRoiProbeEvery`); all-zero pages are stored as a mark and are never in the ratio window. `SMASH_ROI_THRESHOLD=0` switches the gate off.
- **Read check** (`SMASH_READ_CHECK`, on): soft-dirty and uffd-wp see only writes, so a page at its floor is watched for reads before it is compressed.
- **Coming back** counts against a page and its bucket only within 8 ticks of compression (`SMASH_THRASH_WINDOW_TICKS`).
- **Fault prefetch** is adaptive by default. The storm tests run `SMASH_PREFETCH=fixed`: a read in order takes a ninth of the faults under the default. Prefetch never touches a tracked external page or a page of a THP unit.
- **Hints and migration** cost nothing until the first call. Phase 1 keeps the migration bits page by page, never by clearing a range (another node group may have walked those pages). A hot hint restores quietly, as the kill switch's drain does, never through the fault handler. A claim reads the hot mark after its CAS, with a full barrier on both sides.
- **Placement policies** (`SMASH_AGE_ORDER=1..4`) are off here; upstream defaults to 3.
- **Workers**: the count follows load (`worker_scaling.h`); each phase hands out dynamic slices, never a static partition per worker.
- **NUMA groups** (Linux, ≥2 nodes): each page is compressed by its own node's group, into that node's store.
  - Groups are created once in `start()` and never freed. Never create them mid-tick: `pthread_create` is unsafe once pages may be compressed.
  - The routing batch must be rolling (flush when full, keep deferring), never a fixed cap per range.
  - A wrong node hint costs locality, never correctness. Keep it so, and fill a hint only from agreeing samples, never by guessing.

## Allocation Fast Path

Full text: [agents/fast-path.md](agents/fast-path.md). **Read it before touching `malloc`/`free`, the thread cache, `Span`, `Slab`, size classes or `LargeBlockCache`.**

- The lean entries (`SmashFastRedirect`) are valid only while `g_fast_tc` is published (`leanEntriesAllowed()`). The lean free scans nothing and tests no switch: whatever must see every small free switches the lean entries off there instead.
- Large and mid-size spans are tagged 0 in the page tag; a mid-size block must go back to `MidAlloc`, never to a thread cache.
- An arena page's Span is recorded only in the VmRegion's flat table. A region must be attached to its `PageMap` before the first span of its arena is set.
- Thread cache: one lane per arena, 16 pointers per stack (`kLaneDepth`), geometry fixed at compile time. **Never let two arenas share a lane**, and go no deeper than 16.
- `Span` is pinned at 80 bytes.
- **Before believing a fast-path difference between two builds, compare the entries' instructions and addresses**, and every function's instruction count: placement alone moves results by up to 30 %. `xxmalloc`, `xxfree`, `mallocFull`, `freeFull` and `LargeAlloc::allocate`/`deallocate` are `aligned(64)` for this reason.
- **A new member of `CompressorThread` goes at the end of the class**, and `PageLockTable::lock` stays out of line.
- A large block's pointer is not always its span's `base` (`SMASH_LARGE_STAGGER=1`, `test_large_stagger*`): anything that computes from the pointer takes the offset into account.
- `LargeBlockCache` never holds a `malloc_numa` block or a direct mapping of a compressible size.
- A benchmark shorter than the cold floor never runs the hand-out look: measure with `SMASH_ALLOC_SETTLE=2`.

## Features: the rule to keep, and where the rest is

- **Profile, report, metrics, launcher** ([agents/config.md](agents/config.md), "Operability"). A reader of a variable a profile covers calls `envOrProfile()`, not `getenv()`. Reports and metrics read the counters the stats line keeps; never count an event a second time. Resident pages are counted from `/proc/self/pagemap` (`vm::ResidentScan`), never `mincore`. A new output file goes through `logsink`. A dependency with install rules is added `EXCLUDE_FROM_ALL` (`test_install_layout`).
- **`SMASH_MODE=observe`, `smash-estimate`** ([agents/estimator.md](agents/estimator.md)). In observe mode nothing is ever made PROT_NONE, dropped or written: a new path that would must return first.
- **Kill switch, watchdog, refault budget** ([agents/safety.md](agents/safety.md)). Only the coordinator acts on a request, at the top of `tick()`. A new path that protects, drops or compresses a page must not run while `ks_disabled_` is set. The drain never waits for a page lock, and its restores are not accesses. A new restore path must go through `noteDecompressed`.
- **Eager fill, peak guard** ([docs/PEAK.md](docs/PEAK.md)). Both opt-in. A raised page still passes the read check, the back-offs and both gates.
- **cgroup v2 limits, `SMASH_CGROUP`** ([agents/containers.md](agents/containers.md)). With no limit the policy is off. `keepWarm` never reads a page that is not resident and takes no lock. Verified here only against a fake cgroup directory.
- **External mappings, `SMASH_TRACK_EXTERNAL=1`** ([agents/external-tracking.md](agents/external-tracking.md)). Opt-in.
  - A new wrapper for a call that unmaps, moves, discards or re-protects memory must run `CompressorThread::detachExternalRange` before the system call; one that pins pages or puts them under a kernel rule goes through `guardRange`.
  - smash's own `mmap`/`munmap`/`madvise`/`mprotect`/`mremap` are raw system calls (`src/util/raw_syscall.h`), **never `syscall()`**, which is libsmash's own function.
  - External indices are not in address order: code that walks a page's neighbours by index is the arena's.

## Syscall & Buffered I/O Compatibility

Full text, the audit and what is not covered: [agents/syscall-compat.md](agents/syscall-compat.md). **Read it before adding or changing a wrapper.** The kernel returns `EFAULT` for a buffer on a compressed page; the wrappers restore it and retry.

- **Export a new wrapper under every name and version glibc has at its function's address** (`nm -D`, by address): the `*64` large-file names, the fortified `__*_chk` names, the versioned symbols (`test_symbol_versions`, `test_lfs_names*`).
- The retry is only safe when the kernel did nothing. An out-parameter written **after** the kernel acted goes to it as a stack copy (`withOut`, `withAddrOut`, `recvmsgOut`), never retried (`test_syscall_side_effect`).
- Short counts are continued for regular files and block devices only, never sockets or pipes. Receives on message sockets peek first (`peekedRecv`).
- A path is a buffer too (`vm::retryPath`). `open` is libsmash's own function, so code that can run in the fault handler makes its system calls raw.
- Memory the kernel may touch while a thread is blocked is held, not only warmed: `waitpin::Guard` for pthread, semaphore and futex waits, `StreamHolds`/`CallPins` for stdio, `SpawnPins` for `posix_spawn`. **An exec wrapper never holds**: a successful exec does not return.
- A wrapper that allocates for its caller to free uses `smash_malloc_for_caller()`: the process's malloc may not be smash's (`test_foreign_malloc_*`).
- A guessed `ioctl` range stops at the first page it cannot hold.
- **Every path that protects an ACTIVE or watched page looks at the hold after its claim, with a full barrier between.**
- **A new path that hands out a small block goes through `noteBlockOnHeldPages`**: a block from `malloc` must be memory the kernel can write (`test_malloc_kernel_write*`). A freed run is reused as it is only when every page is writable (`RunAccess`, `test_large_free_*`).
- **SIGSEGV and SIGBUS are never blocked**: every wrapper that takes a signal mask passes a copy without the two (`FaultSignalsKept`).
- Stdio stream buffers come from the system allocator, not smash (`StdioBufferCaller`).
- A fork child must not free a `MADV_DONTFORK` block.
- `test_syscall_efault` phase 19: prepare every buffer and descriptor before the compression wait. Filling one is a write, and a write keeps the page out of reach.

## Production Configuration

For applications with concurrent threads and significant slab/small-object traffic (e.g., neuron-cc, walrus C++ backend), the production-supported configuration is:

```
LD_PRELOAD=/path/to/libsmash.so PYTHONMALLOC=malloc SMASH_LARGE_ONLY=1
```

Full mode (without `SMASH_LARGE_ONLY=1`) is **experimental**. `SMASH_DEFER_MADVISE=1` is the default and load-bearing for correctness: do not disable it in production ([agents/neuron-cc-investigation.md](agents/neuron-cc-investigation.md)).

**Large-only mode** manages only blocks at or above `SMASH_LARGE_ALLOC_VM_THRESHOLD` (default 1 MiB); everything smaller is the system malloc's, and `free`/`getSize` check `page_map_` first. `SMASH_LARGE_ONLY_DIRECT=1` (opt-in) shortens the way there; what every small `malloc` or `free` must do in this mode has to close it (`publishLargeOnlyDirect()`). Details, and how smash finds the real system allocator on both systems: [agents/allocation-paths.md](agents/allocation-paths.md). On Linux, never take glibc's `__libc_*` names first in `SystemAllocFns::resolve()`; on macOS, `dlsym` returns the interposed wrapper.

## macOS

Details: [agents/macos-arm64e.md](agents/macos-arm64e.md).

- `mprotect(PROT_NONE)` does not release memory. `decommitPages()` (`MADV_FREE_REUSABLE`) must run **before** `mprotect(PROT_NONE)`; it fails with EPERM on PROT_NONE pages.
- libsmash is built fat (arm64 + arm64e); the benchmark binaries are arm64-only.
- On Apple silicon the hot per-thread fields live in one `ThreadState` in TSD slot `SMASH_TSD_SLOT_INDEX` (89). A conflict aborts at start: pick another slot or build with `-DSMASH_TSD_SLOT=OFF`.

## Key Conventions

The incident and measurements behind each are in [agents/conventions.md](agents/conventions.md). **Read the entry before working around a rule.**

**Memory and layout**

- Never allocate from the managed heap inside smash internals — use BootstrapAlloc. **Never take its `expand_lock_` from the allocation path** (self-deadlock).
- Data pages never contain metadata.
- A per-page array comes from `bootstrapArray`, which staggers large arrays across cache sets.
- All zero bytes is a `SizeClassStats`'s initial state: a new field starts at 0, and never store a 0 that is already there (it makes the page resident).
- `Slab` is laid out by cache line: keep anything written during a hold, or by a freeing thread, off `lock_`'s line.
- Never walk the slab table past `getTotalArenas() * kNumClasses`, not even to read.
- No per-instance state in a static, a function-local one included: the unit tests run a second heap in one process.
- Every file-scope `extern thread_local` is `constinit`, declared and defined.
- A variable whose only reader is a signal handler is `volatile`.
- A per-page record that a free clears while a compressor thread counts in it is a `Relaxed<T>` cell; a word written under a lock and read without it takes the `__atomic` builtins on both sides.
- An environment string kept past start is a copy (`bootstrapEnv()`). An environment variable sets one thing; an ablation gets its own switch.

**Locks**

- Per-slab and per-page spinlocks, no global heap lock. Prefetch uses `PageLockTable::tryLock()`.
- Never make a system call per list entry under a `Spinlock`: take entries off in bounded batches, release, work, put back.
- A page-lock waiter parks after ~20 µs: never make it spin for ever, and never hold a page lock across anything that can block. It parks on a futex: a condition variable cannot serve, since the fault handler parks too. The lock's token is the thread's kernel id.
- Several page locks are taken in ascending order or with `tryLock`.
- Never make a shared free list lock-free unless it is ABA-safe.
- Read or change `compressed_[i]` only under page `i`'s lock. Blobs are released via `storeOfBlob(page_idx)`, a hint only: keep a wrong guess harmless.
- The allocation path calls no libc function that takes a lock the allocation's caller can hold (`test_thread_getattr`).

**Page state and protection**

- **Every way out of ACTIVE is a CAS**, never a store after a check, and **a lock holder stores ACTIVE last**: a free does not take the lock of an ACTIVE page.
- A page's state is not proof of its protection; the fault handler handles ACTIVE pages too.
- A path that takes a page out of ACTIVE to protect it looks at `held()` after the state change, with a full barrier between; one that protects with no page lock held looks once more after its `mprotect`; one that lets the lock go between claim and `mprotect` looks again when it has the lock back.
- **A restore puts the contents in place while the page is still inaccessible and changes the protection last.** There is no commit-then-copy fallback on either system.
- An undone compression gives back only the write permission (`handBackSnapshotPage`), never the snapshot. `makeResidentPageWritable` never maps a fresh page over a resident one.
- A frame is dropped only once the `mprotect` that makes its page PROT_NONE has returned success.
- At `vm.max_map_count` a restore takes the page's run or its whole VMA. Never `remapPages` a page whose backing holds live data.
- Under a scanning tracker (`idle`, `yt`) a page is snapshotted with a direct memcpy, never through `/proc/self/mem`; every read by a compressor thread that leaves the page uncompressed is recorded (`noteOwnRead`).
- A compressor thread reads a page it is not about to compress at most once for each time the page may have changed.
- Under `SMASH_THP_UNIT` a whole unit comes back whole or not at all (`restoreUnit`), and anything that protects or drops a unit covers all 2 MiB.
- A wrapper that warms a buffer uses `touchByteWritable` (an atomic +0), never a read-then-write.
- Never trust an idle-bitmap mark you have not read back, and never read the idle bit of a page you did not mark.

**Compressor policy**

- Size the worker pool by load, never by a quotient of what the workers achieved.
- A gate that decides from statistics must keep feeding them, and must not decline a page those statistics do not describe (all-zero pages).
- A back-off belongs to the tracker whose phase counts it down.
- A tick must not read anything proportional to the arena's high-water mark. `stop()` never drains the compressed set.

**smash's threads**

- Start one with `startSmashThread()`/`createSmashThread()`, never plain `pthread_create` or a fixed stack size, and call `enterSmashThread()` first in its entry function. It never allocates from the managed heap and has no thread cache; a new allocating entry point must send a marked thread to the system allocator.
- It blocks every asynchronous signal and no synchronous one, SIGSYS and SIGTRAP included (`blockAsyncSignalsOnSmashThread`).
- It must never keep a process alive: register with `exit_guard::ThreadRegistration`, be stopped by `SmashHeap::stopAllSmashThreads()`, never join the calling thread.
- It checks its exit flag **before** parking, and sleeps on a word `stop()` changes, never in a plain `usleep`. An interval ends at a monotonic time, never after a count of sleeps.
- A compressor's threads are created in `start()` and ended by `stop()`, nowhere else. A helper ends on `helpers_exit_`, never on `running_`.
- The compressor starts from constructor priority 201, after alloc8's pthread hooks at 200.
- A thread cache must be reclaimable without the interposer; keep both double-return guards. `newThreadCache()` can return nullptr.

**Arena space and blocks**

- NUMA node pages go back to **their own** arena, never the shared free lists. Any `MAP_FIXED` over a node page must call `vm::g_after_remap_hook`.
- Double-free detection needs **both** the lane scan and the `Span::deallocate` bitmap check, and must **drop** the second free.
- ThreadCache `drain()`/`drainAll()` bucket pointers by `span->arena_id`.
- Never return empty slab spans to the arena on every free. Reclaim in the VmRegion exhausted hook: `tryLock` only, never `allocatePages()`, one pass at a time.
- `realloc` resizes in place when it can. An in-place path never hands back pages a release would treat as part of a whole chunk (`runIsChunkBig`), commits pages past the bump pointer (`ensureCommitted`), and resizes to the page count the span will record.
- Only fresh or decommitted pages go into the shared free map, a sub-arena's clean runs or the chunk pool: `calloc` skips its memset for them. A dirty source reports itself (`took_dirty`, `markDirtyUnlocked`).
- What is over `SMASH_DIRTY_MAX_MIB` goes to the page, whatever `SMASH_PURGE_UNIT_KIB` says; a run a purge cannot take from is not collected as a victim.
- Fresh region goes last: a miss drains what is on its way back before it carves. With no fresh region left, use `takeAny`/`kScanAll`.

**Start, fork, filters, descriptors**

- `SmashHeap()` and `SystemAllocFns::resolve()` must not reach the heap: keep both `early::Window`s around any new code there.
- What the dynamic linker allocates is the system allocator's: a new allocating entry that does not go through `callsiteArena()` or `mallocSlow` asks `g_rtld_text` itself.
- Every `Spinlock` the allocator owns must be in `SmashHeap::collectForkLocks()`, and `ForkLockSet` must never fill. Page locks are the exception (`PageLockTable::resetForFork`).
- A new restore path on an application thread runs inside the fork gate, entered before the page lock; a thread of smash's never waits at the gate, and nothing already inside waits for a slot.
- Anything process-owned that a fault handler uses (a `/proc/self` descriptor, a pid) must not wait for `resetForFork` (`fork_canary_`).
- A fork child's compressor starts at its first thread creation, or at an allocation once it is 100 ms old, never from an allocation glibc or the loader makes.
- The program may be under a seccomp filter that kills: open what is needed later before its code runs, and make no unusual system call from a tick or a restore (a restore writes `/proc/self/mem` with `lseek` + `write`).
- A descriptor smash keeps open goes into `guardDescriptors()` and is closed with `fdguard::closeOwn`, never `close()`. Nothing moves in a `vfork` child.

**Signals and exports**

- An application's `sigaction()`/`signal()` must never displace smash's SIGSEGV/SIGBUS handler. smash's own installs go through `FaultHandler::sysSigaction`; `FaultHandler::start()` must never record its own handler as the chain target.
- A fault smash declines never changes the process-wide disposition while the process goes on; only `terminateWithSignal` resets it.
- smash's handler runs on the alternate stack smash gives each thread; the application's `sigaltstack()` is recorded, not installed.
- The fault handler strips the arm64 address tag before it asks whose the address is (`stripAddressTag`).
- Never export both `name@@VER` and `name@VER` for one interposed function: list only the `_NN` alias in the version script. That script must be a `LINK_DEPENDS` of `smash` and `smash_noopt`.
- Interposed thread hooks are exported at the version callers bind: the base version **and** `GLIBC_2.34`.
- Fault injection goes into `libsmash_testhooks`, never into the library that ships.

## Dependencies

- **alloc8**: Interposition framework (cloned via FetchContent at a pinned commit, `SMASH_ALLOC8_COMMIT` in CMakeLists.txt, with `patches/alloc8/*.patch` applied on top — 0001 `aligned_alloc`, 0002 the `new_handler`, 0003 `getHeap()` re-entry aborts; override with `-DALLOC8_DIR=`, which warns for each patch that tree lacks). Fix alloc8 bugs with a patch there, never by editing `_deps/alloc8-src`; moving the pin means checking each patch still applies and is still needed.

Benchmark-only dependencies (`-DSMASH_BUILD_BENCH_DEPS=ON`): [agents/benchmarks.md](agents/benchmarks.md).

## Benchmarks

See [agents/benchmarks.md](agents/benchmarks.md) for the full benchmark procedure, paper experiments, application-specific configuration, and result provenance.

Most common commands:

```bash
cd build
ctest --output-on-failure                                   # unit + integration tests
python3 ../bench/run_quick_ci.py                            # CI regression (bench_rss + bench_sqlite)
python3 bench/verify_paper_claims.py                        # verify paper figures
python3 ../bench/run_paper_experiments.py --runs 3          # full paper experiments
```

## Releases

Drop-in `libsmash` binaries are published to GitHub Releases by `.github/workflows/release.yml`. Publishing a Release (not a bare tag, not `workflow_dispatch`) is what triggers the build and attaches the assets (Linux x86-64/aarch64 `.so` plus `.deb`/`.rpm`/`.tar.gz` packages, macOS arm64 `.dylib`, macOS fat `.zip`, `SHA256SUMS.txt`) and pushes the `FROM scratch` image `ghcr.io/<owner>/smash:<tag>`. The CMake `install()` rules define the layout every channel shares (`lib/libsmash.{so,dylib}`, `bin/smash`, `include/smash/`); CPack config is `cmake/SmashCPack.cmake`, the Homebrew formula `packaging/homebrew/smash.rb`, the image `packaging/docker/Dockerfile`. See [agents/releases.md](agents/releases.md) for the full procedure, the glibc-floor rationale, the macOS arm64/arm64e split, and the packaging details.

```bash
gh release create vX.Y.Z-alpha --target master --prerelease \
  --title "libsmash vX.Y.Z-alpha" --notes "…"     # publishing triggers the build
```



## Config Tuning

All constants and variables: [agents/config.md](agents/config.md) ("The settings that matter most" for the short list). The ones a session needs most:

- `SMASH_COLD_TIMEOUT_SEC=N`: cold floor in seconds, at most 254 (tests use 1–2). It sets the floor and nothing else. `SMASH_NO_COMPRESSOR=1` switches compression off.
- `SMASH_LARGE_ONLY=1`: the production mode. `SMASH_LARGE_ALLOC_VM_THRESHOLD=N` (1 MiB): below it a block is never compressed.
- `SMASH_VM_GIB=N` (16): arena size. Size it above the live set, or large blocks silently fall back to uncompressed mappings.
- `SMASH_WRITE_TRACK=auto|softdirty|uffd|none|idle|yt`: write detection; `idle` and `yt` are opt-in and need `CAP_SYS_ADMIN`.
- `SMASH_THP_UNIT=1` (opt-in, `idle` only): compress and restore a huge page as one unit.
- `SMASH_SHADOW_CAP_DIV=N` (8), `SMASH_DEFERRED_RECLAIM_DELAY` (1 tick): how much of the heap may sit as blob and frame at once.
- `SMASH_CODEC=lz4|zstd`, `SMASH_PREFETCH=adaptive|fixed|off`, `SMASH_PROFILE=latency|balanced|memory`.
- `SMASH_STATS_SIGNAL=1` (SIGUSR2 stats line), `SMASH_REPORT=1|path`, `SMASH_METRICS_FILE=path`, `SMASH_PRESSURE_LOG=path`: what to look at when something is off.
