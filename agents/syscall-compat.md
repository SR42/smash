# Syscall & Buffered I/O Compatibility

Smash's mprotect-based monitoring (PROT_READ) and compression (PROT_NONE) can conflict with kernel syscalls that access userspace buffers. **The kernel does not raise a signal for syscall-side faults**: when `copy_from_user`/`copy_to_user` (Linux) or `copyin`/`copyout` (macOS) hits a protected page during a syscall, the kernel uses the page-fault fixup path to convert the fault into `-EFAULT` and discard the address. The SIGSEGV/SIGBUS handler in `fault_handler.h` only fires for direct user-code accesses; for syscalls we have to detect EFAULT ourselves and trigger a userspace touch (which *does* go through the handler) so the page can be decompressed.

## Overview (moved from CLAUDE.md, 2026-12-23)

See [agents/syscall-compat.md](syscall-compat.md) for details on EFAULT-driven decompress-and-retry, DYLD interposition limitations, buffered-I/O carve-outs, and the full list of interposed functions per platform. It also records two things worth knowing before adding a wrapper: a wrapper exported only at the base glibc version never runs when glibc versions that symbol (the caller binds the versioned one: `test_symbol_versions` compares every function libsmash defines with the default version the loaded system libraries give it, so a new wrapper at the wrong version fails it), and a measured audit of which syscalls still return `EFAULT` when their buffer is on a compressed page.

