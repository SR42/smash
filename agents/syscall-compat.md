# Syscall & Buffered I/O Compatibility

Smash's mprotect-based monitoring (PROT_READ) and compression (PROT_NONE) can conflict with kernel syscalls that access userspace buffers. **The kernel does not raise a signal for syscall-side faults**: when `copy_from_user`/`copy_to_user` (Linux) or `copyin`/`copyout` (macOS) hits a protected page during a syscall, the kernel uses the page-fault fixup path to convert the fault into `-EFAULT` and discard the address. The SIGSEGV/SIGBUS handler in `fault_handler.h` only fires for direct user-code accesses; for syscalls we have to detect EFAULT ourselves and trigger a userspace touch (which *does* go through the handler) so the page can be decompressed.

## EFAULT-driven decompress-and-retry (`syscall_compat.h::retryWithDecompress`)

Every buffer-taking syscall wrapper follows the same shape: call the real syscall, on `errno == EFAULT` walk the buffer pages (one byte per page; the SIGSEGV handler decompresses), then retry. Bounded to 8 attempts with us-scale exponential backoff (1, 2, 4, ..., 128 us); the compressor tick fires at ~10 ms intervals so 8 attempts at 128 us is well inside one tick. Bounded so unmapped-pointer bugs surface as EFAULT instead of livelocking. The mach_msg trio retries `MACH_SEND_INVALID_DATA` (nothing was queued) and, on a receive-only call, `MACH_RCV_INVALID_DATA`.

A retry is only correct when the failed call had no effect. Where the kernel writes user memory after consuming something, the wrappers pin the buffers instead (next section).

## Kernel writes after an irreversible step (`wait_pin.h` `KernelGuard`)

Some kernel operations dequeue or consume first and write user memory afterwards. A fault on that write is not delivered to smash's handler: the kernel returns an error and what it consumed is gone. Measured on macOS 26 with plain `mprotect` (both `PROT_NONE` = COMPRESSED and `PROT_READ` = ACTIVE_MONITORING):

| Operation | Result | Lost |
|---|---|---|
| `mach_msg` receive | `MACH_RCV_INVALID_DATA` | the message (destroyed in `ipc_kmsg_put_to_user`) |
| `kevent64` event list | `EFAULT` | the consumed event (an `EV_CLEAR` edge, a mach-port wakeup) |
| `kevent64` `EVFILT_MACHPORT` + `MACH_RCV_MSG` buffer | event with `fflags=MACH_RCV_INVALID_DATA` | the message |
| `recvmsg` `msg_control` | `EFAULT` (macOS); data with `MSG_CTRUNC` and the fd dropped (Linux) | the data and its `SCM_RIGHTS` fds (macOS), the fds (Linux) |
| `recvmsg` msghdr / `recvfrom` source address on a `PROT_READ` page | `EFAULT` | the data / datagram |
| `recvmsg` with a control buffer, data iov (even one page) | `EFAULT` | the `SCM_RIGHTS` fds (XNU externalizes them before copying the data); the data stays queued |
| stream `read` / `recv` / `recvmsg` into a buffer whose LATER page faults | `EFAULT` | all the queued data (consumed) |
| stream `write` / `send` / `sendmsg` from a buffer whose LATER page faults | `EFAULT` after queuing a prefix (with its fds) | nothing, but a retry sends the prefix twice |
| `read` / `recv` / `recvmsg` (no control) into a one-page buffer | `EFAULT` | nothing (still queued: the retry is correct) |

Linux returns the partial count in the multi-page cases and keeps the fds queued when the data copy fails; only the `msg_control` / msghdr / address cases lose data there (`MSG_CTRUNC`, fd dropped).

