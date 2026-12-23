# External-Mapping Tracking (`SMASH_TRACK_EXTERNAL=1`)

smash compresses pages of its own `malloc` arena. Memory a process maps
itself never passes through `malloc`: a bundled allocator's arenas (Valkey or
Redis built with jemalloc, mimalloc, gperftools tcmalloc), CPython's obmalloc
arenas, a frame pool. With `SMASH_TRACK_EXTERNAL=1` the `mmap` / `sbrk` /
Mach VM interposers register such memory in the VmRegion's external-page
table and the compressor treats it like arena pages. **Opt-in, off unless
set**; why is at the end.

The lifecycle described here is from upstream #127 (interface, registration
policy, slot table, the list of calls). What the compressor does at each call
is this branch's, on the machinery it already had; the differences are listed
under "Differences from upstream".

Code: `src/external_track.h` (policy and hooks, both platforms), the
interposers in `src/linux_syscall_wrappers.cpp` and `src/smash_heap.cpp`
(macOS), `VmRegion::trackExternalPage` / `untrackExternalPage`
(`src/vm/vm_region.h`), `CompressorThread::detachExternalRange` /
`detachExternalPage` / `restoreWholeVmaExternal`
(`src/compress/compressor_thread.h`). Tests: `test_external_patterns`,
`test_external_patterns_large_only` ([tests.md](tests.md)).

## Overview (moved from CLAUDE.md, 2026-12-23)

From upstream #127 (registration policy, slot table, the list of calls); what the compressor does at each call is this branch's. Details and the differences: [agents/external-tracking.md](external-tracking.md).

