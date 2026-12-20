# What memory smash manages

smash compresses memory it knows about:
- **everything the program gets from `malloc`**;
- **private anonymous memory the program, or a library it bundles, maps itself.** This is on by default where smash reclaims pages through userfaultfd (Linux 6.8+).

The second is controlled by `SMASH_TRACK_EXTERNAL`:
- unset: the automatic choice above;
- `=1`: forces it on. On macOS and older kernels it then reclaims with `PROT_NONE`, which splits the process's memory map;
- `=0`: turns it off.

On Amazon Linux 2023, for example, the default 6.1 kernel gets the classic path, with external tracking off by default. The 6.12 kernel gets userfaultfd, with external tracking on. `smash doctor` and the `SMASH_REPORT` summary say which applies.

| Memory | Linux 6.8+ (default) | macOS, Linux < 6.8, or `SMASH_TRACK_EXTERNAL=0` | Verified |
|---|---|---|---|
| `malloc`'d objects ≤ 16 KB | compressed; passed to the system allocator with `SMASH_LARGE_ONLY=1` | same | CI tests + [RESULTS.md](RESULTS.md) |
| `malloc`'d objects > 16 KB | compressed | same | CI tests + [RESULTS.md](RESULTS.md) |
| Direct anonymous `mmap` / `sbrk` (private, read-write) | compressed through userfaultfd (no address-space fragmentation); `munmap`, `madvise`, `mprotect`, `mremap`, `MAP_FIXED` and `mlock` on it are handled | not compressed (`SMASH_TRACK_EXTERNAL=1` opts in) | `test_external_patterns`, `test_te_auto`. CI also runs every test with `SMASH_TRACK_EXTERNAL=1` forced on, on x86-64, arm64 and macOS. |
| A bundled allocator: Redis/Valkey built with jemalloc, mimalloc, gperftools tcmalloc | compressed, with no allocator-specific hooks: the allocator gets its memory from `mmap`/`sbrk`, which smash interposes | not compressed (it never calls `malloc`) | Valkey 9.1 + jemalloc (data checked with `DEBUG DIGEST`, `BGSAVE` and reload), mimalloc and tcmalloc test programs; [agents/external-tracking.md](../agents/external-tracking.md) |
| CPython small objects (obmalloc arenas, mapped with `mmap`) | compressed | not compressed | CPython 3.12 dict workload, same doc |
| Shared, file-backed, read-only, executable, locked, stack or hugetlbfs mappings | never (deliberately) | never | `test_external_patterns`, `test_external_mapping` |
| Memory the kernel or a device keeps using: io_uring fixed buffers, ranges the app registers with its own userfaultfd, `MADV_WIPEONFORK` / `MADV_DONTFORK` / guard ranges | not compressed once smash sees the registration (liburing, `ioctl`, `madvise`). A page pinned any other way is refused by the kernel's `UFFDIO_MOVE`, so smash never reclaims it. | not compressed if mapped directly; a `malloc`'d one is compressed (a pin is not detectable there) | `test_iouring_*`, `test_external_patterns` |
| Huge pools kept warm by the app, bigger than the 4 GiB tracking budget (e.g. a database buffer pool) | skipped with a one-time warning | never | — |
| Mappings made before smash loads, or with raw system calls the interposers can't see (e.g. MariaDB's `MAP_FIXED` buffer pool) | never | never | — |

## Garbage-collected runtimes

Garbage-collected runtimes (the JVM, Go, V8/Node) are not supported:
- the collector walks live objects on every cycle, so little stays cold;
- these runtimes install their own `SIGSEGV` handlers;
- they manage memory with system calls that bypass smash's interposers.

Compressing under a collector needs the collector's cooperation.

## External tracking: measured effect

Development measurements, on an AMD EPYC 9R14 host (AL2023, Linux 6.12, so external tracking is on). Five interleaved runs, default 10 s cold timeout. Each row compares RSS with external tracking on and off:

| Program | RSS reduction, tracking on | Tracking off |
|---|---|---|
| Valkey 9.1 with its bundled jemalloc, after a 3M-op fill | 85% | 0% |
| mimalloc and tcmalloc test programs | 93–94% | — |
| CPython 3.12 dict workload | 80–81% | 8% |

The paper workloads, which allocate through `malloc`, measure the same either way. The largest difference was RocksDB, at 85.8% against 85.4%.

Costs:
- **Fill time:** +6% for mimalloc, +11% for tcmalloc, +8–10% for CPython, and +0.2–0.6% for Valkey. The cost falls on programs that map a lot of memory quickly.
- **Peak RSS:** 2–3%.

[agents/external-tracking.md](../agents/external-tracking.md) has the numbers, what external tracking changes, and what it does not cover.