The hidden buffer: every `MACH_RCV_VOUCHER` receive (CoreFoundation's run loop passes it on every iteration) becomes a libsyscall vector receive whose 128-byte aux buffer is `malloc`'d once per thread and cached in TSD slot `__TSD_MACH_MSG_AUX` (`libsyscall/mach/mach_msg.c`). Under interposition that is smash memory. The receive buffer itself is on CF's stack.

All of these are now covered by the generic syscall guard (`src/sysguard`, [syscall-guard.md](syscall-guard.md)), which pins every page any interposed call's description says the kernel touches, for every call. `KernelGuard` remains for what the descriptions do not express: it pins every page under the buffers below for the call, with the same per-page pin the futex waits use (settled resident and writable, never compressed or protected while pinned). It pins at most 32 pages; pages over the cap are only write-touched. It covers:
- `mach_msg` / `mach_msg_overwrite` / `mach_msg2_internal`: the receive buffer, the aux buffer, and the send buffer and OOL regions;
- `kevent` / `kevent64`: the event list.

`EVFILT_MACHPORT` `MACH_RCV_MSG` buffers stay pinned while they are registered (`EV_ADD` .. `EV_DELETE`, a 64-entry table). Phase 3 holds the page lock across its `PROT_READ` mprotect, so a pin can never be overtaken by an arm already in flight. `SMASH_KPIN=0` turns these pins off; the recvmsg / recvfrom / stream I/O cases are the syscall guard's now (`SMASH_SYSGUARD=0` is their negative control).

Firefox full mode hit these: run loops losing messages until CF trapped in `__CFRunLoopServiceMachPort`, the IPC I/O thread losing a wakeup and the parent hanging in `WaitForLaunchSync`, and `IPC::ChannelPosix` losing the fd of each content process's first message ("Message needs unreceived descriptors", child exits). Regression tests: `test_kernel_write_*`.

Measuring this under a debugger is misleading: with lldb attached every SIGSEGV/SIGBUS smash takes goes to debugserver first (~1.5 ms per fault instead of ~4 us), which stalls full mode by itself. Test harnesses should keep crash reports away with a task exception-port launcher (EXC_CRASH / EXC_CORPSE_NOTIFY, inherited by children) instead.

Not covered: libdispatch's intra-libsystem `kevent_qos`/`kevent_id` (not interposable). `posix_spawn` argv/envp, `accept` / `recvmmsg` addresses and the rest of the earlier list are the syscall guard's now.

The PageState CAS + per-page lock are sufficient for correctness — there is no separate pin counter. The fault handler takes the same per-page lock as the compressor's `transition(ACTIVE -> COMPRESSING)`, so syscall-retry -> walk -> fault -> handler -> decompress -> retry is correct without a pin counter.

## DYLD interposition limitations (macOS) — the buffered-I/O carve-out

`__DATA,__interpose` only intercepts **cross-dylib** calls, but calls between libSystem's dylibs are cross-dylib: they go through the caller's stubs, and dyld rewrites those too. libsystem_c's stdio reaches the kernel through exactly two of them (measured on macOS 26.7.3 with a test `__interpose` dylib: an fgets loop on stdin reached its `read$NOCANCEL` wrapper, an fflush its `write$NOCANCEL` wrapper):
- `__sread` (every refill: `fgets`, `fgetc`, `getc_unlocked`'s `__srget`, `fscanf`, `getline`, a direct `fread` into the caller's buffer, C++ iostream on top of them) calls `read$NOCANCEL` in libsystem_kernel;
- `__swrite` (every flush: `fputs`, `fprintf`, `fwrite`, `fflush`, `fclose`, `exit()`) calls `write$NOCANCEL`.
- Direct `read()` from application code binds `read`.

smash interposed `read` and `write` but not their `$NOCANCEL` variants (the generator skipped every name with a `$`), so a stdio call blocked in the kernel past the cold timeout had its buffer reclaimed under it and got EFAULT (#186). The syscall guard now also wraps every libsystem_kernel `X$NOCANCEL` whose `X` it describes, with `X`'s prototype and description (`SG_DARWIN_NC`, src/sysguard/darwin_wrappers.cpp; 21 on the macOS 26 SDK: `read`, `write`, `pread`, `pwrite`, `readv`, `writev`, `preadv`, `pwritev`, `recvfrom`, `recvmsg`, `sendto`, `sendmsg`, `accept`, `connect`, `poll`, `select`, `pselect`, `waitid`, `aio_suspend`, `msgrcv`, `msgsnd`). The guard pins the buffer for the whole call, so every stdio path is covered at once, including setvbuf buffers and direct reads into the caller's buffer (`test_stdio_blocked_read_mac`). Variadic `open$NOCANCEL`, `openat$NOCANCEL`, `fcntl$NOCANCEL` are not wrapped.

Calls inside one dylib stay invisible (`getc_unlocked` is a macro, `__sgetc`, inlined into callers; libsystem_c's `__srefill` -> `__sread` is internal). The two older carve-outs below predate the `$NOCANCEL` wrappers and are kept:

1. **Buffered I/O wrappers** (`fread`/`fgets`/`fgetc`/`getc`/`fwrite`/`fflush` on both platforms): proactively `warmPages` the user buffer + the FILE's internal buffer (macOS `stream->_bf._base`, Linux `stream->_IO_buf_base`) before delegating to libc. There is no retry path because libc's internal `__read` is intra-dylib.
2. **stdio buffer warming** (`compressor_thread.h::warmStdioBuffers`, macOS-only): re-warms `stdin`/`stdout`/`stderr` FILE struct + buffer each compressor tick so the kernel never finds them protected. Without this, intra-libSystem `getc_unlocked` / `__srget` would EFAULT inside libc with no retry surface.

## Interposed functions

- macOS (`smash_heap.cpp`): `read`, `write`, `pread`, `pwrite`, `readv`, `writev`, `recv`, `send`, `recvfrom`, `sendto`, `recvmsg`, `sendmsg`, `poll`, `kevent`, `kevent64`, `mach_msg`, `mach_msg_overwrite`, `mach_msg2_internal` (argument layout per libsyscall: `(data, option64, bits|send_size<<32, remote|local<<32, voucher|id<<32, desc_count|rcv_name<<32, rcv_size|priority<<32, timeout)`, `data` a `mach_msg_vector_t[2]` under `MACH64_MSG_VECTOR`), plus the buffered-I/O carve-out above.
- Linux (`linux_syscall_wrappers.cpp`): everything macOS has minus the Mach trio plus `ppoll`, `select`, `pselect`, `accept`, `accept4`, `recvmmsg`, `sendmmsg`, `getsockopt`, `getsockname`, `getpeername`, `getrandom`, `epoll_wait`, `epoll_pwait`, and `syscall` itself (futex pins, see "Blocked futex waiters").
- Memory-management wrappers for `SMASH_TRACK_EXTERNAL` (see [external-tracking.md](external-tracking.md)): `mmap`, `mmap64`, `munmap`, `mremap`, `madvise`, `mprotect`, `mlock`, `mlock2`, `mlockall`, `sbrk`, `__sbrk`, `sigaltstack`, `ioctl` (an app's `UFFDIO_REGISTER`; forwarded with a raw `SYS_ioctl`, and smash's own ioctls bypass it), liburing's `io_uring_register_buffers`, `_tags`, `_update_tag` (versioned `LIBURING_2.0`/`2.1`, resolved with `dlvsym`) (Linux); `mmap`, `munmap`, `madvise`, `mprotect`, `mlock`, `mlockall`, `minherit`, `sigaltstack`, `mach_vm_allocate`/`deallocate`, `vm_allocate`/`deallocate` (macOS). smash's own calls use raw syscalls (`vm::rawMmap` / `rawMunmap` / `rawMadvise` / `rawMprotect` / `rawSigaltstack`) so they never re-enter these.
- Path arguments (the kernel's string copy fails with `EFAULT` on a compressed page, no signal): Linux `open`, `open64`, `openat`, `openat64`, `creat`, `rename`, `renameat`, `renameat2`, `unlink`, `unlinkat`, `rmdir`, `mkdir`, `mkdirat`, `access`, `chdir`, `truncate`, `link`, `symlink`, `chmod`, `fopen`, `fopen64`, `freopen`, plus the existing stat/readlink/xattr wrappers; macOS `open`, `openat`, `rename`, `unlink`, `rmdir`, `mkdir`, `access`, `fopen`, `stat`. Each calls `vm::warmString` (one `VmRegion::contains()` unless the path is smash-managed). Linux path wrappers other than `open*`/`fopen*` issue the raw `*at` syscalls (no `dlsym`); the fault path itself opens `/proc/self/mem` with a raw `openat`.
- Buffered-I/O first fill: the stdio buffer is malloc'd inside libc on the first read, after the wrapper's warm. If `fread`/`fgets`/`fgetc`/`getc` fail with `EFAULT` on a stream that had no buffer before the call, nothing was consumed: the wrapper clears the error, warms the new buffer and retries once (`test_stdio_first_fill`).
- Signal masks, both platforms: `pthread_sigmask` (Linux: also the `GLIBC_2.32` version), `sigprocmask` — `SIGSEGV`/`SIGBUS` are removed from any set being blocked, because a synchronous fault on a thread that blocks them is never delivered to the decompression handler (the kernel kills the process).

## Blocked futex waiters (`wait_pin.h`, Linux)

A futex wait that is interrupted (a handled signal with `SA_RESTART`, a group stop from `SIGSTOP`/`SIGCONT`, a ptrace attach/detach such as `gdb -p` or `strace -p`) is restarted **by the kernel**: `-ERESTARTSYS` re-executes the `futex` syscall, `-ERESTART_RESTARTBLOCK` (timed waits) goes through `restart_syscall` → `futex_wait_restart`. Either way `futex_wait_setup()` re-reads the futex word with `get_user()` before sleeping again, with no user-mode access in between. On a page smash reclaimed that read is a kernel-mode fault: in uffd mode the page is MISSING and `handle_userfault()` returns `VM_FAULT_SIGBUS` (smash's uffd has `UFFD_FEATURE_SIGBUS`, and `UFFD_USER_MODE_ONLY` refuses kernel-mode faults anyway); in the classic path the page is `PROT_NONE`. The fixup returns `-EFAULT`, which glibc's futex wrappers treat as fatal: "The futex facility returned an unexpected error code" + abort. This is not retryable from a wrapper (the restart never returns to user space before failing), so smash prevents it instead.

The wait interposers (`pthread_cond_wait`/`timedwait`/`clockwait`, `pthread_mutex_lock`/`timedlock`/`clocklock`, `pthread_rwlock_{rd,wr}lock` and their timed/clock forms, `pthread_barrier_wait`, `sem_wait`/`timedwait`/`clockwait`) hold a `waitpin::Guard` for the duration of the wait. The guard pins the pages under the sync object (for a condvar, also its mutex) via `CompressorThread::pinWaitPage`: under the page lock it bumps a per-page pin count and makes the page plain resident memory (decompress a COMPRESSED page, discard a COMPRESSED_SHADOW blob, drop an ACTIVE_MONITORING arm). Every path that makes a page inaccessible (`compressPage`, the read-check and deep-monitoring PROT_NONE arms, Phase 3's PROT_READ arm, the Phase B shadow reclaim) checks the pin under the same lock, so a pinned page is never compressed or made inaccessible. (Phase 3 drops its lock before the `mprotect(PROT_READ)`, so a pin taken in that window can still see PROT_READ; that is harmless, as `FUTEX_WAIT` only reads the word.) Lock-type wrappers try the non-blocking variant first; an uncontended lock pins nothing. Each wrapper is exported at every glibc version apps bind to (base, `GLIBC_2.3.2` for the condvar pair on x86-64, `GLIBC_2.30`, `GLIBC_2.34`; the condvar pair's node is chosen per arch in CMakeLists.txt, since ld drops a `.symver` alias to the base node when the plain name is assigned to another node), and the real function is resolved with `dlvsym`: plain `dlsym(RTLD_NEXT, "pthread_cond_wait")` returns the pre-NPTL `GLIBC_2.2.5` compat function, which treats the cond as a pointer to a separately malloc'd one. `SMASH_WAIT_PIN=0` disables pinning (A/B runs).

**Raw futex waits through libc's `syscall()`** (Rust std `Mutex`/`Condvar`/`Once`/`park`, libstdc++/libc++ `std::atomic::wait`, abseil, folly): `syscall()` is interposed (x86-64 and aarch64). For a blocking `SYS_futex` op (`FUTEX_WAIT`, `WAIT_BITSET`, `LOCK_PI`, `LOCK_PI2`, `WAIT_REQUEUE_PI` plus its PI word) and for every word of a `SYS_futex_waitv` vector it holds the same pin guard as the pthread wrappers. The wrapper issues the system call itself (inline `syscall`/`svc`, glibc's -1 + `errno` contract), never glibc's `syscall()`, so it needs no `dlsym` and is safe from any context, including smash's own `syscall()` calls in the fault handler, which now bind to it.

**Futex words no interposer sees** are covered by a per-tick scan (`CompressorThread::scanFutexWaiters`, after Phase 1, before Phase B / Phase 2):
- glibc-internal locks: `lll_lock` is an inline futex syscall and aborts on `EFAULT` just like the pthread functions (measured: a thread blocked on a stdio `FILE` lock aborts on master);
- statically linked or other inline-syscall code;
- robust mutexes: when a holder dies, the kernel's `handle_futex_death()` `get_user()`s the word; on a reclaimed page it gives up silently, and the next locker waits forever instead of getting `EOWNERDEAD` (measured on master: `ETIMEDOUT` after 10 s).

The scan reads each thread's `/proc/self/task/<tid>/syscall` (the syscall and arguments of a blocked thread) and walks its robust list (`get_robust_list` + `process_vm_readv`). It keeps the pages under any blocking futex word or held robust mutex pinned until a later scan no longer finds them; pinning restores a page that is already compressed.

The scan is not race-free the way the interposers are. A thread that blocks on a word whose page was already cold in the tick that compresses it stays uncovered until the next scan. In practice a waiter writes the word just before blocking, which restarts the page's cold streak.

Scan cost is about 19 µs per thread per scan on the x86-64 test host (12.5 µs of it the `/proc` read). A scan that takes longer than 10 ms spaces the next ones out, never beyond half the cold floor. `SMASH_WAIT_SCAN=0` disables the scan.

**Rejected: letting the kernel's fault reach smash** (registering uffd without `UFFD_USER_MODE_ONLY`). Measured on AL2023 (6.12):
- **Privilege:** unprivileged processes cannot do it. `vm.unprivileged_userfaultfd=0`, `userfaultfd()` without `UFFD_USER_MODE_ONLY` fails with `EPERM`, and `/dev/userfaultfd` is `root:root 0600` (`EACCES`). It needs `CAP_SYS_PTRACE` or root.
- **It doesn't help with `UFFD_FEATURE_SIGBUS`:** even as root, the futex `get_user()` on a MISSING page still returns `EFAULT` while that feature is on.
- **The cost of the alternative:** a kernel fault waits for userspace only without `UFFD_FEATURE_SIGBUS`, i.e. with every fault, user-mode ones included, resolved by a handler thread reading the uffd. A bare `UFFDIO_COPY` resolution measured 13.1 µs per fault through a handler thread vs 6.75 µs in-thread via SIGBUS.
- **Coverage:** it would not cover the classic `PROT_NONE` path anyway.

**Still not covered:**
- io_uring `IORING_OP_FUTEX_WAIT` (the kernel waits on the word asynchronously, outside any thread's syscall);
- futex words on smash pages used by a different process (shared futexes need shared memory, which smash never tracks);
- the scan's one-tick window described above.

Regression tests: `test_futex_raw*` (raw `syscall(SYS_futex)` untimed and timed, `futex_waitv`, `std::atomic::wait`), `test_futex_internal*` (stdio lock, robust owner death), and `test_futex_rust*` (Rust std `Condvar`/`park`, built when `rustc` is found).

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
