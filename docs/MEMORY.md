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
| Raw `madvise`, `mremap` and `munmap` system calls on memory smash compresses (e.g. the Go runtime's discards) | handled: a discarded page reads zero, and a moved page keeps its data at its new address. libc `syscall()` calls go through smash's wrappers. | libc `syscall()` calls go through smash's wrappers. A Go executable's own mappings are not compressed. An inline-syscall `mremap` of compressed memory crashes. | `test_raw_discard`, `test_raw_mremap`, `test_go_scavenge` |
| Mappings made before smash loads, or with raw system calls the interposers can't see (e.g. MariaDB's `MAP_FIXED` buffer pool) | never | never | — |

## Java and Go

Java (HotSpot) and Go programs run correctly under smash, but a busy server saves little. A garbage collector touches live objects on every cycle, so the heap rarely stays cold. Measured: −1% to −5% while serving (+5–11% with Parallel GC and go-ycsb), and −34% to −56% when idle. For a busy JVM, heap tuning saves more. See [RESULTS.md](RESULTS.md#java-and-go-servers).

**Tested** on the x86-64 test host (Linux 6.12), with userfaultfd reclaim and with classic reclaim:
- **HotSpot, JDK 21 and 25.**
  - The G1, ZGC, Shenandoah, Parallel and Serial collectors, with a graph-building workload.
  - G1 with GC verification on, and Java Flight Recorder.
  - Stack overflows, NullPointerExceptions and JNI.
  - DaCapo h2 and sunflow, and Renaissance akka-uct, fj-kmeans and future-genetic.
  - A genuine JVM crash still writes its `hs_err` report, with the same exit status as without smash.
- **Go 1.26:**
  - go-ycsb driving SQLite, with `GOGC=10`;
  - `test_go_scavenge`, which fills, frees and scavenges the Go heap while smash compresses it.

**What smash manages there:**
- **HotSpot.**
  - It manages the JVM's own `malloc` memory.
  - On Linux 6.8+ it also compresses the Java heap. G1, Parallel, Serial and Shenandoah map it with libc `mmap`.
  - ZGC's heap is a shared memory-file mapping, which smash never compresses.
  - A single heap commit larger than the 4 GiB tracking budget is skipped.
- **Go built with cgo.**
  - The runtime maps its heap through libc and returns memory with a raw `madvise`.
  - On Linux 6.8+, smash compresses that heap and sees each raw discard through a userfaultfd `REMOVE` event, so freed memory reads back as zero, as Go expects.
  - Without userfaultfd (classic reclaim), smash leaves a Go executable's own mappings alone, because it could not see those discards. This guard does not detect a Go `c-shared` library loaded into a non-Go program.
- **Go built without cgo** maps memory with raw system calls, so smash never tracks its heap.

**What it took** (December 2026):
- the fault handler always runs on its own signal stack (#197);
- application signal masks can no longer block smash's faults (#199);
- raw discards (#200) and raw moves (#202) of compressed memory keep their data;
- `malloc` never returns a block on a compressed page (#201);
- signal chaining with the JVM's handlers can't loop, so a crash reaches the JVM's crash reporter (#203);
- a deadlock at thread start is gone (#196);
- classic reclaim no longer hangs when more than 128 threads are blocked in pthread waits, as in Renaissance akka-uct (#205).

Node and other runtimes have not been tested.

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
