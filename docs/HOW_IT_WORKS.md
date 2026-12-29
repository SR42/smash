# How smash works

## The basic loop

1. **Allocation.** smash interposes on `malloc`/`free` through [alloc8](https://github.com/emeryberger/alloc8). Objects up to 16 KB live in size-classed slabs; larger ones get their own pages. All of it comes from one large virtual-memory reservation, so smash can track every page.
2. **Tracking.** A background thread runs once a second and records which pages were written or read since the last pass.
3. **Compression.** Pages that stay cold past the timeout, and are worth compressing, go into a separate store. Their physical memory is then returned to the kernel: `MADV_DONTNEED` on Linux, `MADV_FREE_REUSABLE` on macOS.
4. **Decompression.** When the program touches a compressed page, a fault handler restores it before the access completes. The program never sees the difference.

## Why the defaults work out of the box

The defaults are the tuned configuration. Each one targets a way a compressing allocator usually goes wrong:

- **Only cold data is compressed.** smash tracks every page and compresses one only after it has gone untouched for the cold timeout (10 s by default). A page that stays in use is never compressed, so the hot path pays nothing.
- **Tracking is cheap.**
  - On Linux 6.8+ smash uses `userfaultfd`, with no setup. Writes are tracked with write-protection, and a compressed page that gets touched comes back through a lightweight fault instead of a signal.
  - On older kernels and macOS it falls back to `mprotect`-based tracking.
  - The optional `smash-idled` helper gives exact read tracking from the kernel's idle-page bitmap (see [CONFIGURATION.md](CONFIGURATION.md)).
- **A page is released only after it proves it is cold.** smash compresses a copy first and keeps the original page for about a second. If the program writes to it in that window, the copy is discarded and nothing is lost. Redis, for example, updates an object's LRU field on every read.
- **New objects stay off cold pages.** smash's temperature-aware placement (TAP) never puts a new object into a free slot on a cold page; it uses a warm or empty page instead. Cold pages stay cold and stay compressed, instead of being woken up by one new object.
- **Similar data lands together.** Allocations from the same call site share an arena, so a page holds similar objects. That compresses better and makes each page's compressibility predictable.
- **Incompressible pages are skipped.** A return-on-investment check compares each page group's compression ratio and CPU cost against how long the page has been idle. Data that won't shrink is left alone. Compression uses zstd level 1.
- **It stays out of the way.**
  - The compressor scales its worker threads with the amount of cold data and backs off when the CPU is busy.
  - It budgets the number of memory mappings it creates, so it never runs into the kernel's `vm.max_map_count` limit.
  - System calls that hand smash-managed buffers to the kernel (`read`, `write`, stdio and so on) are guarded, so the kernel never sees a compressed page. See [agents/syscall-guard.md](../agents/syscall-guard.md).

## Formal models

`model/` holds TLA+ models and Lean 4 proofs of smash's page state machine, and of specific races that caused real bugs.
- **Lean:** the proofs are machine-checked and use no `sorry`.
- **TLA+:** each bug model has a pre-fix variant, which TLC shows violates the property, and a fixed variant that passes.

`SmashCoreConc.lean` proves two properties of the model, for any number of pages and threads and every interleaving:
- a page is never marked ACTIVE while still protected;
- a compressed page is always inaccessible, has its compressed copy, and holds no physical memory.

The code has one known race outside this abstraction: a batched Phase 3 `mprotect` can leave a just-restored ACTIVE page read-only until its next write fault. The kill switch repairs it.

What is *not* proven:
- that the C++ code matches the models: they are hand-written abstractions, with no refinement proof;
- weak (ARM64) memory ordering: sequentially consistent memory is assumed;
- the compression codecs;
- liveness beyond a small model: `SmashLiveness` checks that accesses complete, locks are released and cold pages get compressed, assuming fair locks and a prefetch shorter than the cold timeout.

The TLC runs are bounded. Every configuration is exhausted at its stated bounds, `SmashCore.cfg` at 951M distinct states. See [model/README.md](../model/README.md).