The EFAULT retry is only safe when the kernel did nothing. An out-parameter the kernel writes **after** acting (`wait4`/`waitid` status, `accept`/`recvfrom` address, `recvmsg`'s `msghdr` and control data, `sendfile` offset, `sendmmsg` `msg_len`, old mask/limit, `nanosleep` `rem`) goes to the kernel as a **stack copy** when it is on a smash page (`withOut`, `withAddrOut`, `recvmsgOut`), never retried: the retry reaped, accepted, received, sent or slept a second time (`test_syscall_side_effect`). `read` on an `eventfd`/`signalfd`/`timerfd`/`inotify`/tty can still lose what it consumed (its data buffer cannot be bounced).

A buffer that is only partly accessible (first page writable, a later one watched or compressed) makes file I/O return a **short count** instead of `EFAULT`; `fileIoWith1Buf`/`fileIoWithIovec` continue the transfer for regular files and block devices only (never sockets/pipes, where continuing would block). Before that fix a 2 MiB `read` under `SMASH_SOFTDIRTY=0` could return 4 KiB. Stdio stream buffers come from the system allocator, not smash (`StdioBufferCaller`: allocations made from glibc's `_IO_file_doallocate`), because glibc fills them with an internal `read` that never reaches the EFAULT retry: in full mode `getline`, `fscanf` and every `*_unlocked` reader lost data with errno 14, and so did fortified `fgets`/`fread` (`__fgets_chk`/`__fread_chk`, now wrapped). On a message socket (UDP, AF_UNIX dgram/seqpacket) a faulting receive makes the kernel **drop the datagram**, so the EFAULT retry returned the next one: receives into smash memory on such sockets now peek first (`peekedRecv`), and `recvmmsg`/`sendmmsg` are exported at `GLIBC_2.12`/`2.14` too — at the base version alone they never ran.

**A stdio call that blocks holds the memory the kernel will copy to or from** (from upstream #183/#185/#187; the holds are this branch's). glibc's own `read()`/`write()` inside a stream function can sit in the kernel past the cold floor, and a page made inaccessible meanwhile fails the copy: `getline` on a 1 MiB `setvbuf` buffer, `fread` of the buffer's size or more into the heap, `fputs`/`fwrite` of that size from it, each `EFAULT` in both modes. A buffer the program gives a stream (`setvbuf`, `setbuffer`, `setbuf`, and the byte inside the `FILE` of an unbuffered one) is held until `fclose`, `pclose`, `fcloseall`, `freopen` or the next `setvbuf` (`StreamHolds`, `hold::kStdio`: a reason bit, so a fork child has it; a table of streams, because two buffers can share a page and a bit is no count). **A page held for a stream stays writable** (`keptWritable`, with a waiter's pin): the other hold reasons leave Phase 3's `PROT_READ` watch alone, and the kernel writes through the program's mapping. The caller's memory on glibc's direct path (`directIo`) is held for the call with a run of wait pins (`CallPins`). **A range that routes allocations to the system allocator is found in `SmashHeap()`**, not only in libsmash's constructor: a library the program links runs first, and one stdio read there memoized an arena for glibc's buffer call site (`test_stdio_blocked_read*`; [agents/syscall-compat.md](syscall-compat.md), "A stdio call blocked on the program's memory").

**An `ioctl`'s argument can point at more memory**, which the wrapper's warming and retry do not see: `SIOCGIFCONF` into a compressed `ifc_buf` and `SIOCETHTOOL` with a compressed `ifr_data` were `EFAULT`. A socket's two shapes are held for the call (`socketIoctl`: the `ifconf` buffer; an `ifreq`'s `ifr_data` at a guessed length, 256 bytes and 64 KiB after an `EFAULT`). **A guessed range stops at the first page it cannot hold**: a write-touch of a freed, dropped page gives it a frame the allocator knows nothing of (upstream #189). Every other driver's nested pointers (`SG_IO`, `USBDEVFS`, DRM, V4L2, the wireless extensions) are not covered (`test_ioctl_nested_*`).

**One function, two names.** glibc on a 64-bit system gives `pread` the second name `pread64`, and so on for every function with a large-file twin; a program built with `-D_FILE_OFFSET_BITS=64` binds the second (Python, git, the distributions' SQLite, libuv). libsmash defined the first only, and for those programs the wrapper did not exist: `os.preadv` into a buffer gone cold was "Bad address", in large-only mode too. `pread64`, `pwrite64`, `preadv64`, `pwritev64`, `preadv64v2`, `pwritev64v2`, `getrlimit64`, `setrlimit64`, `statvfs64`, `fstatvfs64`, `fstatfs64` and `prlimit` are the wrappers now. **A new wrapper is exported under every name glibc has at its function's address** (`nm -D` of libc, by address; `test_symbol_versions` sweeps only names libsmash already defines). Upstream #176's guard of every system call from generated tables is not taken; what it covers that this branch does not (a raw `syscall()` with cold arguments, some sixty libc functions) is listed in [agents/syscall-compat.md](syscall-compat.md), "Upstream's syscall guard" (`test_lfs_names*`).

**A path is a buffer too.** The kernel copies a path string itself, so a name kept in a heap string that had gone cold made `open`, `rename`, `unlink`, `stat`, `fopen` and the rest fail with "Bad address": 59 of 63 calls measured. Each wrapper makes the call and, on `EFAULT`, reads the path and makes it once more (`vm::retryPath`: the kernel copies every path before it acts on any); upstream #127 warms every path before every call and replaces libc's function with a raw system call. `freopen` reads first, since it closes its stream before it opens. `connect` had no wrapper at all (the address is copied the same way); it retries like `bind`. Because `open` is libsmash's own function now, **code that can run in the fault handler makes its system calls raw** (`test_path_efault*`).

**A thread blocked on a pthread or semaphore object pins the object's pages** (from upstream #146: the wrappers and the interface; the pin is this branch's). An interrupted futex wait (a handled signal, `SIGSTOP`/`SIGCONT`, a ptrace attach) is started again by the kernel, which reads the futex word in kernel mode: on a page that had gone `PROT_NONE` meanwhile that is `EFAULT`, and glibc aborts ("The futex facility returned an unexpected error code"). All 17 waits measured did (`pthread_cond_*wait`, `pthread_mutex_*lock`, the rwlock and semaphore waits, `pthread_barrier_wait`). Each is wrapped and holds a `waitpin::Guard` for the wait (`src/wait_pin.h`); a lock is tried first, so a free one pins nothing. The pin (`CompressorThread::pinWaitPage`) is a counted hold in the page's hold word, and **every path that protects a page that is ACTIVE or watched looks at the hold after its claim, with a full barrier between** (`armReadBatch`, `flushPhase3Run`, the escalations): a new one must too. The page stays writable, not only readable (a priority-inheritance lock's word is written by the kernel). The price: an uncontended `pthread_mutex_lock` + unlock 4.4 → 5.7 ns, and a mutex four threads fight over 10 % fewer pairs, from the try, not the pin. `SMASH_WAIT_PIN=0` switches the pins off. (`test_futex_wait*`, `test_compression_wait_pins*`; [agents/syscall-compat.md](syscall-compat.md), "A thread blocked on a pthread or semaphore object".)

**Futex waits past the pthread functions** (from upstream #148) take the same pin two ways. **`syscall()` is libsmash's** (x86-64, aarch64): it makes the system call itself and holds a guard for a futex call that sleeps and for `futex_waitv` (the words and, here, the list), which covers Rust's `std`, `std::atomic::wait`, abseil and folly; before it a raw wait on a cold page returned `EFAULT` and `std::atomic::wait` threw. **Once a tick, before Phase 1** (which arms the read check; upstream scans after it), the coordinator reads what every application thread is blocked in (`/proc/self/task/<tid>/syscall`) and each thread's robust list, and pins the pages under those words until a scan no longer finds them (`scanFutexWaiters`): a futex call made inline, glibc's own locks (a stream another thread holds: abort), a robust mutex whose holder dies (the next locker got `ETIMEDOUT`, not `EOWNERDEAD`). About 10 us per thread per scan; a scan waits one tick for each 2 ms the last took, never as long as half the cold floor. **The scan has a window** (a wait that starts after a tick's scan is unpinned until the next), which is why the pthread wrappers stay; a membership test in front of their try was measured and loses. `SMASH_WAIT_SCAN=0` switches the scan off. Not covered: a process whose `/proc/self/task` files cannot be read (no `/proc`, not dumpable). (`test_futex_wait*`, `test_futex_wait_noscan`; [agents/syscall-compat.md](syscall-compat.md), "Futex waits past the pthread functions".)

**`posix_spawn` holds what its child reads** (this branch's). glibc's spawn child runs on the parent's memory with every signal blocked and at its default, and the parent stores `*pid` with every signal blocked: a fault there is not smash's to handle, the kernel kills. A list of file actions on a compressed page (two actions, in full mode) gave a child dead of SIGSEGV before it ran, with `posix_spawn` returning 0; the attributes or the `pid_t` there killed the caller. The wrappers (`posix_spawn`, `posix_spawnp`, `pidfd_spawn`, `pidfd_spawnp`) hold every page the child reads in user mode and the parent writes, for the length of the call (`SpawnPins`: wait pins, a run per stretch of pages). **Reading the pages first is not enough**: a read does not start a page's count again, and the read check arms a page in the middle of a child's walk (`test_spawn_cold_busy`). `system()` and `popen()` hold their command line (glibc spawns `sh -c` itself and the kernel read it unread: 127, "Bad address"), and `execl`, `execlp`, `execle`, `fexecve` and `execveat`, which had no wrapper and returned `EFAULT`, read their strings first. **An exec wrapper never holds**: a successful exec does not return, and in a `vfork` child the counts are the parent's (`test_spawn_cold_*`; [agents/syscall-compat.md](syscall-compat.md), "posix_spawn, system, popen and the exec calls with cold arguments").

**A block `malloc` hands out is memory the kernel can write** (the defect from upstream #201; the fix is this branch's). A small block could lie on a page that was compressed or armed: the program's first store is a fault smash answers, a first write by the kernel from inside libc is `EFAULT` (glibc's `pthread_getattr_np`: `realloc`, then `sched_getaffinity`; every HotSpot JVM died "pthread_getattr_np failed with error = 14" once its heap was cold). `CompressorThread::settleAllocPage` holds a page for three ticks (two bits of the hold word, `hold::kAllocMask`: `held()` answers for it at every claim, arm and watch), makes it writable by a store in user mode **whatever its state says** (a page freed while armed is ACTIVE and `PROT_NONE` when its span is used again), and then sets a bit that vouches for the page while the hold has two ticks left (`hold::kSettled`; Phase 1 clears it, `allocHoldTick`). **Every hand-out of a small block loads its pages' hold words and settles a page that is not vouched for** (`noteHeld` and the lean `malloc`'s inline look, `noteBlockOnHeldPages` -> `blockOnHeldPage`): one load where the look at the page's state was. **Nothing of it is in the thread cache or the refill.** Upstream settles each refill's batch and scans every thread's cache each tick, which leaves a slot freed onto a compressed page and popped again (64 of 64 writes refused here, where frees go to the thread cache whatever their page) and costs every stack access an atomic and every refill a walk; ported that way first, it cost malloc(64)+free 5.7 -> 8.5 ns in every process and, once pages go cold, threadtest 145 -> 87 and larson 145 -> 91 M ops/s (commit 9c39d67). The look is off until the coordinator finds the process two ticks short of its first cold floor (`g_alloc_settle_armed`; the phases that claim or arm set it too), and **a benchmark shorter than the floor never runs it: measure with `SMASH_ALLOC_SETTLE=2`**. With the look on: the pair 6.4 ns, threadtest 122, larson 138, linux-scalability 1137 (before the port, with the old look at the state, which every process that had compressed a page was paying: 6.8 ns, 121, 118, 955; [agents/performance.md](performance.md), "The look at the hand-out"). **The hold does not start the page's cold wait again** (upstream's does: fresh pages compressed three ticks late), **and a compressed page comes back by a fault marked as the allocator's**, as before the port at the first write (quietly it was a warm page to the placement policies). A new path that hands a small block out goes through `noteBlockOnHeldPages`. **A large block** needs no look: its pages are made writable when the block they were in is freed, and a freed run is used again as it is only when every page is writable (`RunAccess`; from upstream #218). A block from a mid-size bin gets a look at its pages' states (`noteMidBlock`; `test_large_free_*`). `SMASH_ALLOC_SETTLE=0` is the control (`test_malloc_kernel_write*`, `test_compression_alloc_holds*`; [agents/defect-history.md](defect-history.md)).

**SIGSEGV and SIGBUS are never blocked** (from upstream #127 for `pthread_sigmask`/`sigprocmask`; the rest is this branch's). A synchronous fault on a thread that has the signal blocked is not delivered: the kernel kills the process. A thread started with every signal blocked (jemalloc's background thread), a handler installed with a full `sa_mask`, and a handler run under the mask of `sigsuspend`/`ppoll`/`pselect`/`epoll_pwait` each died at their first touch of a compressed page. Every wrapper that takes a mask passes a copy without the two (`FaultSignalsKept`); a new one must too (`test_fault_signal_mask_*`).

**The application's own `mprotect`, discarding `madvise`, `mlock` and `mlock2` on malloc'd memory**, `mprotect` and `madvise` through `syscall()` included, bring back what is compressed in the range first (`settleArenaRange`, a hot hint): on a compressed block `mprotect(PROT_READ)` read zeros on every page, `MADV_DONTNEED` left the old contents and `mlock` failed with `ENOMEM` (`test_arena_app_calls*`). **The protection or lock is not kept afterwards**: the page is compressed again when cold and comes back read-write, and a locked page gains a blob and stays resident ([agents/syscall-compat.md](syscall-compat.md), "The application's calls on arena memory").

**Calls that put pages under a rule of the kernel's** (from upstream #141 for tracked mappings; the arena half is this branch's): `madvise` with `MADV_WIPEONFORK`, `MADV_DONTFORK` or `MADV_GUARD_INSTALL`, `ioctl(UFFDIO_REGISTER)` on a userfaultfd of the application's, and liburing's `io_uring_register_buffers*`. On a compressed block a fork child read the parent's data after `MADV_WIPEONFORK`, the application's userfaultfd saw smash's restore as a missing page (SIGBUS), and an io_uring fixed buffer that was compressed and written again went to the file with its old contents (not under soft-dirty, where the kernel never lets a pinned page look cold). Each goes through `guardRange`: a tracked mapping is restored and untracked, a page of the arena is **held** (`CompressorThread::holdRange`, `hold_`: brought back, passed over by Phase 2, refused at the claim, a bit per reason, ended by the call that takes the rule back or by the free). `MADV_POPULATE_*` brings back what is compressed and holds nothing. **Fork advice ends with the block** (`flushHoldUndo` at the free): it is the mapping's, and after `MADV_WIPEONFORK` and `free()` the next block on those pages read zeros in a fork child, compression or no compression. Not seen: a statically linked liburing, a raw `io_uring_register`; `MADV_GUARD_INSTALL` has not run here (Linux 6.13). A fork child must not free a `MADV_DONTFORK` block: the kernel has given its addresses to the child's next mappings (`test_hold_calls*`).

That audit found 21 exposed syscalls; all of them are wrapped now except `futex`, which has no libc symbol to interpose. (It was held to be the least exposed of the set, since every pthread primitive touches its futex word from userspace first. That covers the call and not the wait: see "A thread blocked on a pthread or semaphore object" and "Futex waits past the pthread functions" above.) Measured on the fixed library with the same probe: **22 of 22 raw kernel entries return EFAULT on a compressed page, and 22 of 22 libc entries recover** — `getgroups` was the one that did not, until `__getgroups_chk` was wrapped too, because `gcc -O2` rewrites `getgroups` into the fortified alias for a `malloc`'d list. `test_syscall_efault`'s phase 19 is the in-tree guard: one compression wait, then one probe per syscall on its own page, every buffer and descriptor prepared *before* the wait, since filling a buffer is a write and a write is what keeps a page out of the compressor's reach. Interposition costs ~15 ns per syscall and the retry logic ~5 ns on top (~1%), paid only by these syscalls.

## EFAULT-driven decompress-and-retry (`syscall_compat.h::retryWithDecompress`)

Every buffer-taking syscall wrapper follows the same shape: call the real syscall, on `errno == EFAULT` walk the buffer pages (one byte per page; the SIGSEGV handler decompresses), then retry. Bounded to 8 attempts with us-scale exponential backoff (1, 2, 4, ..., 128 us); the compressor tick fires at ~10 ms intervals so 8 attempts at 128 us is well inside one tick. Bounded so unmapped-pointer bugs surface as EFAULT instead of livelocking. `retryMachOnInvalidData` is the same shape but keyed on `MACH_RCV_INVALID_DATA` / `MACH_SEND_INVALID_DATA` for the mach_msg trio.

**A retry is only safe when the EFAULT means the kernel did nothing.** For a call that acts first and writes its result last (`wait4`, `accept`, a receive, `sendfile`, ...) it does not: those bounce the out-parameter through the stack instead, see "Out-parameters written after the work" below.

The PageState CAS + per-page lock are sufficient for correctness — there is no separate pin counter. The fault handler takes the same per-page lock as the compressor's `transition(ACTIVE -> COMPRESSING)`, so syscall-retry -> walk -> fault -> handler -> decompress -> retry is correct without a pin counter.

## DYLD interposition limitations (macOS) — the buffered-I/O carve-out

`__DATA,__interpose` only intercepts **cross-dylib** GOT calls. Intra-libSystem calls are invisible:
- `fread()`/`fgetc()` -> internal `read()`: NOT intercepted (same dylib)
- `getc_unlocked` is a macro (`__sgetc`) inlined into callers, calls `__srget` for refills
- C++ iostream (`std::cin`) -> `getc_unlocked` -> `__srget` -> `read()` (all intra-libSystem)
- Direct `read()` from application code: IS intercepted (cross-dylib)

For these paths the EFAULT-retry model does not help — those syscalls happen inside libc and never enter our wrapper. Two carve-outs exist:

**The first and third lines above are wrong, by upstream's measurement (#188, macOS 26.7.3; not checked here, the macOS interposers are not compiled on this branch).** A call from one of libSystem's dylibs to another goes through the caller's stubs, and dyld rewrites those too: libsystem_c's `__sread` (every refill) calls `read$NOCANCEL` in libsystem_kernel and `__swrite` (every flush) `write$NOCANCEL`, and an interposer of those names is reached. What stays invisible is a call inside one dylib (`__srefill` -> `__sread`; `getc_unlocked`'s inlined `__sgetc`). Upstream interposes the 21 non-variadic `$NOCANCEL` names with its syscall guard, which holds the buffer for the call; a macOS build of this branch would interpose `read$NOCANCEL` and `write$NOCANCEL` and hold the pages as `CallPins` does, and has neither: there a stdio call that blocks past the cold floor fails as it did on Linux before 2026-12-15, for every buffer.

1. **Buffered I/O wrappers** (`fread`/`fgets`/`fgetc`/`getc`/`fwrite`/`fflush` on both platforms): proactively `warmPages` the user buffer + the FILE's internal buffer (macOS `stream->_bf._base`, Linux `stream->_IO_buf_base`) before delegating to libc. There is no retry path because libc's internal `__read` is intra-dylib.
2. **stdio buffer warming** (`compressor_thread.h::warmStdioBuffers`, macOS-only): re-warms `stdin`/`stdout`/`stderr` FILE struct + buffer each compressor tick so the kernel never finds them protected. Without this, intra-libSystem `getc_unlocked` / `__srget` would EFAULT inside libc with no retry surface.

## Interposed functions

- macOS (`smash_heap.cpp`): `read`, `write`, `pread`, `pwrite`, `readv`, `writev`, `recv`, `send`, `recvfrom`, `sendto`, `recvmsg`, `sendmsg`, `poll`, `kevent`, `kevent64`, `mach_msg`, `mach_msg_overwrite`, `mach_msg2_internal`, plus the buffered-I/O carve-out above.
- Linux (`linux_syscall_wrappers.cpp`): everything macOS has minus the Mach trio plus `ppoll`, `select`, `pselect`, `accept`, `accept4`, `recvmmsg`, `sendmmsg`, `getsockopt`, `getsockname`, `getpeername`, `getrandom`, `epoll_wait`, `epoll_pwait`, `sched_setaffinity`, `sched_getaffinity`, `pthread_setaffinity_np`, `pthread_getaffinity_np`, plus the `stat`/`statx`, xattr, `statvfs`/`getrusage`/`prlimit64`, `getdents64`/`readlink` and `preadv`/`pwritev` families and `getcwd` (see the file for the full set).
  - Plus the fortified `__*_chk` aliases of the EFAULT-retry family (`__read_chk`, `__pread_chk`, `__pread64_chk`, `__recv_chk`, `__recvfrom_chk`, `__poll_chk`, `__ppoll_chk`, `__readlink_chk`, `__readlinkat_chk`) — see "_FORTIFY_SOURCE and the `__*_chk` aliases" below for why the plain names alone are not enough.
  - Plus the Round 6 set below: `epoll_ctl`, `ioctl`, `bind`, `setsockopt`, `sendfile`/`sendfile64`, `process_vm_readv`/`process_vm_writev`, `mincore`, `uname`, `sysinfo`, `statfs`/`statfs64`, `getrlimit`/`setrlimit`, `getgroups` (and `__getgroups_chk`), `getcpu`, `prctl`, `sigprocmask`, `pthread_sigmask`, `nanosleep`, `clock_nanosleep`, `utimensat`, `pipe`/`pipe2`, `socketpair`.
  - Plus the calls that take a path (`open`, `rename`, `unlink`, `mkdir`, `fopen`, `opendir` and the rest: "A path on a compressed page" below), and `sigsuspend`, which with `sigprocmask`, `pthread_sigmask`, `sigaction`, `ppoll`, `pselect` and `epoll_pwait` keeps SIGSEGV and SIGBUS out of every mask ("SIGSEGV and SIGBUS blocked by the application" below).
  - Plus the signal-handler installers, which are not EFAULT wrappers: `sigaction`, `__sigaction`, `signal`, `bsd_signal`, `ssignal`, `sysv_signal`, `__sysv_signal`, `sigset`. For SIGSEGV and SIGBUS they hand the application's handler to `FaultHandler::interposedSigaction`, which makes it the handler smash chains to and keeps smash's own in the kernel; every other signal goes to libc (see "An application's SIGSEGV handler displaced smash's" in [defect-history.md](defect-history.md)). All are at the base glibc version, so the base export is what callers bind.
  - The affinity four are wrapped because a thread pool keeps one `cpu_set_t` per worker on the heap. `pthread_{set,get}affinity_np` need wrappers of their own: glibc reaches the kernel through an internal `__sched_setaffinity`, so interposing `sched_setaffinity` does not cover them, and they report failure by return value rather than through `errno`, so they warm the mask up front instead of relying only on the EFAULT retry.

## Platform-specific interposition patterns

**macOS**: Do NOT use `dlsym(RTLD_NEXT)` — it returns the wrapper itself. Instead read the `.original` field from the interpose struct:
```cpp
extern "C" ssize_t smash_read(int fd, void* buf, size_t count);
SMASH_INTERPOSE(smash_read, read);
extern "C" ssize_t smash_read(int fd, void* buf, size_t count) {
    auto* vm = smash::g_smash_vm_region;
    return smash::vm::retryWithDecompress(
        [&] { return reinterpret_cast<read_fn>(smash_interpose_smash_read.original)(fd, buf, count); },
        [&] { if (vm && buf && count) smash::vm::walkPagesForFault(buf, count, vm); });
}
```

**Linux**: Use `dlsym(RTLD_NEXT)` with lazy resolution in `linux_syscall_wrappers.cpp`. For versioned glibc symbols (e.g., `epoll_wait@GLIBC_2.3.2` used by libevent), create aliased wrapper functions with `.symver` directives and export both versions in `smash_version_script.map`:
```cpp
// Wrapper for GLIBC_2.3.2 version
SMASH_VISIBLE int epoll_wait_232(...) { return epoll_wait(...); }
__asm__(".symver epoll_wait_232,epoll_wait@GLIBC_2.3.2");
```

**A wrapper only wins if it is exported at the version the caller binds.** This is not a corner case: glibc versions `sched_setaffinity@GLIBC_2.3.4`, `pthread_setaffinity_np@GLIBC_2.34` and `pthread_getaffinity_np@GLIBC_2.32`, every caller binary references those exact versions, and the base-version (`GLIBC_2.2.5`) definitions added first never ran at all — the syscalls kept returning EFAULT with the wrappers apparently in place.

The same trap applies beyond the EFAULT wrappers: alloc8 exports `pthread_create`/`pthread_exit` to wrap every thread in its init/cleanup trampoline, glibc 2.34 merged libpthread into libc and made `GLIBC_2.34` their default version, and the base-only export meant the interposer **never ran for a single application thread** on any modern glibc — measured 16 wrapped out of 200, all 16 smash's own threads, each unwrapped thread leaking a 92 KiB `ThreadCache`. Both are now aliased at `GLIBC_2.34` as well. When adding any interposed function, check both sides:

```bash
objdump -T <caller-binary> | grep <symbol>          # the version a caller asks for
nm -D --with-symbol-versions libsmash.so | grep <symbol>   # must list that version too
```

## Wrappers exported at the wrong version (swept 2026-11-05)

A reference binds `name@VERSION`, the default version the system library gave
`name` when the caller was linked, and ld.so binds it only to a definition of
that version. A wrapper exported at the base version alone is skipped and the
system's function runs, without the EFAULT handling. This was fixed one symbol
at a time (`recvmmsg`/`sendmmsg`, `aligned_alloc`, the `__*_chk` family,
`clock_nanosleep`, the 2.33 stat set) and never swept. A sweep of every
function libsmash defined against glibc 2.39 and libstdc++ found **20 still
wrong** on x86-64:

| glibc / libstdc++ default | functions |
| --- | --- |
| `GLIBC_2.3` | `getxattr`, `lgetxattr`, `fgetxattr`, `listxattr`, `llistxattr`, `flistxattr` |
| `GLIBC_2.4` | `ppoll`, `readlinkat`, `__fxstatat`, `__fxstatat64` |
| `GLIBC_2.6` | `epoll_pwait` (exported at `GLIBC_2.3.2`, which glibc never gave it) |
| `GLIBC_2.10`, `2.11`, `2.13` | `accept4`, `execvpe`, `prlimit64` |
| `GLIBC_2.15` | `posix_spawn`, `posix_spawnp` |
| `GLIBC_2.34`, `2.39` (added 2026-12-14) | `execveat`; `pidfd_spawn`, `pidfd_spawnp` |
| `GLIBC_2.25`, `2.26` | `getrandom`, `reallocarray` |
| `CXXABI_1.3.11` | the aligned nothrow `operator delete` and `delete[]` (alloc8 defines them; the version script hid them) |

On aarch64 only `getrandom` and `reallocarray` are above the `GLIBC_2.17`
baseline. Three were harmless in practice — glibc's `reallocarray` and
libstdc++'s aligned nothrow deletes reach smash's `realloc`/`free` through the
PLT (measured for `reallocarray`) — and the other 17 lost the wrapper. Each now
has an `_NN` alias with `.symver` in `linux_syscall_wrappers.cpp`, listed alone
in the version script (never the bare name at the same version: the self-jump
trap); `epoll_pwait_232` is gone.

**A version newer than the build host's glibc is not in that sweep.** glibc
2.43 added C23's `free_sized` and `free_aligned_sized` at `GLIBC_2.43`;
libsmash had them at the base version only, so a program linked against 2.43
would call glibc's, which forward to `free()` (smash's): the block is freed,
without the size. Both have `_243` aliases now (from upstream #174, 2026-12-14,
which takes them from a newer alloc8 together with `pthread_create@GLIBC_2.34`
and `reallocarray@GLIBC_2.26`; this branch has had those two as its own
aliases and keeps its alloc8 pin). `test_symbol_versions` looks the two up by
that version; CI's "Check versioned exports" step counts each export in the
built library. When a new glibc versions a function libsmash defines, the
sweep finds it only on a host that has that glibc.

`test_symbol_versions` keeps it swept: in-process, from the dynamic symbol and
version tables of every loaded object (`dl_iterate_phdr`), every function
libsmash defines — exported or hidden — that a system library exports at a
default version must be exported by libsmash at that version (174 compared:
libc and libstdc++; the vDSO is skipped, programs do not link against it).
Then 12 references this binary makes above the base version must resolve into
libsmash (`dladdr`), and the same names through `dlvsym` at libc's version.
Against the library before: 44 failures (all 20, then 12 and 12).

## _FORTIFY_SOURCE and the `__*_chk` aliases

glibc's fortify headers rewrite a call whose destination object size is known at compile time into the `__*_chk` alias: `read(fd, buf, n)` becomes `__read_chk(fd, buf, n, sizeof buf)`. The plain symbol is then never referenced, so interposing `read` alone misses the call and the kernel's EFAULT goes straight back to the application. `_FORTIFY_SOURCE` is on by default on Ubuntu, Fedora and RHEL, and any read into a fixed-size buffer qualifies — measured with plain `gcc -O2` and no sanitizer, a read/pread/recv into a `char buf[4096]` emits `__read_chk`/`__pread_chk`/`__recv_chk`, and only `-U_FORTIFY_SOURCE` brings the plain names back. It surfaced as `test_syscall_efault` failing only under UBSan, because instrumentation made the object size knowable.

Wrapped: `__read_chk`, `__pread_chk`, `__pread64_chk`, `__recv_chk`, `__recvfrom_chk`, `__poll_chk`, `__ppoll_chk`, `__readlink_chk`, `__readlinkat_chk` (the EFAULT-retry family), and since 2026-10-15 `__fgets_chk` / `__fread_chk`, which route a call that cannot overflow to the `fgets` / `fread` wrappers and their stdio retry (see "Stdio stream buffers came from smash" below). These were left out at first because their return value does not fit the `ret == -1 && errno == EFAULT` predicate and because warming on every call would sit on smash's own hot paths; the plain wrappers' stdio retry answers the first, and libsmash itself references neither symbol (`nm`), so the second does not apply. `__getcwd_chk` is still not wrapped. Note the argument-order traps: `__recv_chk` puts `buflen` **before** `flags`, and `__fread_chk` takes `ptrlen` second.

**The versions differ per architecture, and that silently disabled the whole carve-out on aarch64.** glibc versions these at GLIBC_2.4 / 2.5 / 2.16 on x86-64, and the map exported smash's wrappers at exactly those versions — but the aarch64 port starts at GLIBC_2.17, so every one of them is `__*_chk@@GLIBC_2.17` there (verified against an aarch64 libc: all ten). No export matched, so on aarch64 every fortified read into a heap buffer went straight to libc and the EFAULT decompress-and-retry never ran. Reported from an aarch64 run as `test_syscall_efault` failing with `__getgroups_chk returned -1 errno=14`; that test is simply the first to call a `__*_chk` by name, and the other nine were equally unbound. CMake now emits the bare names in the base version node when the base *is* `GLIBC_2.17`, and nowhere else — on x86-64 they must stay local, for the self-jump reason below.

`test_chk_interposition` guards it on any architecture and takes 0.02 s: taking each wrapper's address emits the same versioned reference a call would, so `dladdr` reports which library actually won. **Verified as a real discriminator** — against a stub exporting `smash_in_arena` but no wrappers (the exact shape of the aarch64 bug), all nine fail and name the cause, instead of surfacing 52 seconds later as an EFAULT with no hint about symbol versions.

**Export only the `_NN` alias, never the bare `__*_chk` name.** If libsmash defines both `__recv_chk@@GLIBC_2.4` (the wrapper) and `__recv_chk@GLIBC_2.4` (the alias), a versioned reference resolves to the exact-version match — the alias — whose body is `jmp __recv_chk@plt`, and whose GOT slot then points back at the alias. That is a jump to itself: 100% CPU, no stack growth, `rip` pinned on a two-instruction stub. With the bare name unlisted it falls under `local: *`, so the alias's internal call binds directly with no PLT, while callers still bind `__recv_chk@GLIBC_2.4` as intended.

That failure is hard to see with the usual tools, so use the right ones: `.rela.plt` looks **correct** (it names the `@@` wrapper) because the dynamic linker overrides it at load time, and gdb backtraces hide the loop because tail calls leave no frames. What identifies it is the **runtime GOT value** (`x/gx` on the slot, which held the forwarder's address) and `perf record`, which put 84% of cycles in `__recv_chk@GLIBC_2.4`.

Resolve the real `__*_chk` functions **eagerly**, in a constructor, not with a call-site `dlsym`: smash reads `/proc/self/pagemap` with `read()`, fortify turns that into `__read_chk`, and `-Bsymbolic` binds it to our own wrapper — so a first-call `dlsym` lands on the compressor's tick path. An earlier lazy version stopped the instrumented build compressing at all.

## Audit: syscalls that break on a compressed buffer (2026-09-16, Linux)

`retryWithDecompress` only helps for the syscalls smash interposes; everything
else hands the application the kernel's EFAULT. Measured with a scratch probe
(not in the tree): a 16 MiB heap block, each syscall called twice — once warm,
once with `mincore` confirming its page had left RSS — in full mode with
`SMASH_COLD_TIMEOUT_SEC=1`. **21 of 31 probes failed.**

Not exposed:
- interposed syscalls (`read`, `writev`, `fstat` controls — all recovered);
- vDSO calls such as `clock_gettime`: they run in userspace, so a compressed page faults normally and the handler decompresses it;
- libc functions that bounce through a stack buffer and copy in userspace: `gethostname`, `sigaction`'s `oldact`, `times`.

The 21 that failed, in the audit's risk order — how often the buffer is a heap
object:

| Risk | Syscalls |
| --- | --- |
| Heap buffers are idiomatic | `epoll_ctl` (event structs in heap arrays), `ioctl` (arbitrary app structs), `futex` (a `pthread_mutex_t`/`pthread_cond_t` embedded in a heap object), `bind`, `setsockopt`, `sendfile` (offset), `process_vm_readv`, `mincore` |
| Usually stack, occasionally heap | `uname`, `sysinfo`, `statfs`, `getrlimit`, `getgroups`, `getcpu`, `prctl(PR_GET_NAME)`, `sigprocmask` (oldset), `nanosleep`, `utimensat`, `pipe2`, `socketpair` |

A syscall only breaks when the application passes a *smash-managed heap*
buffer; stack and static buffers are never compressed, which is why this class
rarely surfaces. Affinity surfaced because thread pools keep their masks on the
heap.

### Round 6 (2026-09-20): all but `futex` are now wrapped

Every entry in both tiers now has a wrapper, plus `sendfile64`,
`process_vm_writev`, `statfs64`, `setrlimit`, `pthread_sigmask`,
`clock_nanosleep` and `pipe`, which are the same shape. They follow the
existing pattern exactly — `retryWith1Buf` / `retryWith2Bufs` / a hand-written
walk — and all honour `SMASH_NO_SYSCALL_WRAP=1`.

**`futex` is the one that is not wrapped, and cannot be:** glibc has no
`futex` symbol to interpose, so there is nothing for `LD_PRELOAD` to replace.
It is also the least exposed item on the list in practice — every pthread
primitive reads its futex word from userspace before it makes the syscall, and
that read faults through smash's handler and decompresses the page. Only a
program issuing a raw `syscall(SYS_futex, ...)` against a heap word it has not
touched is at risk.

Three things the wrappers had to get right that the existing ones did not:

- **An unsized buffer.** `ioctl`'s argument has no length in its signature.
  `_IOC_DIR(request) != _IOC_NONE` means the size is encoded in the request
  number (`_IOC_SIZE`); the legacy numbers (`FIONREAD`, `TIOCGWINSZ`) encode
  nothing, so the walk falls back to the single page the argument points into,
  through `walkUnsizedForFault`, which stops at the arena's commit watermark.
  **Walking past a buffer's end inside the arena is not safe**: above the
  watermark the arena is a PROT_NONE reservation, and a fault there is not one
  smash can resolve. The same reasoning makes `walkPathForFault` read a path
  string byte by byte and stop at the terminator instead of walking a fixed
  `PATH_MAX`.
- **A return value that is not `-1`/`errno`.** `clock_nanosleep` returns the
  error code directly and leaves `errno` alone, so it carries its own retry
  loop keyed on `ret == EFAULT`. `pthread_sigmask` reports the same way and
  cannot be retried usefully at all, so it warms up front, like
  `pthread_setaffinity_np`.
- **`_FORTIFY_SOURCE`, again.** `getgroups` is the one syscall in this set
  glibc fortifies, and the audit probe caught it: plain `gcc -O2` rewrote
  `getgroups(64, list)` into `__getgroups_chk(64, list, 256)` for a `malloc`'d
  list — `__builtin_object_size` knows how much of the block is left — so the
  plain wrapper never ran and the call still returned EFAULT. `__getgroups_chk`
  is now wrapped too, resolved eagerly in the constructor with the rest, and
  exported only as the `_24` alias.

**Verified as a real discriminator.** The audit probe calls each syscall twice
on two separate compressed pages: once through the raw kernel entry
(`syscall(SYS_x, ...)`, which no wrapper can see) and once through the libc
entry point. Under the fixed library: **22 of 22 raw calls return EFAULT, and
22 of 22 libc calls succeed.** `getgroups` was 21/22 until `__getgroups_chk`
was wrapped, which is how that gap was found. `test_syscall_efault`'s phase 19
is the in-tree version: one compression wait, then one probe per syscall
against its own page, each checked non-resident with `mincore` immediately
before the call. Every buffer and descriptor is prepared *before* the wait —
filling a buffer is a write, and a write is exactly what keeps a page out of
the compressor's reach, so preparing afterwards would make every probe pass
vacuously.

**Cost** (300 k iterations of `ioctl` + `uname`, which are as close to a pure
syscall loop as this gets): 419–438 ns per syscall with no preload, 453 ns
passing through (`SMASH_NO_SYSCALL_WRAP=1`) and 458–462 ns wrapped. So
interposition itself costs ~15 ns per syscall and the retry logic ~5 ns on top
— about 1% of a syscall, paid only by the syscalls listed above.

## Short transfers when a buffer is only partly accessible (fixed 2026-09-29)

The EFAULT retry (`retryWithDecompress`) only fires when the syscall returns
-1/`EFAULT`. When a buffer's first page is accessible and a later one is not —
a PROT_READ watched page for a read *into* it, a PROT_NONE compressed or
escalated page for a write *out of* it — the kernel copies up to that page
and returns a **short count**, a success the wrappers used to hand straight
back. For a regular file a short read looks like end of file. Under
`SMASH_SOFTDIRTY=0` every watched page is read-only, so this needed no
compression at all: a 2 MiB `read` into a heap buffer whose first page had
just been written returned **4096 bytes**, through every libc entry
(`test_short_io`, 10 of 10 calls short before the fix). First seen with
`SMASH_RESTORE_GRANULE_PAGES=16` forced on `test_syscall_efault` (`preadv`:
16384 of 131072).

`fileIoWith1Buf` / `fileIoWithIovec` (`syscall_compat.h`) now back `read`,
`__read_chk`, `pread`, `__pread_chk`, `__pread64_chk`, `write`, `pwrite`,
`readv`, `writev`, `preadv`, `pwritev`, `preadv2`, `pwritev2`: after a short
count whose next byte is on a smash page, and only for a regular file or block
device (`fstat`), they carry on with the remainder (offset advanced for the
positioned calls, `-1` kept for `preadv2`/`pwritev2`'s file position), each
continuation through the usual EFAULT retry, until it is complete, returns 0
(end of file) or fails (the bytes done so far are returned, `errno` as before
the continuation). Continuing on a file never blocks. Left alone: sockets and
pipes (short transfers are normal there, callers loop, stream data is not
lost; continuing would block — `test_short_io`'s pipe case, guarded by
`alarm`), and `RWF_NOWAIT` (a short count is its point).

Still open: the macOS wrappers still use `retryWith1Buf`/`retryWithIovec` for these calls (the continuation is Linux only); `pread64` / `pwrite64` / `preadv64` / `pwritev64` called by those
names are not wrapped at all (64-bit builds do not rename `pread` to them, so
most callers never use them); `fread` and the
other buffered calls go through `warmPages` as before.

## Stdio stream buffers came from smash (fixed 2026-10-15)

glibc allocates a stream's buffer in `_IO_file_doallocate`, with `malloc`, and
fills it with its own internal `read`, which never reaches smash's `read()`
wrapper. In full mode the buffer was a slab slot, often on a page the
compressor owned, and the kernel's `EFAULT` became the stream's error. Only
the wrapped readers (`fgets`, `fread`, `fgetc`, `getc`) recovered, by warming
the buffer and retrying. Measured in full mode, each in a fresh process, a
`popen` read of a child's delayed line: `getline`, `getdelim`, `fscanf`,
`getc_unlocked`, `fgets_unlocked` and `fread_unlocked` all returned nothing
with errno 14, every time.

Found through a second hole: `_FORTIFY_SOURCE` turns `fgets`/`fread` into
`__fgets_chk`/`__fread_chk` whenever the destination's size is known, and
those were not wrapped. `test_cold_arena_env`'s full-mode parent read its
children with `fgets` into a `char[512]`; built with UBSan the size became
known, the call bound `__fgets_chk`, and every child "did not report" (strace:
every `read` into the stream's buffer returned `EFAULT`). It was first put
down to root and to the warming itself; neither held: the same program built
without fortify read all three lines as root and not, and the UBSan build
failed 3 of 3 unprivileged too.

Two fixes:
- **The buffer no longer comes from smash.** `StdioBufferCaller`
  (`smash_heap.h`) holds `_IO_file_doallocate`'s code range, resolved at
  startup with `dladdr1(RTLD_DL_SYMENT)`; `callsiteArena()` maps a call site in
  it to `kStdioArena` (memoized like any arena, so the range is checked once
  per call site and thread), and `malloc` hands those requests to the system
  allocator, as does the large path for a block-size buffer above 16 KiB (any
  mode). `free()` already returns pointers smash does not own there. Every
  reader then works, wrapped or not (`test_stdio_buffer`: 7 of 7, each stream's
  buffer outside the arena). A first version checked the range on `malloc`'s
  fast path for every request of 512 bytes or more; it cost 6-7% of 8-thread
  1 KiB malloc/free throughput and was replaced.
- **`__fgets_chk` and `__fread_chk` are wrapped** (`GLIBC_2.4` / `GLIBC_2.7`,
  or the base `GLIBC_2.17` on aarch64). A call that cannot trip glibc's
  overflow check (`n <= buflen`; `size * n` neither overflowing nor above
  `buflen`) is exactly the plain call and takes the plain wrapper's warm and
  retry; one that could goes to glibc's own, which aborts as before. They
  still matter with the buffer fixed: a buffer the program hands to
  `setvbuf` is still smash memory, and `fread` of more than the stream's
  buffer from a regular file reads straight into the caller's (on a pipe glibc
  only ever filled its own buffer). `test_stdio_chk` covers both; glibc's own
  `__fread_chk` returned 0, errno 14, into a compressed large block.

The first version of the routing exposed an older bug. smash's own versioned
`operator new` aliases (`_Znwm@GLIBCXX_3.4` and the rest, the symbols
libstdc++-linked code binds) never stored their caller in
`alloc8_caller_ra`, so they routed by whatever the previous allocation left
there. Before, that only put C++ blocks in an unrelated call site's arena;
with the routing, a `new` that followed glibc's stdio buffer allocation went
to the system allocator too: `test_vm_exhaustion` (which reads a `/proc`
file with `fscanf` first) got 384 of 384 4 MiB blocks outside the arena.
The aliases now store their caller; `test_stdio_buffer` checks that a 4 MiB
`new[]` right after a stream's buffer lands in the arena (0 of 7 without the
store).

Still not wrapped: `__fgets_unlocked_chk`, `__fread_unlocked_chk`,
`__fgetws_chk` and the plain `*_unlocked` readers. With the buffer out of
smash they lose data only in the two cases above (a `setvbuf` buffer, a direct
read into a compressed caller buffer).

## Datagram receives lost a datagram on a fault (fixed 2026-09-29)

On a message socket (UDP, AF_UNIX `SOCK_DGRAM` / `SOCK_SEQPACKET`, raw) the
kernel dequeues the datagram before copying it out and **frees it** when the
copy faults, returning `EFAULT` — whether the first page or a later one
faulted (no short count here). The EFAULT retry then received the *next*
datagram: the first was lost, silently, and a receive expecting exactly one
blocked forever. Under `SMASH_SOFTDIRTY=0` any receive into a watched heap
page did it (`test_dgram_recv`: `recv`, `recvfrom`, `recvmsg`, `read`,
`readv`, `__recv_chk` on UDP, AF_UNIX dgram and seqpacket, all returned
datagram 2; the raw `recvfrom` proves the kernel drops it).

Pre-touching the buffer is not enough: a blocking receive can wait longer
than a compressor tick and Phase 3 re-arms the pages meanwhile. When a data
buffer is on a smash page and `SO_TYPE` says the socket carries messages
(one `getsockopt` per such call), the wrappers (`peekedRecv`,
`syscall_compat.h`) issue the receive with `MSG_PEEK` first — same blocking,
timeout and signal behaviour, and the datagram stays queued, so the EFAULT
retry is safe — then the real receive at once, into a buffer the kernel just
wrote, not retried (an EFAULT there means the kernel dropped it; retrying
would pass the next datagram off as this one). The peek asks for no address
and no control data: a peeked `SCM_RIGHTS` message must not install
descriptors (mutation peeking with the caller's `msghdr`: the real receive got
no descriptor). Address and control buffers are made writable just before the
real call by `touchRangeWritable`, which touches only bytes inside the range —
`warmPages` touches each page's first byte, which can belong to a neighbouring
object. A caller's own `MSG_PEEK`, and `MSG_ERRQUEUE`, keep the plain retry.
Cost: a second receive syscall and copy per datagram, only into smash memory.

`recvmmsg` / `sendmmsg` **never ran**: glibc versions them at `GLIBC_2.12` /
`GLIBC_2.14` on x86-64 and callers bind those, while smash exported them at the
base version only (a `recvmmsg` into a watched buffer returned `EFAULT`). They
now have `_212`/`_214` aliases in their own nodes (`SMASH_GLIBC_212_214_NODES`,
x86-64 only; aarch64's base `GLIBC_2.17` is what callers bind);
`test_dgram_recv` checks both resolve to libsmash with `dlvsym`. `recvmmsg`
cannot peek (a peek covers one datagram): its buffers are touched first, so a
wait that outlasts a tick can still lose one. Also not covered: `SO_PEEK_OFF`
sockets (a peek advances their peek offset).

## Out-parameters written after the work (fixed 2026-11-05)

`retryWithDecompress` assumed an `EFAULT` means the kernel did nothing. Many
calls act first and write their result last, and when that last write hits a
watched or compressed page the kernel returns `EFAULT` with the work done; the
retry did it again. Measured on Linux 6.8 with a raw probe, each out-parameter
on a page the kernel can read but not write (what a watched page is to it):

| Call | Done before the faulting write | What the retry did |
| --- | --- | --- |
| `wait4`, `waitid` | child reaped | status lost; reaped another child or `ECHILD` |
| `accept`, `accept4` | connection dequeued; the kernel closes it on the fault | took the next connection, or blocked |
| `recvfrom`, `recvmsg` (address, `msg_flags`, `msg_controllen`) | data consumed | consumed the next chunk / datagram, up to 9 times |
| `sendfile` (offset) | data transferred | sent it again from the old offset |
| `sendmmsg` (`msg_len`) | datagram sent | sent it again, 9 datagrams in all |
| `rt_sigprocmask`, `prlimit64` (old value) | new mask / limit applied | reported the new one as the old |
| `nanosleep`, `clock_nanosleep` (`rem`) | interrupted by a signal | `EFAULT` instead of `EINTR`, then slept the whole request again |
| `read` on an `eventfd` | counter consumed | not fixed, see below |

A control buffer the kernel cannot write is not even an `EFAULT`: the message
arrives with `MSG_CTRUNC` and an `SCM_RIGHTS` descriptor is closed.
`syscall_efault_test` had waitid/wait4 phases, removed as "an internally
inconsistent kernel response" — waitid not seeing a child `kill(pid, 0)` had
seen. It was this.

Touching the out-parameter first does not fix it: a blocking call
(`accept`, `wait4`, a receive) can outlast the cold timeout. When an
out-parameter is on a smash page, the wrapper passes the kernel a **stack
copy** and copies the result out in user space afterwards, where a watched or
compressed page faults through the handler like any other store
(`syscall_compat.h`): `withOut` for a fixed-size one (seeded from the
caller's object, so bytes the kernel does not write keep their value — glibc
asks for 8 of a `sigset_t`'s 128), `withAddrOut` for a socket address (the
kernel's `move_addr_to_user`: at most the caller's length copied, the full
length reported), `recvmsgOut` for a `msghdr` (name, `msg_namelen` only when
`msg_name` is set, `msg_flags`, `msg_controllen`, and the control data up to
`kCtlBounce` = 1 KiB, seeded because the kernel skips cmsg padding). Each copy
is written back only when the kernel would have written it: `waitid`'s six
`siginfo_t` fields on every return, `wait4`'s status only for a reaped child,
`sendfile`'s offset whatever the result, `rem` always (an
`nanosleep(&ts, &ts)` loop reads it back). `sendmmsg` sends a vector on a smash
page from stack copies, 32 entries at a time, capped at `UIO_MAXIOV` like the
kernel, and stops at the first short chunk. An out-parameter **not** on a
smash page goes to the kernel as it is and is not retried: its `EFAULT` is the
caller's own. glibc's `waitpid`, `wait` and `wait3` call an internal `wait4`
that never reaches the wrapper, so they are wrapped too.

`ioctl`'s argument cannot be bounced (its real size and layout are the
driver's), so it is made writable **before** the call: a driver that acts and
then copies out (DRM's create ioctls, `USBDEVFS_REAPURB`) is safe unless the
call blocks past the cold timeout. Measured with `strace` on a watched page:
`FIONREAD` took two `ioctl` syscalls before (`EFAULT`, retry) and takes one.

`test_syscall_side_effect` is the guard (tests.md). Against the library before
the fix, 19 of its 20 cases failed with exactly the symptoms in the table.

**Still exposed:**
- `read` on a descriptor that consumes what it returns — `eventfd`, `timerfd`,
  `signalfd`, `inotify`, a tty (`tty_read` copies through a 64-byte kernel
  buffer and drops it on a faulting copy). Here the out-parameter is the data
  buffer, which cannot be bounced in general, and the retry then blocks
  (or `EAGAIN`) with the value gone.
- `recvmmsg` (buffers touched first).
- A large `recvmsg` control buffer (> 1 KiB, touched first).

Closing these needs the compressor to leave alone a page a thread is blocked
in a syscall on — a pin — not anything a wrapper can do on its own.


## getcwd(NULL, size) ignored size (fixed 2026-11-05)

For `buf == NULL` the `getcwd` wrapper has the kernel write into a stack
buffer (glibc's own buffer would be a fresh `malloc`, possibly a watched smash
page) and copies the path out. It returned `strdup(path)` whatever `size` was,
in every process, smash memory involved or not. glibc's contract: `size` 0 is
a buffer as large as needed, any other `size` a buffer of `size` bytes, and a
path that does not fit is `ERANGE`. So `getcwd(NULL, PATH_MAX)` followed by
`strcat` overflowed the heap under smash only, and `getcwd(NULL, 1)` returned
a buffer instead of failing. The stack buffer is `PATH_MAX` bytes, so a working
directory longer than that failed with `ERANGE`, where glibc's
`getcwd(NULL, 0)` walks the tree and returns it (4445 bytes in
`getcwd_test`). Fixed: `size` 0 is `strdup`, a larger `size` a `malloc(size)`
or `ERANGE`, and a path longer than `PATH_MAX` is left to glibc's own
`getcwd(NULL, size)`, whose buffer can again be a watched page (the one case
still exposed to an `EFAULT`). `test_getcwd_{full,large_only}`; the library
before failed 6 checks in each, and glibc alone passes them all.

## SIGSEGV and SIGBUS blocked by the application (fixed 2026-12-10, from upstream #127)

A synchronous fault on a thread that has the signal blocked is not delivered:
the kernel puts the action back to `SIG_DFL` and kills the process. smash
restores a compressed page from its SIGSEGV handler (SIGBUS on macOS), so a
thread that blocks the signal dies at its first touch of a compressed page,
with no message. Three ordinary ways to get there, each measured on a 2 MiB
`malloc`'d block that had been compressed (exit by signal 11 every time):

- a thread started while its creator had every signal blocked, which the new
  thread inherits (how jemalloc starts its background thread, and what a
  library does that wants signals handled on another thread);
- a handler installed with `sigfillset(&sa.sa_mask)`, touching the block;
- a handler that runs while `sigsuspend`, `ppoll`, `pselect` or `epoll_pwait`
  has a mask in force that blocks everything but the handler's own signal.

Upstream #127 found the first (jemalloc under `SMASH_TRACK_EXTERNAL`) and
takes the two signals out of the set in `pthread_sigmask` and `sigprocmask`.
This branch does that (`FaultSignalsKept`) and also for the others: the
`sa_mask` of every `sigaction` (`sigactionKeepingFaultSignals`; the
application's own SIGSEGV/SIGBUS handler keeps its mask, since smash runs it),
and the temporary masks of `sigsuspend` (a new wrapper), `ppoll`,
`__ppoll_chk`, `pselect` and `epoll_pwait`. The macOS interposers for
`pthread_sigmask` and `sigprocmask` are upstream's and are not compiled here.

What an application can observe: a SIGSEGV or SIGBUS sent with `kill()` is
not held pending while it thinks the signal blocked, and the mask it reads
back lacks the two. Blocking a synchronous fault never postponed it.

Not covered: a mask set by a raw `rt_sigprocmask`, `pthread_attr_setsigmask_np`
(glibc 2.32; the new thread starts with the attribute's mask), `epoll_pwait2`
and `signalfd`-style designs that block the two on every thread and expect to
read them from a descriptor. `test_fault_signal_mask_*`.

## A path on a compressed page (fixed 2026-12-10, from upstream #127)

The kernel copies a path string itself (`getname`), so a path on a compressed
or watched page fails the call with `EFAULT`, and no wrapper covered it: the
`stat` family retried for its `struct stat`, not for the name. A file name
kept in a heap string for longer than the cold timeout is the ordinary case
(a log or dump file that is opened, renamed or removed now and then; upstream
found it as a database's failed `rename()` of its dump). Measured here on
paths inside a compressed block: 59 of 63 calls failed with errno 14, the
others being `statfs`, `statfs64` and `utimensat`, whose retries read the
path already, and `bind`, which retried for its address.

`vm::retryPath` makes the call, and on `EFAULT` reads each path up to its
terminator (`vm::warmString`, which stops at the commit watermark like
`walkUnsizedForFault`) and makes the call once more. That is safe because the
kernel copies every path of a call before it acts on any (both names of
`rename`, `link` and `symlink`), and costs nothing until a call fails.
**Upstream warms every path before every call**: a `strlen`-like read per
`open`, and each of its wrappers is a raw `*at` system call in place of
libc's function (no cancellation point, no `O_LARGEFILE` from `open64`).
Here libc's own function is what runs.

Wrapped for it: `open`, `open64`, `openat`, `openat64`, the fortified
`__open_2`, `__open64_2`, `__openat_2`, `__openat64_2` (what `-O2
-D_FORTIFY_SOURCE=2` makes of an `open` whose flags are not a constant),
`creat`, `creat64`, `rename`, `renameat`, `renameat2`, `unlink`, `unlinkat`,
`rmdir`, `remove`, `mkdir`, `mkdirat`, `access`, `faccessat`, `chdir`,
`truncate`, `truncate64`, `link`, `linkat`, `symlink`, `symlinkat`, `chmod`,
`fchmodat`, `chown`, `lchown`, `fchownat`, `fopen`, `fopen64`, `opendir`
(glibc reads the name's first byte itself, so only a name that goes on into a
second page failed), and `freopen`/`freopen64`, which read the path first:
they close the stream before they open the file, so the call cannot be made
twice. The existing `stat`, `lstat`, `fstatat`, `statx`, `__xstat` family,
`readlink`, `readlinkat`, `statvfs`, `getxattr`, `lgetxattr` (the attribute's
name too), `listxattr` and `llistxattr` wrappers gained the same retry.
x86-64 glibc versions the `*at` calls at `GLIBC_2.4`, the `__open*_2` four at
`2.7` and `renameat2` at `2.28`: each has its alias there
(`test_symbol_versions`).

Two things that follow from `open` being a function of libsmash now:

- smash's own `open("/proc/self/mem")` for the snapshot is a raw `openat`:
  it can run in the fault handler, and the wrapper resolves libc's function
  by `dlsym` at its first call.
- Upstream's wrappers hung every preloaded process on glibc < 2.34, where
  `dlsym` callocs and the allocation re-entered the heap being constructed
  (its fix: no lazy `dlsym` while the constructor runs). Here that window is
  the early arena's (`early::Window`, `test_early_alloc_old_dlsym*`, which
  pass with the new wrappers).

Not covered: a path passed by a raw system call, and library calls that are
not in the list and hand a caller's string to the kernel unread (`mount`,
`chroot`, `mknod`, `mkfifo`, `inotify_add_watch`, `setxattr`, `acct`,
`swapon`, `name_to_handle_at`; `execveat` is wrapped since 2026-12-14, see
"posix_spawn, system, popen and the exec calls with cold arguments").
`test_path_efault*`.

**`connect` had no wrapper**, here or upstream: a socket's path, like any
peer address, is in the `sockaddr` the kernel copies before it does anything
(`move_addr_to_kernel`), and a client that keeps its peer's address in a
per-connection heap object got `EFAULT` once the object had gone cold. It
retries like `bind` now.

## The application's calls on arena memory (fixed 2026-12-11, and what is not)

An application may call `mprotect`, `madvise` or `mlock` on memory it got
from `malloc`: a guard page at the end of a buffer or of a stack it
allocated, a table frozen read-only, a cache dropped with `MADV_DONTNEED`, a
key locked into memory. The kernel knows nothing of a compressed page: it is
an inaccessible mapping with no frame, and the contents are in smash's store.
Measured on an 8 MiB block with every page in state COMPRESSED, both malloc
modes, default configuration:

| Call | Before | Why |
|---|---|---|
| `mprotect(PROT_READ)`, then read | zeros on 2048 of 2048 pages | readable now, so no fault and no restore |
| `mprotect(PROT_READ\|PROT_WRITE)`, then read | zeros on 2048 of 2048 | the same |
| `madvise(MADV_DONTNEED)`, then read | the old contents on 2048 of 2048 | nothing to drop; the access faults and the blob is restored |
| `mlock`, `mlock2` | `ENOMEM` | the page cannot be faulted in |

None of it needs `SMASH_TRACK_EXTERNAL`; that option's wrappers looked at
external mappings only (as upstream's do).

**The fix.** The wrappers of `mprotect`, of a discarding `madvise`
(`ext::discardAdvice`), of `mlock` and of `mlock2` bring back what is
compressed in the part of the range that lies in the arena, before the
system call (`settleArenaRange` in `linux_syscall_wrappers.cpp`, through
`g_smash_arena_settle` to `CompressorThread::hintRange`). It is a hot hint:
restored on the caller's thread, not counted as a fault, a shadow page's blob
dropped, and the page marked so that no worker claims it before its next
scan. A range outside the arena costs two compares. `test_arena_app_calls`
and `_large_only` ([tests.md](tests.md)).

**Through `syscall()` as well (fixed 2026-12-22, from upstream #202).**
`syscall()` is libsmash's own function and passed these numbers straight to
the kernel, so `syscall(SYS_mprotect, ...)` and `syscall(SYS_madvise, ...,
MADV_DONTNEED)` still did what the table says, on 2048 of 2048 pages, both
modes, nothing switched on. `SYS_mmap`, `SYS_munmap`, `SYS_mremap`,
`SYS_madvise` and `SYS_mprotect` are now the wrappers' (`wrappedMapCall`).
smash's own calls of the five are made with `mapSyscall()`
(`src/util/raw_syscall.h`), never `syscall()`: inside libsmash that name is
the exported function, and the wrapper's own call would come back to the
wrapper. Upstream tells its own calls by their return address, which a call
in tail position does not have. On a thread of smash's `syscall()` goes
straight to the kernel (`test_smash_thread_alloc_*`). `syscall(SYS_mlock)`, `SYS_mlock2` and
`SYS_mlockall` are not among them, and a system call made by an instruction
of the program's own is seen by nobody (`test_arena_app_calls_syscall*`).

**Not fixed: the pages stay smash's.** smash keeps no record that the
application protected or locked a page, and treats it as any page from the
next tick on. Measured on the fixed library (three 8 MiB blocks, cold
timeout 1 s, both modes):

- A block made **read-only** was compressed again within 8 s (2048 of 2048
  pages), and a write to it then succeeded on all 2048: a restore makes the
  page read-write.
- A block made **`PROT_NONE`** likewise, and a read succeeded on all 2048.
  It does not take the compressor: read straight after the `mprotect`, 2048
  of 2048 pages were readable (without smash all 2048 fault to the
  application's handler), because smash's handler makes an ACTIVE page of
  the arena that faults accessible (the batched re-protection of Phase 3 is
  why it does). **A guard page inside malloc'd memory does not guard.**
- A **locked** block was compressed (2048 of 2048 in state COMPRESSED) with
  all 2048 pages still resident: the kernel refuses to drop a locked frame,
  so the blob is extra memory and nothing is saved. The contents are right.
  What `mlock` is for is not kept: a copy of the pages is in the store, which
  is not locked, and an access takes a fault and a decompression.
- `mlockall` restores external mappings and nothing of the arena.

What it would take: a mark per page that the application owns its protection
(set by a non-read-write `mprotect` and by `mlock`, cleared by the opposite
call and at the free), which the compressor's claim, the read check's and
Phase 3's arming and the handler's ACTIVE case respect. Not done; an
application that depends on any of the four should map that memory itself
and leave `SMASH_TRACK_EXTERNAL` off, which leaves it alone entirely. (The
mark exists since the next section, `hold_`, with the claim and Phase 2
respecting it. Protections and locks do not set it: a held page is still
made accessible by the handler's ACTIVE case.)

## Calls that put pages under a rule of the kernel's (fixed 2026-12-11)

Upstream #141 found these for external mappings and untracks the mapping at
each. Each was run here first, on a 4 MiB block with every page in state
COMPRESSED, and **the result is the same for malloc'd memory and for a
tracked mapping**, in both malloc modes; malloc'd memory needs no option to
get there.

| Call | Before |
|---|---|
| `madvise(MADV_WIPEONFORK)`, then `fork` | the child read the parent's data on every page: the page has no frame for the kernel to wipe, and the child's fault restores the blob it inherited |
| `madvise(MADV_POPULATE_WRITE)` | `EINVAL` |
| `ioctl(UFFDIO_REGISTER)` on a userfaultfd of the application's (missing mode), then a read | SIGBUS at the first touch (with `UFFD_FEATURE_SIGBUS`; without it the thread waits for the application's handler): smash's restore writes a page that is missing as far as that userfaultfd knows |
| io_uring: `IORING_REGISTER_BUFFERS`, the buffer goes cold and is compressed, the application writes it again, `IORING_OP_WRITE_FIXED` | the file held the contents from the time of registration, all 4 MiB. Under `SMASH_SOFTDIRTY=0`, `SMASH_WRITE_TRACK=uffd` and `none`; under soft-dirty the buffer was never compressed (0 of 1024 pages in 40 s), because `clear_refs` does not clear the soft-dirty bit of a pinned page |
| the same registration of a buffer that is compressed already | `EFAULT` |
| `madvise(MADV_DONTFORK)` | no failure found (child and parent, pages compressed or resident at the fork, four trackers). What the hold is for is the child: the kernel gives the address space the child did not inherit to whatever the child maps next (seen: a compressor thread's stack, in the middle of the arena), and to the child's smash those addresses are still pages of the block |

And two that have nothing to do with compression, **in every run of this
branch until now**: fork advice is the mapping's, and the arena's mapping
outlives the block. After `MADV_WIPEONFORK` and `free()`, the next block
`malloc()` put on those pages read zeros in a fork child; after
`MADV_DONTFORK` and `free()`, the child died at its first touch of the next
block (smash's handler waits 2 s for a page it cannot make accessible, then
aborts). glibc unmaps a block of that size at `free()`, which takes the
advice with it.

**The fix** (`guardRange` in `linux_syscall_wrappers.cpp`). The part of the
range in a tracked mapping is restored and untracked, as upstream does it
([external-tracking.md](external-tracking.md)). The part in the arena cannot
be untracked, so it is **held** (`CompressorThread::holdRange`, a byte per
page, `hold_`, zero pages nobody reads until the first hold):

- what is compressed comes back as a hot hint brings it back (on the
  caller's thread, not a fault, nothing counted);
- Phase 2 passes a held page over before it arms or watches anything, and
  `compressPage` refuses one after its claim, by the hot mark's protocol
  (the mark, a full barrier, the states on the holding side; the state, a
  full barrier, the mark in the claim), so a page chosen before the hold is
  not compressed after it either; a THP unit with a held page stays as it is;
- a bit for each reason (`hold::kPin`, `kWipeOnFork`, `kDontFork`, `kGuard`,
  `kUffd`), so the call that takes one rule back (`MADV_KEEPONFORK`,
  `MADV_DOFORK`, `MADV_GUARD_REMOVE`, `UFFDIO_UNREGISTER`) ends that hold
  and leaves the others. An io_uring pin lasts until the page is freed:
  liburing's unregister names no range;
- a call the kernel refuses holds nothing (an older kernel's `EINVAL` for
  the advice; `EBUSY` for the registration, below);
- **the hold ends when the page is freed** (`dropHold` in
  `releaseCompressedPages`, both of its paths), and fork advice is taken
  back for the run there (`MADV_DOFORK`, `MADV_KEEPONFORK`,
  `MADV_GUARD_REMOVE`; `flushHoldUndo`), which is the fix for the two
  defects above;
- unlike a hint, the mark is not taken by a scan or by the kill switch's
  drain.

`MADV_POPULATE_*` holds nothing: what is compressed in the range comes back
first, and the pages stay smash's (a tracked mapping is detached and
registered again after the call).

`test_hold_calls*` ([tests.md](tests.md)); `smash_hold_info` counts the held
pages.

**Not covered.**

- **Only liburing's exported `io_uring_register_buffers`,
  `io_uring_register_buffers_tags` and `io_uring_register_buffers_update_tag`
  are seen**, and only where liburing is a shared library. A statically
  linked liburing and a raw `io_uring_register` system call register their
  buffers unseen, and then the table's fourth row stands under every tracker
  but soft-dirty. Not run against the real liburing either (it is not
  installed here): the test's library has liburing's names and symbol
  versions and makes the same system call.
- Other pins (RDMA, VFIO, vmsplice with `SPLICE_F_GIFT`, long `O_DIRECT`
  I/O) are not seen as such. A library that calls `MADV_DONTFORK` on what
  it pins (libibverbs, for fork safety) holds the pages by that call.
- Under `SMASH_WRITE_TRACK=uffd` smash's own userfaultfd has the arena, and
  the kernel lets a mapping answer to one: the application's
  `UFFDIO_REGISTER` of malloc'd memory fails with `EBUSY`
  (`test_hold_calls_appuffd_refused` checks that nothing stays held).
- `MADV_GUARD_INSTALL` is Linux 6.13 and **has not run here** (6.8: the
  call fails and the test checks that nothing is held). On a kernel that
  has it the pages are held, but a touch of a guard in malloc'd memory will
  not reach the application's handler: smash's makes an ACTIVE page of the
  arena accessible and retries, which a guard does not yield to (expected:
  the 2 s wait and the abort described above; in a tracked mapping the
  fault is the application's, the mapping being untracked).
- **A fork child must not free a `MADV_DONTFORK` block** (nor with glibc,
  whose `munmap` would take whatever the child has mapped there since). The
  child's smash leaves the addresses alone while the block is live; a
  `free()` in the child releases them like any run, and the `madvise` that
  drops a freed run's pages then drops the pages of whatever is mapped
  there. Mapping the run again at the free was tried and taken out: it
  mapped over a thread's stack.
- A held page's block that `realloc` moves: the new block is not held, and
  advice does not move with it (with glibc's `mremap` it does).
- A fork child's compressor starts with the child's first new thread, as
  before; until then nothing in the child is compressed, held or not.

## A thread blocked on a pthread or semaphore object (fixed 2026-12-11, from upstream #146)

A futex wait that is interrupted is started again **by the kernel**: after a
handled signal with `SA_RESTART`, after a group stop (`SIGSTOP`/`SIGCONT`,
the freezer), after a ptrace attach or detach (`gdb -p`, `strace -p`). The
restart reads the futex word again, in kernel mode, with none of the
thread's instructions running. On a page smash has made `PROT_NONE` in the
meantime that read fails, no signal is raised for the handler to answer, the
`futex` call returns `EFAULT`, and glibc treats that as fatal: "The futex
facility returned an unexpected error code", abort. Upstream met it in
Valkey's idle bio threads.

Measured on this branch before the fix (`futex_wait_test <kind>`, one waiter
on a page of a 2 MiB block that goes cold, glibc 2.39, both modes):

| wait | dies at |
|---|---|
| `pthread_cond_wait`, `pthread_mutex_lock` (also a priority-inheritance one), `pthread_rwlock_rdlock`/`wrlock`, `pthread_barrier_wait`, `sem_wait` | the first handled signal |
| their `timed` and `clock` forms (10) | the first group stop. A handled signal returns these to glibc (`ERESTART_RESTARTBLOCK` becomes `EINTR`), which reads the word itself in user mode and so brings the page back; a stop restarts them through `restart_syscall` |

All 17 abort. Upstream's own test passes on a library without the fix: it
keeps each waiter's `pthread_t` in the waiter's struct and reads it to send
the signal, and that read restores the page just before the kernel needs it.

**The fix.** Each of these functions is wrapped (`linux_syscall_wrappers.cpp`,
"Blocking waits") and holds a `waitpin::Guard` (`src/wait_pin.h`) for the
length of the wait, which pins the one or two pages under the object, and
for a condition wait the mutex's too (the wait ends by sleeping on the
mutex). A lock is tried first (`__pthread_mutex_trylock`, ...; the timed
forms too), so a lock that is free pins nothing.

**The pin** (`CompressorThread::pinWaitPage`) is a hold that is counted: the
hold word of a page (`hold_`, from the port of #141) has the reason bits in
its low byte, the number of waiters above them and the fork generation the
count belongs to on top. `compressPage`, Phase 2 and a THP unit refuse a held
page already. What a waiter needs beyond that is that **nothing protects the
page while it is ACTIVE**, so the protocol of the hot hint is applied to
every such path: the waiter stores its count, then a full barrier, then
reads the state; the compressor changes the state (every way out of ACTIVE
is a CAS), then a full barrier, then reads the count:

- `armReadBatch` (the read check's `PROT_NONE`): gives the page back;
- `flushPhase3Run` (`PROT_READ`, where there is no soft-dirty bit): gives it
  back, and looks once more after its `mprotect`, which is made with no page
  lock held;
- `escalateToDeepMonitoring`, `escalateBatch`: under the page's lock;
- the reclaim phase: a held page in shadow is left to its holder, and the
  look-ahead, which arms pages without their locks, makes a pinned page
  writable again if it has left shadow meanwhile; the same for the batched
  `PROT_READ` of the pages a worker has just put into shadow
  (`flushShadowReadable`).

A waiter that finds its page not ACTIVE (`pinSettle`) waits for the page's
lock, brings a compressed page back quietly (as a hot hint: this is no fault
back) and writes to the page (an atomic add of zero), which takes any
protection through the fault handler. A page seen ACTIVE needs nothing more:
what protection may be left on it from before, the waiter's own look at the
futex word removes, in user mode, and every wait begins with one.

The page is kept **writable**, not only readable: for a priority-inheritance
mutex the kernel writes the word, and on a `PROT_READ` page that fails the
same way.

**Upstream's model of its pins, and what it says about these** (2026-12-14,
from upstream #176, which model-checked its own pin protocol and found
three gaps in its code):

- *The non-deferred `compressPage` lets the page's lock go around its
  snapshot's `mprotect`.* The same here, and the same gap: a pin taken there
  finds the page COMPRESSING and the lock free, so its settle waits for
  nothing, and the look at the hold had been made at the claim. With
  `SMASH_DEFERRED_RECLAIM=0` and `SMASH_READ_CHECK=0` under soft-dirty the
  pinned page was compressed and stayed inaccessible for as long as the
  pin. **Fixed**: the compression looks at the hold again when it has the
  lock back. (With the read check on, or where Phase 3 watches, the page is
  not writable in that gap: the pin's own touch faults, the handler finds
  the lock free and makes the page ACTIVE, and the compression gives up on
  the changed state. So the default was not exposed.) Upstream moves the
  `mprotect` under the lock instead. `test_compression_wait_pins_gap`.
- *A page pinned and not touched* (a settle that fails leaves it
  protected): not here, `pinSettle` ends with a write to the page, and the
  spawn wrappers touch every page they hold.
- *A protection made with no page lock held, repaired afterwards.* **Open
  here.** The batched paths above (`flushPhase3Run`, the reclaim phase's
  look-ahead, `flushShadowReadable`, the batched `PROT_NONE` of the
  non-deferred mode) protect a run with one `mprotect` and no page lock,
  and then take a pinned page back. A pin taken after the path's look at
  the hold and before its `mprotect` is repaired by that second look, but
  between the `mprotect` and the repair the pinned page is protected, for
  the microseconds the repair takes to reach it. A kernel access to the
  page inside that window (the wait's own entry, or a restart) fails as
  before the pins. Upstream closes its own by making every such `mprotect`
  under the page's lock, one page at a time; the batches here are what
  makes arming and reclaiming cheap (one system call per run). Closing it
  without the locks needs the pinner to wait for a batch in flight (a
  published range per worker, looked at by `pinSettle` and by a pin that
  finds its page ACTIVE while a batch is in flight). Not done.

Differences from upstream: its pin is a separate count taken under the
page's lock and checked under it. Here it is the hold, and lock-free on the
common path (the two measured the same). Its wrappers return `EAGAIN` from a
wait whose C library function cannot be found; here that is fatal with a
message (a lock reported taken, or a wait reported over, is worse), and the
functions are found in libc by version, never through `RTLD_NEXT` first.
At their first use, as upstream's: looked up at library load, the thirteen
cost every process 0.3-0.4 ms of its start (a program that does nothing:
5.65 -> 6.04 ms; 5.65 with the lookup at first use, 15 runs). Tracked external pages are pinned like arena pages.

**What it costs.** The three locks every lock of a program goes through
(`pthread_mutex_lock`, `pthread_rwlock_rdlock`, `pthread_rwlock_wrlock`) now
go through a wrapper that tries first (dev box, 7 runs interleaved, object in
a malloc'd block):

| | before | after |
|---|---|---|
| mutex lock + unlock, uncontended | 4.4 ns | 5.7 ns |
| rdlock + unlock, uncontended | 5.3 ns | 6.7 ns |
| wrlock + unlock, uncontended | 5.7 ns | 6.2 ns |
| one mutex, 4 threads, empty critical section | 68.6 M pairs/s | 61-62 M |
| one mutex, 4 threads, held 1 us with 1 us between | 4.19 M pairs/s | 4.19-4.35 M |
| condition variable ping-pong, 2 threads | 14.9 us | 15.0-15.2 us |

The 10 % on the mutex that is fought over is the try (a second exchange on
the lock word's cache line), not the pin: with `SMASH_WAIT_PIN=0` it is the
same 62 M. Upstream's wrapper has the same shape.

The wrappers stay with upstream #148's scan of blocked threads in place (the
next section): the scan finds a waiter at the next tick, a wrapper before
the wait begins. Sending a lock that is not on a page of smash's straight to
glibc, with no try, was measured for #148 and is not done (9 runs
interleaved; "static" is a mutex in static storage, the other in a 2 MiB
block):

| | glibc | try first (as it is) | full membership test, then try | arena range and tracked-page count, then try |
|---|---|---|---|---|
| lock + unlock, arena | 4.7 ns | 5.7 | 6.2 | 6.2 |
| lock + unlock, static | 4.6 ns | 5.7 | 8.0 | 5.3 |
| 4 threads, arena | 70 M pairs/s | 61.5 | 56.4 | 56.6 |
| 4 threads, static | 70 M | 64-65 | 40.8 | 60.9 |
| 2 threads, static | 62 M | 61.8 | 36.4 | 54.1 |

The full test (`VmRegion::contains`) probes the external table for an
address outside the arena, once for each end of the object. The cheap one
gains 0.4 ns where the lock is not smash's and loses as much where it is,
and the hammered mutex is slower either way.

`SMASH_WAIT_PIN=0` switches the pins off (the wrappers stay). Read once, when
the heap starts.

**Not covered by the wrappers** (the next section is about these): a futex
wait that goes through none of these functions: a raw `syscall(SYS_futex)`
(Rust's `std`, C++20 `std::atomic::wait`, abseil, folly), glibc's own
internal locks (a `FILE`'s), C11 `mtx_lock`/`cnd_wait`, `pthread_join`,
`pthread_once`. And a robust mutex whose owner dies while the page is
inaccessible. In a fork
child the parent's counts mean nothing (the generation): the child's own
waiters pin as they go. A wait that is left by `longjmp` out of a signal
handler keeps its pin (the page is not compressed again; nothing fails); a
cancelled wait gives it back (the guard's destructor runs in the unwind).

Not run here: under `idle`/`yt` (root), and with `SMASH_THP_UNIT` (a unit
with a pinned page is refused whole, by the claim).

## Futex waits past the pthread functions (fixed 2026-12-11, from upstream #148)

Measured on this branch before the fix, the same test, one waiter per kind
on a page that goes cold:

| wait | what happens |
|---|---|
| `syscall(SYS_futex, FUTEX_WAIT)`, untimed and timed; `syscall(SYS_futex_waitv)` | the call returns `EFAULT` |
| `std::atomic<int>::wait` (libstdc++) | terminates: `std::system_error` |
| a futex call made inline (`syscall` instruction, no libc function) | `EFAULT` |
| `flockfile` on a stream another thread holds (glibc's own lock, inline) | abort: "The futex facility returned an unexpected error code" |
| a robust mutex whose holder exits | the next `pthread_mutex_timedlock` returns `ETIMEDOUT`, never `EOWNERDEAD`: the kernel could not write the word when the holder died, and gave up |

Two mechanisms, both on the pin of the section before.

**`syscall()` is libsmash's** (x86-64 and aarch64; `linux_syscall_wrappers.cpp`,
"syscall(): futex waits past the pthread functions"). It makes the system
call itself, with libc's contract, and for a futex call that sleeps
(`FUTEX_WAIT`, `LOCK_PI`, `WAIT_BITSET`, `WAIT_REQUEUE_PI` with both its
words, `LOCK_PI2`) and for `futex_waitv` holds a guard over the word's page.
For `futex_waitv` the list is pinned with its words (this branch's: a
restarted call reads the list again). Exported at the base version, which
is the one libc gives it (`test_symbol_versions`). smash's own `syscall()`
calls bind to it, the fault handler's included: it looks nothing up and
touches no state for any other call number.

smash's own futex calls do not go through it (`futexRaw` in `util/park.h`:
the system call instruction). Through it, every park of a `Spinlock` or a
page lock asked whether its word was on a page of smash's, which is a probe
of the external table for an address outside the arena: the step's gate
showed larson at 129-134 M ops/s against 140 and the scalability benchmark
at 787 against 818, both back with the raw call (141.6, 817; 9 runs
interleaved). The guard's membership test also starts with the arena's
range and the count of tracked pages now (`VmRegion::mayContain`), so an
application's futex wait on a word that is not smash's costs two compares.

**A scan of blocked threads, once a tick** (`CompressorThread::scanFutexWaiters`)
for what no function of libsmash's sees. The coordinator reads
`/proc/self/task/<tid>/syscall` of every thread of the application (the call
a blocked thread is in, with its arguments) and each thread's robust list
(`get_robust_list`, `process_vm_readv`), and keeps a pin on every page under
a futex word a thread waits on and under every held robust mutex, until a
scan no longer finds it. A list entry on a compressed page cannot be read:
the page is brought back first.

Differences from upstream:

- **Before Phase 1**, not after it: this branch's Phase 1 arms the read check
  (`PROT_NONE`), so a scan after it would pin a page the tick has just
  protected and then bring it back.
- smash's own threads are passed over (`exit_guard::isSmashTid`): they wait
  on words in smash's memory.
- A pin is taken by address, so a tracked external page that was untracked
  and tracked again between two scans is not mistaken for its old slot.
- Spacing: one tick for each 2 ms a scan took (upstream: each 10 ms), never
  as long as half the cold floor.

**What the scan costs** (dev box, threads blocked in `pthread_cond_wait`):
about 10 us per thread per scan, in the kernel: 2.4 to list the thread, 5.0
to open and close its file, 0.5 to read it, 2.4 for the robust list. Process
CPU over 20 s, scan on / off: 8 threads 72 / 73 ms, 100 threads 105 / 80 ms
(a scan every tick, 1.1 ms), 1000 threads 220 / 173 ms (a scan every fifth
tick, 9.8 ms), 4000 threads 669 / 524 ms. With `SMASH_STATS_SIGNAL=1` a
line `[smash waitscan] scans= avg_us= threads= pins=` follows the stats line
(its own prefix: tests and tools take the newest `[smash stats]` line for
the main one, and `test_codec_env` failed on upstream's `[smash stats]
waitscan`).

**The scan's window.** A thread that starts its wait after a tick's scan is
not pinned before the next scan. What stands between that and a failure: a
waiter that stores to the word before it sleeps (a contended lock does), and
a holder when it takes a robust mutex, put the page a whole cold floor away
from any protection, and the scan's spacing is under half of that. A waiter
that only reads the word first (a condition wait on a counter) has until the
page reaches its floor, which may be the next tick. That is why the wrappers
stay: what goes through them has no window.

`SMASH_WAIT_SCAN=0` switches the scan off; `SMASH_WAIT_PIN=0` switches off
both.

**Not covered**: a process whose `/proc/self/task/<tid>/syscall` cannot be
read (no `/proc` in the container; a process that is not dumpable,
`prctl(PR_SET_DUMPABLE, 0)` or a set-id program, whose files there belong
to root): the scan finds nothing, silently, and the wrappers are all there
is. Not tested here. A 32-bit `int $0x80`
call on x86-64 (its number is not `SYS_futex`). More than 4096 pages waited
on at once: the rest are not pinned. `FUTEX_WAIT_REQUEUE_PI`, the PI calls
and `futex_waitv` are covered by reading the code, not by a test (the
`waitv` kind goes through `syscall()`; an inline one would be seen by the
scan alone).

## Under a system call filter (fixed 2026-12-14, from upstream #176)

A sandboxed process installs a seccomp filter and from then on has the
system calls its policy allows; for any other the kernel kills it (or
delivers SIGSYS, which is the previous step's subject: `test_seccomp_trap`).
The filter covers every thread, smash's too, and the process chooses the
moment: Firefox's processes at the start of `main`, or, forked from its fork
server, as soon as `fork()` returns. Upstream found three calls of the
library's that killed such processes, and this branch made all three
(`test_seccomp_socket_*`: 6 of 6 forms failed on the library before):

| Call | Made by | Who allows it |
|---|---|---|
| `socket()` | the compressor's first tick with something committed, probing for the `smash-idled` daemon | no policy |
| `mremap(MREMAP_FIXED)` | a restore in a fork child: the child's handler closed the parent's `/proc/self/mem`, the first restore opened the child's own, the broker refused the open, and the restore fell back to `vm::swapInPage` | no policy |
| `pwrite64` | every restore through `/proc/self/mem` | not the RDD and utility policies, which allow `read`, `write` and `lseek` |

And a process cannot ask whether it is under a filter: upstream first tried
`prctl(PR_GET_SECCOMP)`, and the utility policy kills on that.

**What the library does now.**

- **The probe for read tracking is made before the program's code runs**
  (`idledProbeEarly`): in `start()`, which is the library's constructor,
  and in the fork child's handler, inside `fork()`. A tick makes no probe.
  Upstream makes it in every fork child. Here the child makes it only where
  the parent had read tracking (the idle bitmap, or the daemon, which knows
  the parent's pid and not the child's) or had not probed yet: a parent that
  found neither has children that find neither, and their `fork()` pays
  nothing.
- **`/proc/self/mem` is opened before the program's code runs**: in `init()`
  and again in the fork child's handler (`openSelfMemFds`), four descriptors.
- **A restore writes with `lseek` and `write`** (`writeViaMem`). The two
  calls share the descriptor's offset, so a descriptor is one thread's for
  the pair (`lockSelfMem`); with four, restores on several threads do not
  wait for each other. `mremap` is what is left where `/proc/self/mem`
  cannot be opened at all, as before.

**This branch's.** Upstream locks each descriptor with a spinlock and, when
all four are taken, waits for the first. A signal handler can fault inside a
restore on its own thread (smash's handler blocks no signal), and would then
wait for the descriptor its own thread holds. The lock word here names its
holder (the page locks' token): a thread never waits for its own, takes
another, and with none left the write fails and the restore takes its
fallback. And each descriptor remembers where its offset stands
(`self_mem_off_`): the page after the last one written needs no `lseek`,
which is what a run of faults with prefetch is.

**Cost** (8-CPU dev box, a system call is 0.32 us there; 7 runs each,
interleaved; us per page restored):

| 32 MiB compressed, read back | before | `lseek` always | with the offset kept |
|---|---|---|---|
| one thread, in order (prefetch) | 6.29 | 6.69 | 6.28 |
| one thread, random order, no prefetch | 12.19 | 12.45 | 12.49 |
| eight threads, in order | 59.8 | 61.7 | 60.4 |
| eight threads, random order, no prefetch | 114.4 | 116.1 | 116.4 |

So a lone fault pays one `lseek`, 2.5 % of it here, and a scan nothing. (The
eight-thread rows are ten times the one-thread rows with or without the
change, so the four descriptors are not what eight restoring threads wait
for.)
A `fork()` of a process with 64 MiB resident: 2268 and 2280 us (the four
opens are within the noise).

**Considered and not taken**: keeping `pwrite64` until a filter is seen
being installed (`syscall(SYS_seccomp)` and `prctl(PR_SET_SECCOMP)` both go
through libc and could be interposed). It saves the `lseek` of a lone fault,
and a filter installed by an instruction of the program's own, or inherited,
is then met with `pwrite64`. Nothing here can run the policies that would
prove it.

**Not verified here.** Firefox has not been run on this branch; that its
policies allow `lseek` and `write` and nothing else of the above is
upstream's measurement on its library. No list exists of the system calls
smash's threads make after the first tick, held against a real policy: the
test's filter forbids the four calls upstream met. Among those it does not
forbid, this branch's compressor reads pages it snapshots with `pread64` on
`/proc/self/mem` (upstream's does not), and as root writes the idle bitmap
with `pwrite64`. A child whose parent tracked reads through the daemon
connects inside `fork()`, where a daemon that does not answer costs the
fork up to 2 s (it cost a tick that before); that path has not run here
(the daemon needs root).

## The program closes a descriptor of smash's, or takes its number (fixed 2026-12-14)

This branch's; upstream has the defect. Found while porting #176, which opens
more descriptors before `main`.

smash keeps descriptors open for the life of the process: `/proc/self/mem`
(every restore is written through it; four since the port of #176), the
pagemap, `clear_refs`, as root the idle bitmap, a log. Each is a number in
the program's descriptor table, and programs do two ordinary things to
numbers they did not open:

- **close them all.** A daemon closes everything above 2 when it starts:
  `closefrom(3)`, `close_range(3, ~0U, 0)`, or `close()` in a loop.
- **put their own descriptor there.** A fork child prepares the descriptors
  of the program it is about to start with `dup2(fd, 3)`, `dup2(fd, 4)`.

The number then names a file of the program's, and smash went on using it.
What a restore's write does there depends on the file: a pipe or a socket
refuses a positioned write, ext4 refuses the offset (an address is past its
16 TiB), and in both cases the restore fell back to `mremap` and nothing was
lost. A file on a tmpfs, XFS or btrfs takes the write. Measured, a program
that closes every descriptor at the start of `main`, opens a file on a
tmpfs and lets 8 MiB go cold: **8 251 089 of 8 388 608 bytes read back as
zeros, and the file is 128 TiB long with the 8 MiB in it**. The same for
`"4"` written to `clear_refs` and for a log line, into whatever took the
number.

**The fix** (`src/util/fd_guard.h`, the wrappers in
`linux_syscall_wrappers.cpp`). The process's compressor registers the
variables that hold its descriptors (`guardDescriptors`, `fdguard::track`),
and five functions of libc's are libsmash's:

| Call | on one of smash's descriptors |
|---|---|
| `close(fd)` | fails with `EBADF`, as for a number that is not open |
| `close_range(a, b, flags)`, `closefrom(a)` | close around them (`CLOSE_RANGE_CLOEXEC` passes: they all are close-on-exec) |
| `dup2(old, n)`, `dup3(old, n, flags)` | the program gets the number; smash's descriptor moves to another first (`moveAway`: the lowest free one from 512 up, else from 64, else from 3), and its variable follows |
| `syscall(SYS_close ...)`, `SYS_close_range`, `SYS_dup2`, `SYS_dup3` | the same (`syscall()` is libsmash's) |

smash's own close of one of them clears the variable first and closes with
a raw system call (`fdguard::closeOwn`): **never `close(x_fd_); x_fd_ = -1;`,
which is now refused and leaks the descriptor.** A descriptor kept in a new
member is added to `guardDescriptors()`.

**A vfork child is let through, and `/proc/self/mem` is kept at 512 and
above** (`openSelfMem`: 64 and above where the limit on descriptors is
under 512, else the number the kernel gave). A `vfork` child has the
parent's memory and a descriptor table of its own. A move there would
store, in the variable the parent's restores read, a number that is open
in the child's table only; so in a process that is not the one that
registered (`fdguard::g_owner`, set at start and in the fork child's
handler; one `getpid` on a `dup2` onto one of smash's numbers, none
otherwise) the `dup2` is made and nothing moves. What then keeps a restore
in that child off the program's file is the number: such a child names 3,
4, 5 for the program it is about to start, not 512. The same for the
`dup2` of a `posix_spawn` file action, which runs inside libc and is not
seen at all.

**Cost.** `close(-1)` 326.2 → 326.1 ns, `dup` + `close` 760.6 → 770.8 ns,
`dup2` 367.5 → 375.8 ns (medians of 7 interleaved runs of 2 M calls; a
system call on this host is 0.32 µs).

`close()` is on the path of every close the program makes, so it first
looks at one word, a bit per descriptor number modulo 64 (`g_filter`), and
reads the variables only for a number whose bit is set. The word is
recomputed where descriptors are opened before `main` and in the fork
child's handler, and at each tick: a descriptor opened by a tick is refused
to `close()` from the next tick on. `close_range` reads the variables
always.

**What is not covered.**
- A close made by an instruction of the program's own, inside libc (the
  file actions of `posix_spawn`, which run in the child and close only the
  child's table), or by io_uring.
- A move is not atomic: a thread of smash's that read the number just
  before a `dup2` onto it uses it once more. In a fork child, where the
  call is common, there is no such thread.
- Descriptors smash opens, reads and closes within one function (`/proc`
  files, a few each tick): a close-all on another thread in that moment
  closes one, and the read fails or reads what took the number.
- The idle bitmap is opened once per compressor thread (root only), in a
  variable that does not outlive the thread: those are known by number
  (`adoptNumber`), refused to `close`, and a `dup2` onto one is let through.
- A `vfork` child that puts its descriptor on a number `/proc/self/mem`
  has (512 to 515) and then touches a compressed page before it execs: the
  restore goes to its file, and the page, which is the parent's too, reads
  as zeros.
- A child made by a `fork` or `clone` system call that libc does not see
  (no atfork handler runs) is taken for a `vfork` child: nothing moves.
- The descriptors other than `/proc/self/mem` take the lowest free numbers,
  as before.

## posix_spawn, system, popen and the exec calls with cold arguments (fixed 2026-12-14)

This branch's; found while looking at what a `posix_spawn` child does with
descriptors (the section before).

**`posix_spawn` and `posix_spawnp`.** glibc's child is made with
`CLONE_VM | CLONE_VFORK`: it runs on the parent's memory. Before it reads
the attributes and walks the file actions it has every signal blocked (the
parent blocked them before the clone, with a system call instruction of its
own, so `FaultSignalsKept` never sees that mask) and sets every handler to
the default. A fault there is not delivered to smash's handler: the kernel
kills the child. And the parent stores `*pid` with every signal blocked
too. Measured on the library before, each on a compressed page:

| What | Result |
|---|---|
| the list of file actions (2 actions in full mode, or 40 000) | the child dies of SIGSEGV before it runs anything; `posix_spawn` returns 0 |
| the attributes object | the calling process dies of SIGSEGV |
| the `pid_t` | the calling process dies of SIGSEGV |

The first is what a supervisor that builds its file actions once and spawns
from them for hours meets in full mode: the list is a small object, and its
page goes cold between spawns.

The wrapper **holds** what the child reads in user mode and what the parent
writes, for the length of the call (`SpawnPins`, a wait pin per page:
`pinWaitPage`, see "A thread blocked on a pthread or semaphore object"):
the `pid_t`, the attributes, the file actions object, its list, the path of
each `open` and `chdir` action, the program's path, `argv` and `envp` with
their strings, and for `posix_spawnp` the process's environment (the child
looks `PATH` up there). The child runs only while the caller is inside the
call, so the holds end when it returns. The list's layout is glibc's
(`spawn_int.h`: 32-byte entries, the same since 2.29).

**Touching the pages before the call is not enough**, which is all the
wrapper did for the path, `argv` and `envp` (the kernel reads those: a
fault there is `EFAULT` and a failed spawn, not a death). A read is not a
write: under soft-dirty it does not start a page's count again, so a page
that is read by spawn after spawn and never written reaches its floor, and
the read check makes it inaccessible in the middle of a child's walk. With
a list of 500 000 actions used for one spawn after another and the floor at
1 s, the child of the fifth spawn dies, after 2.6 s, every time
(`test_spawn_cold_busy` with the holds taken out).

`pidfd_spawn` and `pidfd_spawnp` (glibc 2.39) are the same child and are
wrapped the same way, at `GLIBC_2.39` too.

**`system()` and `popen()`** start `sh -c <command>` through glibc's own
`posix_spawn`, not the wrapper, and the kernel reads the command line when
the child execs. On a compressed page that is `EFAULT` in the child: the
shell is not started. `system()` returned 127, as for a command that was
not found; `popen()` failed with "Bad address". Both hold the command line
until the call returns.

**`execl`, `execlp`, `execle`, `fexecve`, `execveat`** had no wrapper
(`execve`, `execv`, `execvp`, `execvpe` did): each returned `EFAULT` with
the path or an argument on a compressed page. The three list forms collect
their list on the stack as glibc does and go to `execve`/`execvp`;
`fexecve` and `execveat` read their strings first. **An exec wrapper reads
and does not hold**: a hold is taken back when the call returns, a
successful exec does not return, and in a `vfork` child the holds are
counts in the parent's memory, which would never go down.

Not covered:
- the window an exec wrapper leaves between its read and the kernel's (a
  page armed for the read check in between: `EFAULT`, and the caller sees
  the exec fail);
- more than 64 separate runs of pages in one spawn (every string on a page
  of its own): the rest are read before the call, not held;
- a libc that is not glibc (the list of file actions is not walked);
- `execv*` through a raw system call.

(A `vfork` child of the program's own is not this case: it has the
parent's handlers and mask, its faults are restored like a thread's, and
its exec goes through the exec wrappers.)

`test_spawn_cold_*`.

## The large-file names of wrapped functions (fixed 2026-12-14)

This branch's find, made while holding upstream #176's list of guarded
functions against what libsmash defines.

Where a 32-bit system has two functions, glibc on a 64-bit one has one
function under two names: `pread` and `pread64`, `preadv` and `preadv64`,
`getrlimit` and `getrlimit64`. A program built with
`-D_FILE_OFFSET_BITS=64` binds the second (the headers redirect the first
to it), and so does one that names it outright. libsmash defined the first
only, so for such a program the wrapper did not exist. Who binds the second
name, of 2661 programs and libraries of an Ubuntu 24.04 that import
anything:

| name | importers | for instance |
| --- | --- | --- |
| `pread64` | 41 | python3, git, libsqlite3, libext2fs |
| `getrlimit64` | 40 | python3, git |
| `pwrite64` | 29 | python3, libsqlite3 |
| `setrlimit64` | 22 | python3 |
| `fstatfs64` | 19 | libuv |
| `statvfs64` | 15 | python3, git, libQt6Core |
| `fstatvfs64` | 7 | libpython3.12 |
| `pwritev64`, `preadv64` | 4, 3 | libuv |
| `pwritev64v2`, `preadv64v2` | 3, 2 | libpython3.12 |
| `prlimit` | 1 | prlimit(1) |

(`prlimit` is the other way round: the wrapper was `prlimit64`'s.)

**Symptom.** `EFAULT` from a positioned read or write whose buffer had been
compressed, in both modes: Python's `os.preadv` into a `bytearray` of 8 MiB
that had gone cold raised `OSError: [Errno 14] Bad address`
(`PYTHONMALLOC=malloc`, `SMASH_LARGE_ONLY=1` too), and SQLite as the
distributions build it reads its pages with `pread64`. All 12 calls of the
test failed on the library as it was.

**The fix.** Each name is the wrapper again (`linux_syscall_wrappers.cpp`,
"The large-file names"): the types are the same on LP64, which a
`static_assert` holds. `preadv64`/`pwritev64` are also exported at
`GLIBC_2.10`, `preadv64v2`/`pwritev64v2` at `2.26` and `prlimit` at `2.13`,
where glibc has them.

**How the names were found**, and how to look again: every dynamic symbol
of libc that is at the address of a function libsmash defines and that
libsmash does not define (51 on glibc 2.39), then which of those any
installed program imports. The ones nobody imports are glibc's internal
spellings (`__read`, `__open`, `__poll`, `_IO_fread`, `__libc_pread`): of
those only `__poll`, `__mmap`, `__munmap` and `__madvise` are imported at
all, once each, by `libnsl` and glibc's own `libc_malloc_debug`. Not
exported.

`fstatvfs64` is exported with the rest and is not in the test: glibc fills
the caller's structure itself, in user mode, from an `fstatfs` into a
buffer of its own.

Test: `test_lfs_names[_large_only]`.

## A stdio call blocked on the program's memory (fixed 2026-12-15, from upstream #183/#185/#187)

glibc moves a stream's data with `read()` and `write()` calls of its own,
from every stdio function, and no wrapper sees them. A call that blocks
there (a `getline` on a pipe with nothing in it, a server waiting on stdin
for its next request, an `fwrite` into a pipe nobody reads) sits in the
kernel for as long as it takes, and the kernel copies when the data or the
room comes. A page that was made inaccessible in between fails the copy:
`EFAULT`, the stream's error flag, a line or a block lost. Warming before
the call does nothing for it, and the retry of this branch's `fgets`,
`fgetc`, `fread` and `fwrite` wrappers answers only the calls that have
one and only where the failed call consumed nothing (a pipe; not a
terminal, which has taken the line out of its queue by then).

Upstream met it as clangd's "Transport error: Bad address" after ten quiet
seconds: `fgets(stdin)`, the buffer glibc had allocated. **That case does
not arise here**: a buffer glibc allocates has been the system allocator's
since 2026-10-15 (`StdioBufferCaller`). What was left, measured with
upstream's test at its final form and this branch's additions, each call
blocked for the cold floor and 2.5 s more:

| what the kernel copies to or from | before (full / large-only) |
|---|---|
| a buffer glibc allocated (10 cases) | pass / pass |
| a 1 MiB `setvbuf` buffer: `getline` | `EFAULT` / `EFAULT` |
| the same: `fgets`, `fgetc` | pass (the wrapper's retry) |
| the byte inside the `FILE` of an unbuffered stream (`setvbuf(f, NULL, _IONBF, 0)`): `getline` | `EFAULT` / pass (the `FILE` is glibc's) |
| the caller's 1 MiB buffer: `fread`, `fread_unlocked` | `EFAULT` / `EFAULT` |
| the caller's 12 KiB string or block: `fputs`, `fwrite`, the `_unlocked` forms | `EFAULT`, 4096 of 12288 bytes written / the same |
| a buffer glibc allocated, **in a program that links a library whose constructor used stdio** | `EFAULT` / pass |

What holds each now:

- **A buffer the program gives a stream** (`setvbuf`, `setbuffer`,
  `setbuf`; the unbuffered stream's byte in the `FILE` is the same case:
  after the call it is `_IO_buf_base`) is held from that call until the
  call that ends it: `fclose`, `pclose`, `fcloseall`, `freopen`, the next
  `setvbuf` (`StreamHolds` in `linux_syscall_wrappers.cpp`,
  `hold::kStdio`). Upstream pins with its syscall guard; here it is a
  reason bit of `CompressorThread::holdRange`, so a fork child, which has
  the stream, has the hold (`getline_fork`; a wait pin's count is the
  parent's alone).
  - A hold bit is not a count and two streams' buffers can share a page
    (two small ones in a slab span, two parts of one block). The streams
    are in a table (128; its lock is in the fork lock set) and a release
    leaves alone what another entry covers (`getline_shared`,
    `release_shared`).
  - **A page held for a stream stays writable** (`keptWritable`): the
    kernel writes into it through the program's own mapping. The other
    reasons only keep a page uncompressed, and Phase 3's `PROT_READ` watch
    took such a page like any other: with the hold alone the `setvbuf`
    cases still failed under `SMASH_SOFTDIRTY=0`
    (`test_stdio_blocked_read_protread`).
  - The old buffer's hold ends after the call (`setvbuf` and the closes
    flush from it), and the entry is detached before it: by the time the
    call has returned, the `FILE*` can be another stream's.
- **The caller's memory, where glibc hands it to the kernel as it is**
  (`directIo`: a transfer of the stream buffer's size or more, anything on
  an unbuffered stream) is held for the call with wait pins, a run of them
  (`CallPins`, the class `posix_spawn` uses): `fread`, `fread_unlocked`,
  `__fread_unlocked_chk`, `fwrite`, `fwrite_unlocked`, `fputs`,
  `fputs_unlocked`, `puts`. A string's length is looked for only when it is
  on memory of smash's.
- **The call site of glibc's buffer allocation is found in the heap's
  constructor**, not only in libsmash's own at priority 50 (the same for
  ld.so's code, `RtldText`). A library the program links is initialized
  first, and a stream its constructor read through gave the call site an
  arena, memoized, before the range was known: the main thread's later
  buffers of that size class came from the arena (upstream met the same
  through its probe, #187). `test_stdio_blocked_read_early`.

**Upstream's test said its direct-write case passed with no pin
"(unexplained)"**: its main thread took `strlen()` of the source string
after the cool-down, which brought the pages back before the pipe was
drained. With the expected length taken first, the case fails without the
hold (both `fputs` and `fwrite`).

Not taken from upstream: the `FILE` itself from the system allocator
(here the kernel touches a `FILE` only where the stream is unbuffered,
which the hold covers), the start-up probe that finds glibc's allocation
sites by making streams (this branch reads `_IO_file_doallocate`'s range
from the symbol table), and #187's fallback for a probe that found nothing
(some sixty wrappers that pin the stream's buffer per call).

**Not covered.**
- A libc whose `_IO_file_doallocate` cannot be found (not glibc, or the
  symbol gone): stream buffers are smash's and only the four wrappers'
  retry stands. `SMASH_BANNER=1` prints `stdio_site=0` then, and `smash
  doctor` warns (upstream #187 answers it with a per-call pin of the
  stream's buffer in some sixty wrappers, about 35 ns a call; not taken:
  on glibc the symbol is there, and no other libc has been run here).
- A stream closed without one of the wrappers (`exit`, a `popen` stream
  never `pclose`d, glibc's own `_IO_` calls from inside): its entry stays
  until the address is a stream's again, its hold until the buffer is
  freed.
- More than 128 streams at once with a buffer of the program's: the rest
  are held until the buffer is freed.
- glibc before 2.37 passes a long `%s` argument of `fprintf` down the
  direct path; later versions copy through their own buffer. Wide streams.
- `fcloseall`, `pclose`, `puts` and `__fread_unlocked_chk` have no case in
  the test (the code is `fclose`'s, `fputs`'s and `fread_unlocked`'s).
- The `_IO_fputs`, `_IO_puts`, `_IO_setvbuf`, `_IO_setbuffer`,
  `_IO_fclose` names glibc gives the same functions are exported; the
  `_IO_` names of the older wrappers (`_IO_fread`, `_IO_fgets`,
  `_IO_fwrite`, `_IO_fflush`, `_IO_getc`) are not.

Cost, measured against the tree before (9 interleaved runs, a stream on
`/dev/null` or `/dev/zero`): `fputs` of a 63-byte string 15.2 → 16.9 ns
where the string is not smash's (the hop through the wrapper and the
address test) and 20.4 ns where it is (its length is taken a second time;
making the call as the `fwrite` it is inside glibc came to the same);
`fread` of 64 bytes 24.0 → 25.1 ns; `fwrite` of 64 bytes, a 64 KiB `fread`
or `fwrite` on heap memory (the pins in place of the touch that was
there) and `fopen` + `fclose` unchanged. The held `fread` and `fwrite`
are out of line (`freadHeld`, `fwriteHeld`): with the pins' frame in the
wrapper, every `fread` paid 2 ns more.

## Upstream's syscall guard, and what is not covered here (2026-12-14)

Upstream #176 replaced its hand-written handling with a guard that pins,
for the length of a call, every page a description of the call says the
kernel touches (`src/sysguard/`, 31 000 lines, 25 000 of them tables
generated from syzkaller's descriptions), for `syscall()`, `ioctl`, the 84
hand-written wrappers and 103 more libc functions. **Not taken**: the
wrappers here are of another kind (retry where the kernel did nothing, a
stack copy where it writes after acting, a peek before a consuming
receive, holds for `posix_spawn`), each measured, and a second mechanism
over the same calls is a second set of defects. What the guard covers and
this branch does not, measured with upstream's test and by the list of
names:

- **A raw `syscall()` with its strings or buffers on a compressed page**
  (upstream's `sysguard_test`: `raw_execve`, `raw_recvmsg_control`,
  `raw_nested` fail here; the other five cases pass). `syscall()` is
  libsmash's and looks at futex calls and the descriptor calls only.
- **An `ioctl` whose argument points at more memory** (found 2026-12-16
  with the `sock_ioctl` case of upstream #190's test: `SIOCETHTOOL` with
  its `ifr_data` on a compressed page, `EFAULT`; `SIOCGIFCONF` into a
  compressed `ifc_buf` the same). The wrapper warms and retries on the
  argument alone. **The two shapes a socket's ioctls have are held now**
  (`socketIoctl`): `ifconf`'s buffer, whose length the argument gives, and
  an `ifreq`'s `ifr_data` for `SIOCETHTOOL`, `SIOC[GS]HWTSTAMP`, the two
  bonding queries and `SIOCDEVPRIVATE`..+15, whose length only the driver
  knows: 256 bytes before the call (every fixed ethtool structure), 64 KiB
  after an `EFAULT`, a guess both times, and a guessed range stops at the
  first page past its start that cannot be held (it may be freed: a write
  there is upstream #189's defect). `test_ioctl_nested_*`. **Still not
  covered**: the wireless extensions (0x8Bxx), `SIOCWANDEV`, and every
  other driver's ioctls with pointers inside: `SG_IO`, `USBDEVFS_*`,
  `I2C_RDWR`, `SPI_IOC_MESSAGE`, DRM, V4L2, KVM. None probed here.
- **72 of the 103 libc functions** have no wrapper here; 11 of them are the
  names of the section above, fixed. The rest, by what they hand the
  kernel:
  - a path or a name: `acct`, `chroot`, `futimesat`, `inotify_add_watch`,
    `mknod`, `mknodat`, `mount`, `umount2`, `pivot_root`, `swapon`,
    `swapoff`, `utime`, `utimes`, `memfd_create`, `mq_open`, `mq_unlink`,
    `setxattr`, `lsetxattr`, `fsetxattr`, `removexattr`, `lremovexattr`,
    `fremovexattr`, `name_to_handle_at`, `sethostname`, `setdomainname`.
    The kernel copies these before it acts, so `retryPath` would do
    (`SMASH_PATH_CALL`), and a heap string gone cold is as likely here as
    for `open`;
  - a structure in or out, nearly always on the caller's stack: `fcntl`
    (the lock calls), `getitimer`, `setitimer`, `timerfd_gettime`,
    `timerfd_settime`, `times`, `ustat`, `adjtimex`, `clock_adjtime`,
    `clock_settime`, `settimeofday`, `sched_getparam`, `sched_setparam`,
    `sched_setscheduler`, `sched_rr_get_interval`, `getresuid`,
    `getresgid`, `setgroups`, `capget`, `capset`, `signalfd`,
    `open_by_handle_at`, `msgctl`, `semctl`, `shmctl`, `semop`,
    `semtimedop`, `mq_notify`, `arch_prctl`, `modify_ldt`, `quotactl`,
    `fanotify_mark`, `ptrace`, `init_module`, `delete_module`;
  - data, where a fault after the kernel has acted loses something:
    `msgrcv` and `mq_timedreceive` (the message is taken off the queue
    first), `splice`, `copy_file_range` (the offsets are written after the
    bytes have moved), `epoll_pwait2`; and `msgsnd`, `mq_timedsend`,
    `vmsplice`, which fail clean.

  None of these has been probed on a compressed page here; the first group
  is the one a program is likely to meet.

## Kernel-side access the handler cannot see (2026-10-29, documented, not fixed)

Everything above assumes the access to a compressed page comes either from an
instruction (SIGSEGV, restored by the handler) or from a synchronous syscall
made through libc (EFAULT, retried by the wrapper). Four kinds of access are
neither, and smash has no answer for them yet:

- **io_uring.** A read or write submitted through a ring completes on an
  io-wq worker with the process's mm: a PROT_NONE page gives `-EFAULT` in the
  CQE, asynchronously, with no wrapper to retry. Registered buffers
  (`IORING_REGISTER_BUFFERS`) are pinned, see the next point.
- **Pinned pages.** A page pinned by an RDMA memory registration, a
  registered io_uring buffer, or an in-flight O_DIRECT transfer keeps its
  physical frame through `mprotect(PROT_NONE)` + `MADV_DONTNEED`: the device
  keeps writing the old frame while the process, on its next touch, gets the
  decompressed copy. Silent divergence; nothing in smash detects a pin.
- **Debuggers.** `ptrace`, `/proc/<pid>/mem` and `process_vm_readv` from
  another process see a compressed heap page as unreadable or as zeros (the
  wrapper for `process_vm_readv` covers the calling process's own buffers
  only). gdb, py-spy and core dumps of a process under smash misreport its
  compressed heap.
- **`futex` on a heap word** (documented above): covered since 2026-12-11,
  through the pthread and semaphore wrappers, `syscall()` and the scan of
  blocked threads (the two sections before this one), with the scan's
  window.

In `SMASH_LARGE_ONLY=1` every I/O buffer over 1 MiB is a smash page, so the
first two are the ones a 128-core NUMA deployment is likely to meet. The
honest fix is to refuse to compress pinned ranges (a pin is visible to the
kernel, not to us: detecting `io_uring_setup`/`ibv_reg_mr`-class activity and
excluding their buffers is the direction) and to document the debugger
limitation; neither is done.
