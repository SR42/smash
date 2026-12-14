# smash

**smash** is a drop-in `malloc` replacement that finds the parts of your heap you aren't using and compresses them, so long-running services hold far less physical memory while idle or serving a small hot set.

by [Emery Berger](http://www.emeryberger.org), University of Massachusetts Amherst and Amazon Web Services

No code changes, no root and no kernel configuration: preload the library and go.

## Quick start

Requires a C++20 compiler (GCC 12+ or Clang 14+), CMake 3.15+, and network access on the first configure (to fetch [alloc8](https://github.com/emeryberger/alloc8), zstd and LZ4).

```bash
git clone https://github.com/emeryberger/smash && cd smash
cmake -B build && cmake --build build -j
build/bin/smash run --report -- ./your_server
```

`smash run` preloads the library (`LD_PRELOAD` on Linux, `DYLD_INSERT_LIBRARIES` on macOS) and starts your program. `--report` prints a summary when the program exits: peak memory and how far it dropped, how much was compressed and how well, and how long faults on compressed pages took. `cmake --install build --component smash --prefix ~/.local` installs `bin/smash` and `lib/libsmash.*`; `smash doctor` checks the setup. With a library downloaded from a [release](https://github.com/emeryberger/smash/releases), preload it directly (`LD_PRELOAD=/path/to/libsmash.so ./your_server`) or point the launcher at it with `SMASH_LIB`.

smash leaves a page alone until it has gone **10 seconds** without being touched, so a short test program that exits right away shows no change; the report then says why. That's intended: smash is built for services that stay up and leave most of their data idle. To see it act sooner, set `SMASH_COLD_TIMEOUT_SEC=2`.

On macOS, a downloaded dylib needs its quarantine flag cleared first (`xattr -d com.apple.quarantine libsmash-macos-arm64.dylib`). macOS also strips `DYLD_*` variables from SIP-protected system binaries, so smash applies to your own programs, not to `/bin` tools or `/usr/bin/python3`; `smash run` warns when that happens.

## Install

Every install method gives the same layout: `lib/libsmash.so` (`.dylib` on macOS), a `bin/smash` launcher that preloads it (`smash run -- ./your_server`), and headers in `include/smash/`. The Linux library is built on glibc 2.28, so it runs on Debian 11+, Ubuntu 20.04+, RHEL/Alma/Rocky 8+, Amazon Linux 2023 and Fedora. musl (Alpine) is not supported.

**Debian / Ubuntu, RHEL / Fedora / Amazon Linux.** Each [release](https://github.com/emeryberger/smash/releases) attaches `.deb` and `.rpm` packages for x86-64 and aarch64 (published from the first release cut after packaging landed). They install `/usr/lib/libsmash.so`, `/usr/bin/smash` and `/usr/bin/smash-estimate`:

```bash
tag=vX.Y.Z-alpha    # a release tag from the releases page (all are pre-releases so far,
                    # which GitHub's releases/latest/download/ URLs skip)
arch=$(uname -m)    # x86_64 or aarch64
curl -fLO https://github.com/emeryberger/smash/releases/download/$tag/smash-linux-$arch.deb
sudo apt install ./smash-linux-$arch.deb         # or: sudo dnf install ./smash-linux-$arch.rpm
smash run -- ./your_server                       # = LD_PRELOAD=/usr/lib/libsmash.so ./your_server
```

`smash-linux-$arch.tar.gz` holds the same files for unpacking anywhere without root.

**Docker.** `ghcr.io/emeryberger/smash` is a `FROM scratch` image that holds only `/smash/lib/libsmash.so` and `/smash/bin/smash`. Copy it into your own glibc-based image:

```dockerfile
FROM python:3.12-slim
COPY --from=ghcr.io/emeryberger/smash:latest /smash /opt/smash
ENV LD_PRELOAD=/opt/smash/lib/libsmash.so
```

Each release pushes `:<tag>` and moves `:latest`. See [packaging/docker/example/Dockerfile](packaging/docker/example/Dockerfile) for a full example (pin a release tag in place of `latest`).

**Homebrew (macOS).** The formula is [packaging/homebrew/smash.rb](packaging/homebrew/smash.rb). Homebrew only installs formulae from a tap, so put it in a local one. `--HEAD` builds from `master`; once a release has filled in the formula's tarball checksum, drop `--HEAD` to build that release:

```bash
brew tap-new --no-git $USER/local
curl -fsSL https://raw.githubusercontent.com/emeryberger/smash/master/packaging/homebrew/smash.rb \
  -o "$(brew --repo $USER/local)/Formula/smash.rb"
brew install --HEAD $USER/local/smash
```

On Apple Silicon the formula builds a fat arm64 + arm64e dylib, so it can also be loaded into arm64e processes.

**From source** (any platform; see Quick start for requirements):

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DSMASH_BUILD_TESTS=OFF
cmake --build build --target smash -j
sudo cmake --install build --prefix /usr/local
```

## What it does for real servers

Each workload fills its data, sits idle, then serves queries that touch only the newest 5% of the data. Out-of-the-box smash compared with glibc `malloc` and jemalloc, median of 3 runs:

| Workload | Peak RSS (glibc / jemalloc / smash) | Idle RSS (glibc → smash) | RSS while serving (glibc → smash) | Throughput vs glibc |
|---|---|---|---|---|
| SQLite (in-memory) | 487 / 569 / **405 MB** | 356 → **114 MB** (−68%) | 487 → **185 MB** (−62%) | 0.92× |
| RocksDB (block cache) | 279 / 411 / 298 MB | 274 → **42 MB** (−85%) | 280 → **61 MB** (−78%) | 0.98× |
| memcached | 290 / 298 / 314 MB | 290 → **31 MB** (−89%) | 290 → **50 MB** (−83%) | 1.03× |
| Redis | 264 / 275 / 288 MB | 264 → **116 MB** (−56%) | 264 → **116 MB** (−56%) | 0.94× |
| Redis, half the keys deleted | 264 / 274 / 293 MB | 264 → **92 MB** (−65%) | 264 → **92 MB** (−65%) | 0.99× |

How to read it:
- **Idle and serving memory drop by 56% to almost 90%.** The cold data is compressed, and it stays compressed while the hot 5% is served. SQLite's serving memory grows because its workload keeps inserting rows; glibc grows by more over the same phase.
- **Peak memory is roughly a wash.** During a fast fill everything is hot, so there is little to compress yet. On SQLite smash's peak is 17% *below* glibc's, because its size classes fit SQLite's ~4.4 KB pages more tightly; on the others it is 7–11% above glibc's (allocator overhead during the fill, plus a capped amount of compression in flight). jemalloc's peak is higher than both on SQLite and RocksDB. If you size machines by peak, allow about 10% headroom over glibc. Two opt-in switches lower the peak: `SMASH_PEAK_GUARD=1` keeps a wave of compression from rising above the process's own high-water mark, and `SMASH_EAGER_FILL=1` compresses the pages of a bulk load that are written once without waiting for the cold timeout; see [docs/PEAK.md](docs/PEAK.md).
- **Throughput stays within 8% of glibc.** The first touch of a compressed page costs a decompression (on the order of 100 µs); after that the page is ordinary memory.
- **Redis gains the least.** `redis-benchmark` fills values with random text, which compresses to only about 40% of its size. Real data usually compresses better.

Measured on an AWS c7a.2xlarge (AMD EPYC 9R14, 8 vCPUs, 16 GB, Ubuntu 22.04, Linux 6.8) with `bench/run_paper_experiments.py`, which runs `SMASH_COLD_TIMEOUT_SEC=1` so the runs stay short. With the default 10 s, expect the same idle numbers about 10 seconds later. These are upstream's measurements of upstream's defaults, which include TAP placement and the `userfaultfd` restore path; they have not been repeated on this branch.

## Why it works out of the box

The defaults are the tuned configuration. Each one targets a way a compressing allocator usually goes wrong:

- **Only cold data is compressed.** smash tracks every page and compresses one only after it has gone untouched for the cold timeout. A page that stays in use is never compressed, so the hot path pays nothing.
- **Tracking is cheap.** Writes are tracked with the kernel's soft-dirty bits or `userfaultfd` write-protection where the kernel has one of them, with no setup, and with `mprotect`-based tracking elsewhere (and on macOS). A page that is read all the time and never written is watched for reads before it is compressed. The optional `smash-idled` helper (below) adds exact read tracking. A compressed page that gets touched comes back through smash's fault handler. (Upstream also restores through `userfaultfd` on Linux 6.8+; this branch does not have that mode yet.)
- **A page is released only after it proves it is cold.** smash first compresses a copy and keeps the original page for about a second. If the program writes to it in that window, the copy is discarded and nothing is lost. Redis, for example, updates an object's LRU field on every read.
- **New objects can be kept off cold pages.** With `SMASH_AGE_ORDER=3`, temperature-aware placement (TAP) never puts a new object into a free slot on a cold page; it uses a warm or empty page instead, so cold pages stay cold and stay compressed. It is the default upstream and opt-in on this branch, because it is a trade: with overwrites on a hot 5% of a Redis keyspace it lowered memory by a fifth, with overwrites spread over all keys it raised memory and CPU time.
- **Similar data lands together.** Allocations from the same call site share an arena, so pages hold similar objects. That compresses better and makes each page's compressibility predictable.
- **Incompressible pages are skipped.** A return-on-investment check compares each page group's observed compression ratio and CPU cost against how long the page has been idle. Data that won't shrink is left alone. Compression uses zstd level 1.
- **It stays out of the way.** The compressor sizes its worker pool by its own load and backs off when the CPU is busy. It also budgets the number of memory mappings it creates, so it never runs into the kernel's `vm.max_map_count` limit.

## When to use it, and when not

**Good fits:** long-running services with a large heap where most data sits idle at any moment, such as caches, in-memory databases, key-value stores, and services with big lookup tables or session state.

**Poor fits:**
- **Short-lived processes** (compilers, batch jobs) finish before anything goes cold.
- **Memory that is constantly in use**, where nothing is ever cold, gains nothing.
- **Workloads that must not exceed a memory cap at their peak.** smash lowers steady-state memory; its peak can be up to about 10% above glibc's.

### What memory does smash manage?

smash can only compress memory it knows about. By default that is everything the program gets from `malloc`; memory the program, or a library it bundles, maps itself needs `SMASH_TRACK_EXTERNAL=1`.

| Memory | Default | `SMASH_TRACK_EXTERNAL=1` |
|---|---|---|
| `malloc`'d objects up to 16 KB | compressed (full mode); passed to the system allocator with `SMASH_LARGE_ONLY=1` | same |
| `malloc`'d blocks of 1 MiB and more | compressed in both modes | same |
| `malloc`'d blocks between 16 KB and 1 MiB | not compressed, unless `SMASH_MID_BINS=1` or a lower `SMASH_LARGE_ALLOC_VM_THRESHOLD` | same |
| Anonymous memory mapped directly (`mmap`, `sbrk`; private, read-write) | not compressed | compressed; `munmap`, `madvise`, `mprotect`, `mremap`, `MAP_FIXED` and `mlock` on it are handled |
| A bundled allocator: Redis or Valkey built with jemalloc, mimalloc, gperftools tcmalloc | not compressed (it never calls `malloc`) | compressed, with no allocator-specific hooks: the allocator gets its memory from `mmap` or `sbrk` |
| CPython small objects (obmalloc arenas, mapped with `mmap`) | not compressed | compressed |
| Shared, file-backed, read-only, executable, locked, stack or hugetlbfs mappings | never | never, deliberately |
| One mapping larger than the 4 GiB tracking budget (a database buffer pool) | never | skipped, with one warning |
| Mappings made with raw system calls or before smash loads (the Go runtime) | never | never: the interposers cannot see them |
| Garbage-collected heaps (JVM, Go, V8/Node) | out of scope | out of scope |

A garbage collector defeats page-level compression by itself: it walks live objects every cycle, so little stays cold, and it installs its own `SIGSEGV` handlers. Compressing under a collector needs the collector's cooperation.

`SMASH_TRACK_EXTERNAL` is opt-in. [agents/external-tracking.md](agents/external-tracking.md) has what it changes, what it does not cover, and why it is not the default.

### smash and zswap

Linux's zswap also compresses memory, but only *reactively*: it compresses pages the kernel has decided to evict, which happens under memory pressure. On a server with spare RAM, zswap does nothing, and idle heap data stays resident. smash compresses idle data *proactively*, with no pressure, no swap device and no system configuration.

Under a tight cgroup memory limit the picture is mixed. smash's compressed data lives in the process and counts against the cgroup. zswap cannot compress it again, so when the kernel reclaims it, it goes to the swap device, and reaching it then costs a disk read and a decompression. In a container smash finds the cgroup's limit and, as memory runs short, keeps its compressed data out of reclaim's way and leaves pages the kernel has already swapped out to the kernel (`SMASH_CGROUP`, on by itself when there is a limit; [agents/containers.md](agents/containers.md) has the measurements, which are upstream's and have not been repeated on this branch: there, inside the same cap as glibc with zswap, SQLite used a quarter less memory at the same throughput with a cold-read p99 17 % lower, 22 % with `SMASH_CGROUP_WARM_MS=20`, which is off unless set here). Earlier measurements had smash ahead on memcached and zswap ahead on SQLite and Redis inside a tight cap. Those numbers predate the current defaults and are being re-measured; see [docs/ZSWAP.md](docs/ZSWAP.md).

## Deploying safely, and backing out

smash can be switched off inside a running process, by hand or by itself, without a restart.

- **Kill switch.** `smash_disable()` (C API), a signal you choose (`SMASH_DISABLE_SIGNAL=SIGUSR1`), or a control file (`SMASH_CONTROL_FILE=/run/myapp/smash`, write `disable`) stops compression, decompresses every compressed page back in place and removes every page protection smash applied. The process keeps running with smash as a plain allocator, and smash causes no further page faults. `smash_enable()`, `SMASH_ENABLE_SIGNAL` or writing `enable` turns it back on. `SMASH_START_DISABLED=1` starts a process with compression off, to be enabled later. No signal is taken unless you name one.
- **Watchdog.** With `SMASH_WATCHDOG_FAULT_RATE=N` (faults per second that had to decompress a page, averaged over `SMASH_WATCHDOG_WINDOW` seconds) or `SMASH_WATCHDOG_P99_US=N` (the 99th percentile of the time such a fault takes), smash switches itself off when the limit is exceeded and prints one line to stderr saying why. With `SMASH_WATCHDOG_DECOMP_FAIL=N` it also does so after N failed decompressions. All three are off by default, and a trip stays off until something enables smash again.
- **Refault budget.** `SMASH_MAX_FAULT_RATE=N` adapts instead of switching off. While smash's faults average more than N per second, it waits longer before it compresses a page, in proportion to how far over the budget it is; once they are under half the budget, the wait halves. Under a read storm that causes about 340 faults per second with no budget, a budget of 200 held 120 to 180 and a budget of 50 held 46.
- **Status.** `smash_safety_status()` reports whether smash is off, how many pages are compressed, fault counts and rates, the current cold threshold and the reason for the last switch-off. The stats line (`SMASH_STATS_SIGNAL=1`) has the same fields.

How it works, how it differs from upstream's, and what is not covered: [agents/safety.md](agents/safety.md).

## Will smash help me?

Two ways to find out before running it for real:

- **`smash-estimate <pid>`** (Linux, built with smash): attaches to a running process, with no preload and
  no restart. It watches which anonymous pages stay idle for a window (default 10 s), compresses a
  sample of them the way smash would, and prints the projected RSS reduction with a confidence
  interval, per mapping, with notes on which memory smash manages. It never writes the target's
  memory. Reading page contents needs ptrace access (root, or launch the program through it:
  `smash-estimate -- ./your_server`).
- **`SMASH_MODE=observe`**: run with smash preloaded as a dry run. Cold pages are found and
  compressed as usual, but every result is thrown away: no page is dropped, protected against
  reads, or changed. It reports the projected saving, a histogram of compression ratios and the
  rate at which a real run would have faulted pages back, on stderr and, with
  `SMASH_OBSERVE_REPORT=path`, as JSON. It still uses smash's allocator, so add
  `SMASH_LARGE_ONLY=1` for the smallest change. Without root it cannot see which pages are read; it
  counts how many are (the kernel's referenced bits) and holds that many back.

Against real runs here (development numbers, three rounds each, 25 s into each benchmark's serving
phase): `smash-estimate --window 21 --points 7` was within 1 point on the SQLite benchmark (53.3 %
projected, 52.5 % measured) and on memcached (62.5 %, 61.5 %), and 17 points low on an
`std::unordered_map` workload (43.1 %, 60.1 %), where smash's own layout keeps fewer pages hot than
glibc's. Observe mode was 2.0, 1.5 and 0.5 points high on the same three. See
[agents/estimator.md](agents/estimator.md) for what each does and does not capture.

**Formal models.** `model/` holds upstream's TLA+ models and Lean 4 proofs of the page state machine
and of races that caused real bugs: a restore against a third thread, `fork()` against a restore in
flight, the snapshot under deferred reclaim, the fork pause. They are upstream's and describe
upstream's code. They have not been run on this branch, and they do not cover what differs here (the
read check's arming, the release that takes no page lock, the kill switch, the thread id as a page
lock's token, the userfaultfd MOVE path, which this branch does not have). No proof ties the C++ to
the models, there or here. See [model/README.md](model/README.md).

## Options worth knowing

Everything below is optional; the defaults are what the results above use.

| Variable (`smash run` flag) | What it does |
|---|---|
| `SMASH_PROFILE=latency\|balanced\|memory` (`--profile`) | One knob for the tuning variables. `memory` compresses sooner (2 s) and keeps less freed memory resident; `latency` waits 30 s and runs the compressor at idle priority. `balanced` is the default. |
| `SMASH_COLD_TIMEOUT_SEC=N` | Seconds a page must sit untouched before it is compressed (default 10). Overrides the profile. |
| `SMASH_MODE=observe` | Dry run: find and compress cold pages but throw the result away, and report the projected saving instead (`SMASH_OBSERVE_REPORT=path` for JSON, `SMASH_OBSERVE_INTERVAL=N` seconds between reports). See "Will smash help me?" above. |
| `SMASH_LARGE_ONLY=1` (`--large-only`) | Only manage allocations over 16 KB and pass small ones to the system allocator. For runtimes with their own small-object allocator, such as Python 3.13+. |
| `SMASH_MODE=compress_only` | Don't replace `malloc` at all; just compress cold heap pages, whichever allocator owns them. For programs linked against jemalloc or tcmalloc. |
| `SMASH_TRACK_EXTERNAL=1` | Also compress private anonymous memory the program maps itself (`mmap`, `sbrk`): how smash reaches a bundled jemalloc, mimalloc or tcmalloc, or CPython's arenas. Opt-in; see "What memory does smash manage?" above. |
| `SMASH_REPORT=1\|path` (`--report`) | Print a summary at exit. A program that closes stderr as it exits (GNU coreutils do) needs the path form. |
| `SMASH_METRICS_FILE=path` (`--metrics`) | Keep a Prometheus-format metrics file up to date (every 10 s), for node_exporter's textfile collector. No network port is opened. |
| `SMASH_DISABLE_SIGNAL=SIG` / `SMASH_CONTROL_FILE=path` | Kill switch: a signal or a file (`disable` / `enable`) that turns compression off and restores every page, or back on. See "Deploying safely" above. |
| `SMASH_WATCHDOG_FAULT_RATE=N` / `SMASH_MAX_FAULT_RATE=N` | Switch compression off when smash's faults exceed N/s, or wait longer before compressing so that they stay under N/s. |
| `SMASH_CGROUP=0` | Switch off what smash does differently under a container's memory limit (cgroup v2). `SMASH_CGROUP=1` prints what limit it found. |
| `SMASH_AGE_ORDER=3` | Temperature-aware placement (see above). Off unless set. |
| `SMASH_CODEC=lz4` | Compress with LZ4 instead of zstd level 1 (faster, lower ratio). |

Every other variable (tuning, compatibility and diagnostics) is in [docs/CONFIGURATION.md](docs/CONFIGURATION.md).

**Optional: exact read tracking on Linux.** The build also produces `smash-idled`, a small root helper that gives smash processes read tracking through the kernel's idle-page bitmap. smash connects to it automatically when it is running. It serves only the process that started it, plus that process's children:

```bash
sudo build/smash-idled &      # serves the shell that launched it and its children
LD_PRELOAD=$PWD/build/libsmash.so ./your_server
```

**Optional API.** Programs can also give hints directly:

```c
#include <smash/smash.h>
smash_hint_cold(ptr, size);   // done with it: compressed within a few seconds, not after the cold timeout
smash_hint_hot(ptr, size);    // about to use it: decompress now (not counted as faults), start its cold wait again
struct SmashStats s; smash_get_stats(&s);   // s.compressed_bytes, s.stored_bytes, ...
smash_disable();              // stop compressing, restore every page
smash_enable();               // resume
struct SmashSafetyStatus st; smash_safety_status(&st);

void* buf = malloc_numa(1, 64 << 20);  // 64 MiB bound to NUMA node 1; free() as usual
```

`malloc_numa(node, size)` binds the block with `MPOL_BIND | MPOL_F_STATIC_NODES`: its pages come only from `node`, and on a host with two or more memory nodes they are compressed by threads pinned to that node into a store bound to it.

## How it works

1. **Allocation.** smash interposes on `malloc`/`free` through [alloc8](https://github.com/emeryberger/alloc8). Objects up to 16 KB live in size-classed slabs; larger ones get their own pages. All of it comes from one large virtual-memory reservation, so smash can track every page.
2. **Tracking.** A background thread runs once a second and records which pages were written or read since the last pass.
3. **Compression.** Pages that stay cold past the timeout, and that are worth it, are compressed into a separate store. Their physical memory is then returned to the kernel (`MADV_DONTNEED` on Linux, `MADV_FREE_REUSABLE` on macOS).
4. **Decompression.** When the program touches a compressed page, a fault handler restores it before the access completes. The program never sees the difference.

## More

- [docs/CONFIGURATION.md](docs/CONFIGURATION.md): every environment variable and build-time constant.
- [docs/DEVELOPING.md](docs/DEVELOPING.md): building tests and benchmarks, competing allocators, reproducing the paper results, and architecture notes.
- [docs/ZSWAP.md](docs/ZSWAP.md): the earlier smash-vs-zswap measurements.

## License

Licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE).