- Opt-in. Private anonymous read-write memory the process maps itself (`mmap`, `sbrk`, `mach_vm_allocate`) is registered in the VmRegion's external-page table, which is how smash reaches a bundled jemalloc/mimalloc/tcmalloc or CPython's arenas. Shared, file-backed, read-only, executable, locked, stack and hugetlb mappings are never tracked (`ext::eligibleMapping`, `src/external_track.h`). Nor is a mapping made by a Go executable's own code (`ext::trackCaller`, from upstream #200): its runtime discards with inline system calls no wrapper sees, and a compressed page came back with its old contents (`test_raw_discard_go*`).
- **Every interposed call that changes tracked memory runs `CompressorThread::detachExternalRange` before the system call**, page by page under the page's lock: `munmap` and `sbrk(<0)` free the blob and recycle the slot (`kUnmap`); a discarding `madvise` frees the blob and keeps the page tracked (`kPurge`); `mprotect`, `mremap`, `mmap(MAP_FIXED)`, `mlock`/`mlock2`/`mlockall` restore and untrack (`kRestore`). A new wrapper for a call that unmaps, moves, discards or re-protects memory must do the same; one for a call that pins pages or puts them under a rule a compressed page breaks goes through `guardRange` (untracked here, held in the arena). **A restore there is the kill switch's drain** (`drainCompressedLocked`), not a fault: nothing is counted and nothing backs off.
- **smash's own `mmap`/`munmap`/`madvise`/`mprotect`/`mremap` are raw system calls** (`vm::rawMadvise`, `rawMprotect`, `mapSyscall(SYS_mremap…)` from `src/util/raw_syscall.h`; **never `syscall()` for these five**, which is libsmash's own function and hands them to the application's wrappers, from upstream #202): the exported wrappers are the application's, and one of smash's calls through them registers smash's memory as an external mapping (`LargeAlloc::resizeInPlace` did).
- External indices are not in address order: code that walks a page's neighbours by index is the arena's. At `vm.max_map_count` an external page comes back with its whole VMA, found by address (`restoreWholeVmaExternal`).
- A page of a reservation that nobody has touched is never aged: the soft-dirty scan takes a page that is neither soft-dirty nor present nor swapped for written.
- The directory from a page's address to its index is a two-level radix tree (from upstream #153; `trkSlot`): one 4 KiB table page for 1024 consecutive pages, two loads and no probing for a lookup. It was a hash that took one table page for each 64-page group of addresses (upstream #141; a page per tracked page before that): 96 000 tracked pages in extents of 8 MiB, smash's metadata resident 7.6 → 2.1 MiB; in 64-page extents 8 MiB apart, the tree's worst case, 7.5 → 7.6. Slots are recycled (`kTrackMaxPages` is 4 GiB of live tracked memory); `smash_page_info` answers for tracked pages, and the stats line gains `external live= cpages= slots_hw=`.
- Tests: `test_soak*_external` and `test_fork_stress*_external` (tracked extents that go cold and are then purged or unmapped unread; as upstream wrote them every purge followed a full read, and none met a compressed page), `test_external_patterns`, `test_external_patterns_large_only` (one executable, both modes; every case waits for the state COMPRESSED, not for an inaccessible page, which here is also what the read check's arming looks like). The macOS interposers are upstream's text, not compiled on this branch.

## Indices

In full mode the VmRegion keeps the contiguous arena (indices
`0 .. contig_pages_-1`) and a directory of external pages (indices
`contig_pages_ .. contig_pages_ + kTrackMaxPages - 1`), so the page-state and
lock tables and every per-page array of the compressor cover both.
`committedPages()` is the high-water mark across both; `pageIndex(addr)` is 0
for an address that is neither, and `pageAddress(idx)` is null for a slot that
is not in use. External indices are **not in address order**: anything that
walks neighbours (`restoreWholeVma`, `inaccessibleNeighbors`, batched
`mprotect`) is the arena's, and the external case needs its own code.

The directory is a two-level radix tree keyed by page number (`trkSlot`,
from upstream #153): a first level of 2^20 pointers (8 MiB of address space,
demand-zero), one per 2^16 pages, and second-level tables of 2^16 32-bit
indices (256 KiB each, mapped at first use, never unmapped). One 4 KiB table
page serves 1024 consecutive pages, a lookup is two dependent loads, and an
untracked page leaves a zero, not a tombstone. A second-level table is made
under `trk_l2_lock_`, a leaf lock in the fork lock set.

Before that it was an open-addressed hash of 16-byte entries, 32 MiB of
address space. Each page was hashed by itself at first, and every tracked
page made 4 KiB of the table resident (16 MiB for 4096 pages of one mapping;
upstream measured 21 MB of extra metadata on RocksDB's 4.7K external pages);
then a 64-page group of addresses took one place (upstream #141), a table
page per group. All of smash's metadata resident
(`smash_rss_part_bytes{part="metadata"}`) with every tracked page written
once, the commit before and this one:

| tracked as | hash, by group | radix tree |
|---|---|---|
| 4096 pages in a row | 0.86 MiB | 0.63 MiB |
| 47 extents of 8 MiB, 16 MiB apart (96 256 pages) | 7.63 | 2.13 |
| 1500 extents of 64 pages, 512 KiB apart (96 000) | 7.62 | 2.50 |
| 1500 extents of 64 pages, 8 MiB apart (96 000) | 7.47 | 7.62 |

The directory itself, from a `-DSMASH_DEBUG_STATS=ON` build: the hash 5.99
MiB in the last line's layout; the tree 6.14 MiB there, 0.77 MiB in the
third and 0.39 MiB in the second (`test_vm_region` holds the first line:
256 KiB against 24). The last line is the tree's worst case, every extent
in a 4 MiB stretch of its own. Registering the 96 000 pages takes what it
did (177-207 ms for map and first touch, either way). An arena past 16 TiB leaves external
tracking off: an entry is a 32-bit index.

`kTrackMaxPages` is 4 GiB of **live** tracked memory (1M slots at 4 KiB). It
was 128K slots that were never given back: a process that maps and unmaps
1 MiB arenas (CPython) used them up, and tracking ended for the rest of the
run. Slots of untracked pages go on a free list now. With every slot taken, a
page that is tracked already still answers with its index and a new one is
refused before a table is made for it. Track, untrack
and recycle are serialized by `track_lock_` (a leaf lock, taken on the
interposer paths only, and in the fork lock set); lookups from the fault
handler and the compressor take no lock. Every per-page table is demand-zero,
so the larger budget costs address space, not memory.

## What is registered

`ext::eligibleMapping`: private anonymous, protection exactly
`PROT_READ|PROT_WRITE`, and none of `MAP_SHARED` (a forked child's write would
leave the parent's blob stale), `MAP_STACK` / `MAP_GROWSDOWN`, `MAP_HUGETLB`,
`MAP_LOCKED`. Read-only and `PROT_EXEC` mappings are skipped: a restore makes
a page `PROT_RW`, which would take the exec bit from a JIT region.

- the result of `mmap` / `mmap64`;
- growth of the break through `sbrk` / `__sbrk` (gperftools tcmalloc calls
  `__sbrk`); glibc malloc's own growth is an internal call and never reaches
  the wrapper;
- `mach_vm_allocate` / `vm_allocate` in the process's own task (macOS);
- not a mapping larger than the whole slot budget (one warning): such a
  mapping is an application's own pool, kept warm;
- not a mapping made by the code of a **Go executable** (`ext::trackCaller`,
  from upstream #200). A cgo build maps its heap through libc's `mmap` and
  discards it with `madvise` calls made by an instruction of its own; a
  compressed page then came back with its old contents, 128 of 128 in
  `test_raw_discard_go`, and Go 1.26 takes such memory for zeroed. The
  executable is recognised by its `.go.buildinfo` section, read once at
  start-up and only with tracking on; the caller by the return address of
  `mmap` or of `syscall()`. Mappings that shared libraries make in such a
  process are tracked as before. Not recognised: a Go c-shared library in a
  program that is not Go. Upstream tracks these mappings while its
  userfaultfd reclaim runs. **No real Go program has been run here.**

smash's own `mmap`, `madvise`, `mprotect`, `mremap`, `mlock` and
`sigaltstack` are raw system calls (`vm::rawMadvise`, `rawMprotect`, ...), so
the exported wrappers never see smash's memory. `LargeAlloc::resizeInPlace`
called `mremap` through the wrapper, which registered the grown part of a
block of smash's own as an external mapping.

## What the application may do to a tracked page

Each call that changes tracked memory runs
`CompressorThread::detachExternalRange` **before** the real system call, page
by page under the page's lock; no system call of the application's runs under
a page lock.

| Call | Mode | What happens to each tracked page |
|---|---|---|
| `munmap`, `sbrk(<0)` | `kUnmap` | the blob is freed, the page untracked, its slot recycled |
| `madvise` with `MADV_DONTNEED`, `MADV_FREE`, `MADV_REMOVE`, `MADV_DONTNEED_LOCKED` (macOS: `MADV_FREE_REUSABLE` too) | `kPurge` | the blob is freed and a compressed page made accessible; the page stays tracked |
| `mprotect` | `kRestore` | restored and untracked; registered again only when the whole range was tracked and the new protection is plain read-write |
| `mremap` | `kRestore` | the old range (and a `MREMAP_FIXED` target) restored and untracked; the result registered if the source was tracked |
| `mmap(MAP_FIXED)` over tracked pages | `kRestore` | restored and untracked. Restored, not discarded: a `MAP_FIXED` that fails leaves the old mapping |
| `mlock`, `mlock2` | `kRestore` | restored and untracked: locked memory is to stay resident. `mlockall` untracks every page, and with `MCL_FUTURE` nothing is registered afterwards |
| `madvise` with `MADV_WIPEONFORK`, `MADV_DONTFORK`, `MADV_GUARD_INSTALL` | `kRestore` | restored and untracked, for good (from upstream #141; `ext::holdAdvice`) |
| `madvise` with `MADV_POPULATE_READ`, `MADV_POPULATE_WRITE` | `kRestore` | restored, and registered again after the call when the whole range was tracked |
| `ioctl(UFFDIO_REGISTER)` on a userfaultfd of the application's | `kRestore` | restored and untracked (from upstream #141) |
| liburing's `io_uring_register_buffers`, `_tags`, `_update_tag` | `kRestore` | every buffer restored and untracked (from upstream #141) |

The same calls through libc's `syscall()` take the same way since 2026-12-22
(from upstream #202; `wrappedMapCall`, [syscall-compat.md](syscall-compat.md)).
Before, with every page compressed: `syscall(SYS_madvise, MADV_DONTNEED)`
left the old contents on 128 of 128 pages, and a `syscall(SYS_mremap)` that
moved the mapping ended in SIGSEGV at the new address, which smash did not
know (`test_raw_discard_libc`, `test_raw_mremap_libc_*`).

What went wrong without each, on this branch before the port
(`test_external_patterns`' cases, [tests.md](tests.md); the first is from
the code and this file's earlier text, the rest were run):

- `munmap` marked the pages EMPTY and kept the blobs: every compressed page
  of every unmapped mapping stayed in the store.
- `madvise(MADV_DONTNEED)` on a compressed range did nothing to smash's
  state, and the next access decompressed the **old** contents over memory
  the allocator took for zero (jemalloc's `calloc`).
- `mprotect(PROT_READ)` on a compressed range made the dropped pages
  readable: zeros. A `PROT_NONE` guard page inside a tracked mapping was
  watched like any page, made writable by the fault handler and compressed.
- `mremap` moved the pages and left the state behind: wrong data.
- `mlock` of a compressed range failed with `ENOMEM`.
- `sbrk` growth was not tracked at all.
- The four rows from upstream #141 (2026-12-11; a 4 MiB mapping with every
  page compressed, `test_hold_calls_external`): after `MADV_WIPEONFORK` a
  fork child read the parent's data on every page (the fault restored the
  blob, which the child has a copy of); `MADV_POPULATE_WRITE` failed with
  `EINVAL`; after `UFFDIO_REGISTER` in missing mode the first touch of the
  range was a SIGBUS (smash's restore of a dropped page is a missing-page
  fault to the application's userfaultfd); a buffer registered with io_uring
  and then compressed and written again went to the file with its **old**
  contents under `SMASH_SOFTDIRTY=0`, `SMASH_WRITE_TRACK=uffd` and `none`.
  Under soft-dirty the last does not happen, by the kernel's doing and not
  smash's: `clear_refs` leaves the soft-dirty bit of a pinned page set, so
  the page never looks cold. `MADV_DONTFORK` showed no failure here before
  the port; it is untracked as upstream untracks it. The same calls on
  malloc'd memory: "Calls that put pages under a rule of the kernel's" in
  [syscall-compat.md](syscall-compat.md).

**A restore here is the kill switch's drain** (`drainCompressedLocked`), not a
fault: nothing is counted against the page's bucket and no page backs off, so
a range that is settled and registered again (an allocator's
`mprotect(RW)` "commit", a `mremap`) is compressed again after one cold
floor. Upstream restores through the fault path. At the VMA cap the restore
waits as a fault does (`capStall`, fatal after 2 s) instead of letting the
application's call act on a page without its contents.

**A purge keeps a watched page watched.** `kPurge` on an ACTIVE_MONITORING
page frees nothing (there is no blob) and leaves the protection: the next
access is a fault the handler knows. Only a compressed or shadow page is made
accessible, since the application's `madvise` is about to give it a zero
frame.

A tracked page that a thread is blocked on (a mutex or condition variable
of a bundled allocator's, in its own arena) is pinned for the wait like an
arena page, by index (`CompressorThread::pinWaitPage`, from upstream #146;
`test_futex_wait_external`). It stays tracked: the pin ends with the wait.

## Reads of a page nobody has touched

A large reservation (mimalloc maps 1 GiB `MAP_NORESERVE` arenas) is mostly
pages that were never touched. They are tracked, and under soft-dirty they
read as "not written", so they aged, were armed and "compressed" to zero
marks: no memory saved, the application's first touch a fault, and a VMA
split per run. The soft-dirty scan now takes a page that is neither
soft-dirty nor present nor swapped for written (`readSoftDirty`'s external
part, which also reads address-contiguous runs in one `pread` instead of one
per page), so such a page never ages. From upstream, where the same rule sits
in its `PAGEMAP_SCAN` path.

## The VMA cap

External pages are protected one by one like arena pages, so they split VMAs
the same way, and at `vm.max_map_count` a single-page restore fails with
`ENOMEM`. `restoreWholeVma` and `restoreNearCap` walk neighbours by index and
returned false for an external page: the access stalled for 2 s and the
process aborted ("could not be made accessible"; upstream's spun for ever,
found there in a Valkey `BGSAVE` child). `restoreWholeVmaExternal` finds the
page's VMA in `/proc/self/maps`, walks it by address, and restores it in one
`mprotect` when every page of it is a tracked external page (a region of the
application's own that the kernel merged into the VMA keeps its protection);
of a VMA longer than `kMaxVmaRunPages` it restores the piece toward the
nearer end, which needs no split either.

## fork

`track_lock_` is in the fork lock set. Page locks need nothing new here:
`PageLockTable::resetForFork` resets every page lock in the child whether or
not a tick was in flight, which is what upstream's fork gate
(`pauseForFork` waiting for detaches, the child releasing locks whose owner
is gone) is for there.

## Alternate signal stacks

A suspended coroutine's stack in a plain read-write mapping goes cold and is
compressed; the first touch on resume faults with the stack pointer inside
the inaccessible range, and without an alternate stack the kernel cannot push
the signal frame. This branch gives every thread smash's own alternate stack
in every configuration (`ensureAltStackForThread`, `SA_ONSTACK`) and records
an application's `sigaltstack()` without installing it, so the case passed
before the port and there is no `sigaltstack` row in the table above.
Upstream installs the application's stack and therefore restores and untracks
it.

## Statistics

With `SMASH_STATS_SIGNAL=1`, SIGUSR2 prints a second line once anything has
been tracked: `[smash stats] external live=N cpages=M slots_hw=K` (pages
tracked now, how many of them are compressed, slots ever in use).
`smash_page_info` answers for a tracked external page (it was the arena's
only), which is how the tests wait for compression.

## Differences from upstream

- **No userfaultfd mode on this branch** (the port of upstream's uffd write
  tracking is deferred to the last step that touches it), so upstream's
  per-run async write-protect registration of external pages, its
  `vmaCountNow` change and `scanExternalWritten` are not here. External pages
  are tracked by soft-dirty like the arena.
- Restores are quiet (above); the purge keeps a watch; at the VMA cap a
  detach waits.
- No fork gate, no `sigaltstack` detach (both above).
- Upstream's check of the `PROT_NONE` result before a shadow page is dropped
  is here for the batched reclaim, the arena's too ("A page dropped while its
  PROT_NONE was refused" in [defect-history.md](defect-history.md)).
  Upstream's other half, a VMA count that is read for real whenever external
  pages are live, concerns its uffd mode and is not here; the estimate here
  does not see what the application maps, which is how the reclaim gets to
  the cap at all.
- `MADV_POPULATE_*`: upstream reads every page of the range, a fault and a
  count against its bucket for each; here the range is detached quietly and
  registered again. An arena page under one of #141's calls is **held**,
  which upstream has no counterpart of (its guards are for external
  mappings only).
- From #141's tests: the external memory in `soak_test` and
  `fork_stress_test` (registered here as tests of their own, with slow
  extents so that a purge meets a compressed page: [tests.md](tests.md)),
  the option that forces tracking on for the whole suite, and
  `bench/fork_stress_loop.sh`, `bench/paper_te_ab.sh` and the VMA counts in
  `bench/bench_bundled_alloc.py` as they are (not run here: they need the
  benchmark applications). Their setting `auto` leaves the variable unset,
  which on this branch is off; upstream's `bench/te_auto_chain.sh`, the
  measurement chain for its default of on-under-userfaultfd, waits with
  that default.
- Not taken from #141 yet, all of its userfaultfd mode: reclaim of external
  pages by `UFFDIO_MOVE`, tracking on by default (`auto`) where that mode
  works, its fork paths, `test_te_auto*` and `test_move_refused`.
- The macOS interposers in `smash_heap.cpp` (madvise, mprotect, mlock,
  mlockall, the path calls, stdio first fill) are upstream's text and **have
  not been compiled or run on this branch**.
- The test waits for the state COMPRESSED. Upstream's waits for half the
  range to be inaccessible, which here is also what the read check's arming
  looks like; and five cases are this branch's (`vmarestore`, `release`,
  `reprotect`, `mlockall`, the strict second round), because upstream's cases
  passed with the code they are named after removed.

## Not covered

- An application's `mprotect`, `madvise(MADV_DONTNEED)` or `mlock` on
  **malloc'd** memory is not this document's subject (`detachExternalRange`
  skips arena pages, as upstream's does, and none of it needs
  `SMASH_TRACK_EXTERNAL`). The calls themselves are right since 2026-12-11;
  what the application's protection or lock means afterwards is not: "The
  application's calls on arena memory" in
  [syscall-compat.md](syscall-compat.md).
- A thread smash has not seen (no `threadInit`) whose own alternate stack is
  in a tracked mapping.
- Kernel access outside the interposed system calls: AIO and `O_DIRECT`
  submission, RDMA or VFIO pinning, `process_vm_readv` from another process.
  A frame the kernel holds pinned is not the frame a restore writes. This
  exists for `malloc` memory too; tracking widens it to every private
  anonymous mapping. io_uring fixed buffers are guarded since 2026-12-11
  where the registration goes through a shared liburing; **a statically
  linked liburing and a raw `io_uring_register` are not seen**. A library
  that pins and calls `MADV_DONTFORK` on what it pins (libibverbs does, for
  fork safety) is untracked by that call.
- An application that uses userfaultfd on its own mappings and registers
  them with a raw system call instead of libc's `ioctl`.
- A discard, `mremap` or `munmap` made by a `syscall` instruction of the
  program's own. A discarded page that was compressed reads its old contents,
  and a compressed page that is moved faults at an address smash does not
  know (SIGSEGV); `munmap` and an in-place shrink are right
  (`test_raw_mremap_unmap`, `_shrink`). Upstream learns of these from events
  of its userfaultfd reclaim (#200, #202), which is not here; with that
  reclaim off it has the same two holes.
- GC runtimes (JVM, Go, V8): a collector touches every live object each
  cycle, installs its own SIGSEGV handler, and Go maps with raw system calls
  that no interposer sees.

## Why opt-in

Upstream's decision, kept: the default stays off. Its reasons, measured on
its own library (x86-64, kernel 6.12): fill time +6 % to +22 % on four
bundled-allocator workloads at a 1 s cold timeout, and a Valkey that parks at
the VMA guard at about 22 % reduction because every scattered restore splits
a `PROT_NONE` run. Its not-tested list is the "Not covered" list above.

Earlier note, still unresolved: one Firefox trial (5 tabs, 90 s) suggested
the registration path cost stability (33-35 s lifetime against 61 s), with
variance too high to call it. The "compressed=266K pages" seen then was
mostly reservations that were never touched; those are no longer aged (above;
not measured again on Firefox).
