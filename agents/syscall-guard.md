# The syscall guard (`src/sysguard`)

A kernel access to a smash page that is COMPRESSED (`PROT_NONE`) or ACTIVE_MONITORING (`PROT_READ`) never reaches smash's fault handler. The kernel returns `EFAULT` (or `MACH_RCV_INVALID_DATA`), and for calls that consume something before writing user memory (a receive, a dequeued event, passed descriptors) what was consumed is lost. See [syscall-compat.md](syscall-compat.md).

The guard is one mechanism for every interposed call. It pins every page the call's description says the kernel touches, for the duration of the call, with the compressor's page pin (`CompressorThread::pinWaitPage`, the protocol in `model/SmashKernelPin.tla`). Pinned pages are plain resident and writable and are never compressed or protected. `SMASH_SYSGUARD=0` turns it off.

## Descriptions (generated, not written per call)

A description says which arguments are pointers and what they point to: a buffer, a NUL-terminated string, a struct with pointers at fixed offsets, an array (counted, or NULL-terminated like argv), a union. It also says where each pointee's length comes from: an argument, a pointed-to argument (`socklen_t*`), or a field of the enclosing struct. Calls the descriptions cannot tell apart are keyed (an ioctl command, a setsockopt level / option).

- **Linux**: from syzkaller's syscall descriptions (`tools/sysguard/syzdump`, a Go program built inside a syzkaller checkout, dumps the compiled descriptions as JSON; `tools/sysguard/gen_table.py` turns them into `src/sysguard/gen/linux_<arch>.inc`).
  - Types are interned by structure, keeping only pointer positions and lengths.
  - Variants that apply to the same call (the same number and key values) and the same kind of fd are merged by pointer offset.
  - **fd conditions.** A variant whose fd argument is a specific kind of object applies only to fds that can be one. Before, every variant applied to every fd: `write()`'s 28 device variants (ALSA sequencer, RDMA uverbs, uhid, vhost-net) read pointer / length pairs out of ordinary `write()` data, and the guard pinned, and restored, the ranges they named (clangd: 1.4M pages per run, ranges of 128 MiB to 4 GiB it never wrote).
    - Each fd kind gets a signature from the calls that create it (syzkaller's precise constructors, dumped by syzdump): a `/dev` path opened is a character or block device (not `/dev/shm`, `/dev/mqueue`, binderfs, the fd links, `/dev/log`); `socket` / `socketpair` / `syz_init_net_socket` with a constant family is a socket of that family (`SO_DOMAIN`); `pipe` a FIFO; `accept`, `dup*` and `fcntl(F_DUPFD)` inherit their input's. Any other constructor (an anon inode from `ioctl`, `bpf`, `eventfd`, a path outside `/dev`) means no condition: the variant applies to every fd. A kind declared on `int32` rather than `fd` gets a condition only if every constructor is one of those.
    - A condition every variant of a syscall shares is dropped (every `sendmsg` variant takes a socket; on another fd the kernel fails before it reads user memory). Dropping a condition only widens what is pinned.
    - A conditional entry keeps only what the unconditional entries of its call do not already walk and pin the same way (same pointer, length source, pointee size and type below); an unkeyed one left with nothing is dropped. recvmsg's AF_UNIX variant, for one, adds nothing to the generic one. The pinned set is unchanged; the walk is shorter (x86-64: 1194 argument walks pruned).
    - `write`: one unconditional entry (3 variants merged) and one for character and block devices (28 merged). x86-64 has 1868 conditions over 3734 entries.
    - The guard walks unconditional entries first. A conditional one is walked as before until it would pin a smash page the call has not pinned yet; only then is the fd classified, with one `fstat` (and `getsockopt(SO_DOMAIN)` for a family condition), once per call and argument. If the fd cannot be the variant's kind, the walk stops; if no keyed variant is left for an `ioctl` command, the fallback applies. When `fstat` fails or reports a type it does not know, the condition holds.
    - So an ordinary `write()` to a file or a pipe makes no extra syscall unless its data holds a word pointing into smash memory, and then one `fstat`. A device fd still gets every device variant (the guard does not tell devices apart; `/dev/null` and ttys are devices).
    - No per-fd cache: glibc's own `close` / `open` (fclose, fopen) are not interposed, so a cache could not be invalidated (`model/SmashFdClass.tla`, `_cache_buggy`).
    - Before either, for a keyless call whose buffers are at most 4 KiB and already pinned: `holdsPlausibleWord` looks for any word that could be a user pointer, at every multiple of 4 (checked against the description: `inlinePointersAligned`). None (text always): the variant can pin nothing whatever the fd is, and it is skipped with no `fstat` and no walk. The answer is about the data, not the fd, so nothing can go stale. `tests/sysguard_scan_test.cpp` compares it with a word-by-word loop.
    - `SMASH_SYSGUARD_FDCOND=0` makes every condition hold (each variant applies to every fd, as before): a kill switch and the regression tests' negative control.
  - syzkaller's machine-extracted `$auto` variants are dropped where a hand-written description exists (`pwrite64$auto` describes the data buffer as a string).
- **macOS**: from the SDK itself, at build time (`tools/sysguard/gen_darwin.py --build`, run by CMake, over clang's AST dump of `src/sysguard/darwin_headers.h`). It must be the SDK being compiled against: SDKs differ in what they declare (`struct aiocb` gained `aio_iov`), so a table generated from one does not compile with another. The output goes to `<build>/sysguard_gen/`.
  - Every libsystem_kernel export's exact prototype gives the top-level arguments.
  - Every struct's fields give the nested pointers, with lengths from sibling fields sharing the pointer's prefix (`iov_base`/`iov_len`, `msg_name`/`msg_namelen`, `aio_buf`/`aio_nbytes`).
  - Sizes and offsets are emitted as `offsetof` / `sizeof`, so layouts are right by construction. syzkaller's Darwin descriptions are not used: their `msghdr` is Linux's.
  - One description per function, so nothing depends on what kind of fd an argument is (no fd conditions; `ioctl` takes the fallback).
  - `tools/sysguard/darwin_overrides.txt` corrects what prototypes cannot say. SDK headers mostly omit parameter names, so a bare `int` after a pointer is never taken as a count; `readv` and friends are listed explicitly. It also lists exclusions and opaque cookies (`kevent.udata`).

A smash pointee with no length is pinned to the end of its heap object (`SmashHeap::objectBounds`). A wrong or missing length only widens the pin.

A pinned page whose settle failed (VMA cap) is first read-touched in user mode, so the fault handler restores it if it is inaccessible; a read of a decommitted page maps only the zero page. A page still unsettled after that is a PROT_READ page (ACTIVE_MONITORING, COMPRESSED_SHADOW). It is not written: `Hooks::resettle` decides and settles under the page lock, leaving an EMPTY (freed) page alone, and is retried while the settle keeps failing. Each user-mode write that used to be there could give a page freed and decommitted between the check and the write a private frame (`model/SmashGuardTouch.tla`, `_checkwrite_buggy`, `_readfirst_monitor_residual_buggy`; `tests/guard_settle_retry_test.cpp`). `SMASH_SYSGUARD_RESETTLE=0` restores the write (negative control).

Commands no description knows fall back to the ioctl command's encoded argument size (`_IOC_SIZE` / `IOCPARM_LEN`) plus the heap pointers in it, and to every argument pointing into smash memory, pinned to the end of its object.

## Interposition

**Linux:**
- `syscall()`.
- Smash's hand-written wrappers, which call `SG_GUARD` first.
- Generated wrappers for glibc's other syscall functions (`tools/sysguard/linux_bindings.txt`, `src/sysguard/linux_wrappers.cpp`).
- Every interposed name is exported at every glibc symbol version libc defines for it (generated aliases; `tests/ci/check_symbol_versions.py` fails the build otherwise). Before this, binaries linked against glibc ≥ 2.4 bypassed smash's `openat`, `posix_spawn` (2.15), `execvpe` (2.11), `ppoll`, `accept4`, `recvmmsg`, `getrandom`, the xattr calls and 15 more.

**macOS:**
- Generated `__interpose` entries, typed from each function's own prototype (`src/sysguard/darwin_wrappers.cpp`). They are weak, because the SDK declares functions an older OS lacks (`aio_readv`), and a strong reference made dyld refuse to load libsmash.
- The same for each exported `X$NOCANCEL` (libsystem_kernel.tbd) whose `X` is described and not variadic, with `X`'s prototype and description: what libSystem's own dylibs call (libsystem_c's stdio: `read$NOCANCEL`, `write$NOCANCEL`).
- Smash's hand-written interposers, plus hand-written `posix_spawn{,p}` (the file-action and attribute objects), `execv*`, `ioctl` and `fcntl` (variadic).

smash's own calls are never guarded: they bind to the same wrappers on Linux, and pinning takes page locks they may hold (`fromSmash`, by return address).

## Reading user structures

Nested pointers are followed through any memory. Smash memory (pinned first) and the calling thread's live stack are read directly. Anything else is read with a probe instruction whose fault smash's handler turns into a failed load, so a bad pointer the kernel would answer with `EFAULT` is never a crash.

- **Implausible values:** small or non-canonical values, typically data bytes read where another variant has a pointer, are rejected without a probe.
- **App-installed fault handlers:** probing needs smash's handler. An app may install its own after smash (perf does); the first foreign probe of a call re-claims it, and skips foreign memory if smash cannot.
- **Stack bounds** never come from `pthread_getattr_np`. It holds the thread's lock while it reallocs, and smash's realloc slow path calls it again, a self-deadlock. The main thread's `[stack]` is read from `/proc/self/maps` with raw syscalls.

## Cost (median of 5 runs; `bench/sysguard_bench.cpp`, guard on vs `SMASH_SYSGUARD=0`)

| pair of calls | Linux (x86-64 test host) | macOS (Apple M2 Pro) |
|---|---|---|
| `write`+`read`, stack buffer | +~300 ns on 3.25 us | +20 ns on 498 ns |
| `write`+`read`, heap buffer (pins a page) | +~580 ns on 3.25 us | +70 ns on 500 ns |
| `send`+`recvmsg`, heap iov | +~525 ns on 2.96 us | +127 ns on 789 ns |
| `fstat` (one call) | +~70 ns on 1.04 us | +31 ns on 433 ns |
| `getpid` (no user memory) | 0 | 0 |

Linux costs more per call. One measured part: on master the guard walked `write()`'s device variants over the data, about 2 ns a byte (below). macOS has one description per function; the hosts differ too.

fd conditions (x86-64 test host, 2026-12-14, median of 5, ns per call, pinned to two CPUs; master = 75465fc, fix = this change, off = `SMASH_SYSGUARD=0`; `bench/sysguard_bench.cpp`, and a `write()` loop of 4 KiB heap buffers):

| call | master | fix | off |
|---|---|---|---|
| `write`+`read`, 64-byte stack buffer | 3508 | 3550 | 3204 |
| `write`+`read`, 64-byte heap buffer | 3781 | 3858 | 3205 |
| `send`+`recvmsg`, heap iov | 3464 | 3375 | 2931 |
| `fstat` | 1163 | 1153 | 1077 |
| `write`, 4 KiB text, regular file (tmpfs) | 11542 | 5085 | 3501 |
| `write`, 4 KiB text, pipe | 10638 | 4075 | 2822 |
| `write`, 4 KiB of heap pointers and lengths, regular file | 623960 | 5259 | 3673 |
| the same to `/dev/null` (a device: every device variant applies) | 620522 | 624362 | 1757 |

A `write()` of 512 bytes or more to a file or pipe gets one `fstat` and no device walk (decided before the walk), unless its data holds no pointer-like word (see fd conditions). Small calls stay within 80 ns of master, with no extra syscall.

A range inside smash's arena is pinned in one step (`Hooks::pin_run`, `CompressorThread::pinWaitRun`): one fork-gate section for up to 64 pages, page locks still taken one at a time, instead of two gate entries per page. Pages whose settle failed then go through the same per-page read-touch and resettle as before. Counters are striped by thread.

## Not covered

- Calls a library makes to its own syscall functions (glibc internal `__read`; on macOS, calls inside one dylib), as before. Calls between libSystem's dylibs do go through the caller's stubs and are interposed: libsystem_c's stdio reaches the kernel with `read$NOCANCEL` / `write$NOCANCEL`, which the generated wrappers now cover along with every other `X$NOCANCEL` export whose `X` has a description (`SG_DARWIN_NC`, #186; agents/syscall-compat.md).
  For glibc stdio (src/linux_syscall_wrappers.cpp, "Buffered I/O"): a call that blocks (fgets on a pipe with no data yet, fputs into a full one) outlives the cold timeout, and touching the buffers on entry did not keep them resident: the buffer was reclaimed under the blocked call and the kernel's copy failed with EFAULT (clangd: "Transport error: Bad address"; `tests/stdio_blocked_read_test.cpp`). Now:
  - the FILE and its buffer, which glibc mallocs in `_IO_file_doallocate`, fopen (`__fopen_internal`), fdopen and popen, come from the system allocator (`fromStdioAllocSite`, smash_heap.h; the call sites are found by a probe at startup). Every stdio function, and exit()'s flush, then only ever hands the kernel memory smash does not compress;
  - an application buffer given to `setvbuf` / `setbuf` / `setbuffer` is pinned until `fclose`, `freopen`, the next `setvbuf` or `fcloseall` (`BufPins`; `model/SmashStdioBufPin.tla`);
  - the caller's memory that glibc passes to the kernel directly is pinned for the call (`CallerPin`; `model/SmashStdioPin.tla`): a `fread` of at least the buffer size, and output of at least the buffer size or to an unbuffered stream (`fwrite`, `fwrite_unlocked`, `fputs`, `fputs_unlocked`, `puts`, and the fortified `__fread_chk` / `__fread_unlocked_chk`). Not covered: glibc < 2.37's `vfprintf` passes a long `%s` argument down the same direct path (2.37+ copies through its own buffer).
  - **fail closed** when the probe does not find all three sites (fopen's FILE, its buffer, fdopen's FILE), with `SMASH_STDIO_SYSTEM_ALLOC=0`, or when a stream opened before the probe has its FILE or buffer in smash's heap (an `_IO_list_all` walk): the stdio wrappers then pin the stream's buffer for each call, allocating it first if the stream has none (`StreamPin`, `smash::stdioFallback()`; `model/SmashStdioFallback.tla`). The flag starts set and is decided at the constructors before the compressor starts; `SMASH_DEBUG=1` warns once when it stays on. When the probe succeeded each wrapper costs one load and a branch (the x86-64 test host: +0.6 to +0.9 ns per `fgetc` / `fputc` / `fgets`, about +0.5 ns on 41 ns per `fprintf`); with the fallback on, about +35 ns per call. Wrappers: the byte-stream readers (`fgetc`, `getc`, `getchar`, their `_unlocked` forms, `__uflow`, `__underflow`, `fgets*`, `__fgets_chk`, `fread*`, `getline`, `getdelim`, `getw`, the `scanf` family with its `__isoc99_` / `__isoc23_` forms) and writers (`fputc`, `putc`, `putchar`, their `_unlocked` forms, `__overflow`, `fputs*`, `puts`, `fwrite*`, `putw`, the `printf` family with `__printf_chk` and friends, `fflush(stream)`, and the final flush of `fclose` / `freopen`, done first under the pin so the pin never outlives the buffer the close frees). Not covered in the fallback: wide-character stdio, `fflush(NULL)`, `fcloseall` and `exit()`'s flush of every stream, the flush inside `fseek` / `fsetpos` / `rewind`, and libc's internal streams (`getpass`, `getpwent`, ...). Every name glibc defines `extern inline` or fortifies is defined under an asm label (clang rejects redefining those at -O).
  - the probe itself: smash's lean malloc path serves small allocations from the thread's call-site arena memo without the system-allocator check, so a memo entry for fopen's call site made before the probe (likely from `threadStackBase`'s `pthread_getattr_np`, which fopens /proc/self/maps) made the probe's FILE come from smash's heap, unrecorded. On master the probe missed fopen's FILE site in 19 of 60 starts of `/bin/echo` and 28 of 60 of the stdio test on the x86-64 test host. The probe now clears the thread's memo before and after it runs: 60 of 60 found all three sites (`test_stdio_probe_sites`).
- A thread that rebinds an fd number (close and reopen, dup2 onto it) while another thread's call on that number is between the guard's `fstat` and the kernel's fd lookup: the call reaches an object the guard did not classify (`model/SmashFdClass.tla`, `_percall_race_buggy`). The program is then racing its own call; under-pinning needs the new object to be a device whose variant follows pointers in the data.
- A device fd gets every device variant: a `write()` to `/dev/null` or a tty whose data holds a word pointing into smash memory still pins the range it names, as before.
- macOS MIG routines: excluded on the reasoning that their replies are copied out in user mode (not verified). This leaves `mach_vm_read_overwrite` / `vm_copy`-style calls, whose destination addresses the kernel writes, uncovered.
- Linux `timer_create` / `timer_gettime` / `timer_settime`: glibc's base version on x86-64 is an older ABI. Also `execl*` (variadic argv).

## Regression tests

`test_sysguard_*` on both platforms (`tests/sysguard_test.cpp`, `tests/sysguard_mac_test.cpp`):
- each case parks the memory on a compressed page first;
- every data case fails with `SMASH_SYSGUARD=0` except macOS `spawn_file_actions`, which passes without the guard, so it is not a negative control there;
- `bad_pointers` and `foreign_handler` check that nothing crashes.

`test_sysguard_fdcond_*` (Linux, `tests/sysguard_fdcond_test.cpp`): a 28-byte record naming a compressed 4 MiB heap block, written with `write()`:
- `write_file` (a regular file) and `write_pipe`: master restores 1024 of 1024 pages, the fix none; `_write_file_fdcond_off` (`SMASH_SYSGUARD_FDCOND=0`) must fail;
- `write_chr` (`/dev/null`): the device variants still apply (all 1024 restored on both);
- `sock_ioctl`: `ioctl(SIOCETHTOOL)` with `ifr_data` on a compressed page, which only the socket variant describes; `_sock_ioctl_noguard` must fail (EFAULT).

`test_symbol_versions` is the Linux export check.
