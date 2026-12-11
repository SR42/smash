# Clang Thread Safety Analysis

Smash's locking is statically checked with
[clang -Wthread-safety](https://clang.llvm.org/docs/ThreadSafetyAnalysis.html).
The lock primitives carry capability attributes (`src/util/thread_safety.h`,
no-ops under gcc), so clang proves at compile time that shared state guarded by
a lock is only touched while that lock is held, and that lock/unlock pairs
balance on every path.

## Running

```bash
# inside the build container (clang 21):
bash tools/ts_check_all.sh    # runs -Wthread-safety on every compiled TU
```

It reuses the exact flags from `build_bench2/compile_commands.json`, swapping
`g++ -c` for `clang++ -fsyntax-only -Wthread-safety`.

## Current result

**0 thread-safety warnings** across the compiled translation units
(`smash_heap.cpp`, `linux_syscall_wrappers.cpp`).

## What is checked

- `Spinlock` is a `CAPABILITY("mutex")`; `lock/unlock/tryLock` are
  `ACQUIRE/RELEASE/TRY_ACQUIRE`; `LockGuard` is a `SCOPED_CAPABILITY` (RAII).
- `Slab::lockSlab/unlockSlab`, `LargeAlloc::lockAlloc/unlockAlloc` —
  `ACQUIRE/RELEASE` (manual hand-off locks).
- `CompressStore::bumpAlloc(Shard&, …)` is `REQUIRES(shard.lock)`: clang
  verifies both callers (`store`, `release`) hold the shard lock — this
  enforces the "caller must hold the shard lock" contract that was previously
  only a comment.

## Documented limitations (clang cannot model these)

- **Per-page locks** (`PageLockTable::lock(page_idx)`): an *array of locks
  indexed at runtime*. The analysis cannot distinguish `lock(5)` from
  `lock(6)`, so per-page lock discipline (the compressor↔fault-handler
  coordination) is **not** statically checkable. It is covered instead by the
  TLA+ models (`SmashRestoreRace`, `SmashSnapshotRace4`) and the multithreaded
  `test_contention` runtime test.
- **`SmashHeap::lock/unlock`** acquire the whole slab array in a loop — the same
  "locks in a loop" limitation — so they are marked `NO_THREAD_SAFETY_ANALYSIS`.
  They are exact mirror images and short-circuit identically, so the pairing is
  balanced by construction.

## Runtime: ThreadSanitizer

The static analysis says nothing about data that is deliberately accessed
*without* a lock. The direct-linked unit tests can be run under
`-fsanitize=thread` (how, what it found and what was fixed:
[agents/safety.md](../agents/safety.md#threadsanitizer)), and the CI
`stress` job runs them so, report-only until that step has been seen green.
The conventions that keep that run clean:

- Lock-free hints that several threads read and write (per-page cold
  counters, restore marks, tier tags, a slab's cold counts) are `Relaxed<T>`
  (`src/util/relaxed.h`): relaxed atomic loads and stores on the same
  storage, no layout change. A plain `uint8_t` shared that way is a data race
  even when a stale value is fine. A cell is not copyable, so it cannot go
  through a variadic call or a `memset` unnoticed (`relaxedFill`).
- A word that one side writes under a lock and the other reads without it (a
  span's free bitmap, read by the compressor) is stored and loaded with the
  `__atomic` builtins on both sides.
- A shared cache written by several threads (the call-site hash cache)
  validates an entry with a per-entry sequence (seqlock), not by the order
  of its stores.
- No per-instance state in statics, function-local ones included: the unit
  tests run a second `SmashHeap` or `CompressorThread` in one process.
- A compressor's threads are created in `start()` and ended by `stop()`;
  nothing else creates one, and a `stop()` waits for a `start()` that is
  still under way on another thread.

Together with the TLA+ models, `test_contention` and ThreadSanitizer, this
gives three independent layers of assurance on the concurrency: static (clang,
for fixed-identity locks), model-checked (TLA+, for the page state machine),
and runtime (the contention stress test, with and without the sanitizer).
