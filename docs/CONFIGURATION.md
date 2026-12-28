# Configuring smash

smash needs no configuration: the defaults are the tuned settings. Everything here is for special cases, experiments and diagnosis.

This page lists the variables most users meet. Every variable and constant this branch reads, with the measurements behind them, is in [agents/config.md](../agents/config.md).

All runtime behavior is controlled by `SMASH_*` environment variables, read once at process start. Compile-time constants live in [`include/smash/config.h`](../include/smash/config.h).

## Profiles

`SMASH_PROFILE=latency|balanced|memory` sets defaults for several of the variables below at once. A variable you set explicitly always wins over the profile. `balanced` is the built-in behaviour; leaving `SMASH_PROFILE` unset is the same, and so is a name smash does not know (it says so at start).

| Variable | latency | balanced | memory |
|---|---|---|---|
| `SMASH_COLD_TIMEOUT_SEC` | 30 | 10 | 2 |
| `SMASH_COMPRESSOR_IDLE` | 1 | off | off |
| `SMASH_EMPTY_RESIDENT_MB` | RAM/32 | RAM/32 | 64 |

The reasoning behind each value is in [agents/config.md](../agents/config.md), under `SMASH_PROFILE`. A profile's cold timeout is a timeout like any other: it moves the floor and leaves the cost model as it is.

## Modes

Pick at most one; otherwise smash runs in full mode (it is the program's `malloc`).

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_MODE=compress_only` | unset | Track and compress heap pages without replacing `malloc`, for programs with their own allocator (jemalloc, tcmalloc, …). Pages are found through `/proc/self/maps` (Linux) or `vm_region` (macOS). |
| `SMASH_MODE=observe` | unset | Dry run: cold pages are found and compressed as usual, but every result is thrown away. No page is protected against reads, dropped or changed; smash reports what a real run would have saved and how often it would have faulted. Still uses smash's allocator (add `SMASH_LARGE_ONLY=1` for the smallest change). See [agents/estimator.md](../agents/estimator.md). |
| `SMASH_OBSERVE_REPORT=path` | unset | With `SMASH_MODE=observe`: also write the projection as JSON to `path`, replaced at every report and at exit. The path belongs to the first process that writes it; a fork child and any other process with the same setting write `path.<pid>` (see [Output files](#output-files-and-multiple-processes)). |
| `SMASH_OBSERVE_INTERVAL=N` | 10 | With `SMASH_MODE=observe`: seconds between reports on stderr. `0` reports only at exit. |
| `SMASH_OBSERVE_REFERENCED=0` | on | With `SMASH_MODE=observe` on Linux, without root: do not read and clear the kernel's referenced bits. With them the dry run knows how many pages are read without being written and holds that many back from the projected saving; clearing them (every 2 s, the whole process) changes no data, but makes the process's pages look older to the kernel under memory pressure, and costs about 14 ms of CPU per GiB of resident memory each time. Off, memory that is read often and never written counts as saved. |
| `SMASH_LARGE_ONLY=1` | unset | Pass allocations of 16 KB or less to the system allocator; only larger ones go through smash. For runtimes with an optimized small-object allocator (Python 3.13+ uses mimalloc). |
| `SMASH_LARGE_ONLY_THRESHOLD=N` | 16384 | The small/large cutoff in bytes when `SMASH_LARGE_ONLY=1`. |
| `SMASH_LARGE_ONLY_DIRECT=1` | unset | With `SMASH_LARGE_ONLY=1`: hand small blocks straight to the system allocator instead of through smash's general path (about 16 ns instead of 26 for a `free` and a `malloc`, 12 with glibc alone). Which blocks are smash's does not change. For programs that allocate many small objects. |
| `SMASH_LARGE_STAGGER=1` | unset | Start each compressible block (1 MiB and up) at a different offset in its first page instead of on the page boundary. For programs whose loops walk several large arrays at once, such as numerical solvers. Costs one page per block at most. |
| `SMASH_PURGE_UNIT_KIB=N` | unset | With `SMASH_SUBARENAS=1`: return freed large-block memory to the system only in whole aligned pieces of N KiB. `2048` keeps huge pages in one piece (use with `SMASH_THP=1`); smaller leftovers stay resident, within `SMASH_DIRTY_MAX_MIB`. |
| `SMASH_TRACK_EXTERNAL=1` | unset | Also track private anonymous `PROT_READ\|PROT_WRITE` memory the program maps itself (`mmap`, `sbrk`; `mach_vm_allocate`/`vm_allocate` on macOS), so the compressor sees it. This is how smash reaches a bundled allocator (jemalloc, mimalloc, tcmalloc) or CPython's obmalloc arenas. Shared, file-backed, read-only, executable, locked, stack and hugetlb mappings are never tracked; `munmap`, `madvise`, `mprotect`, `mremap` and `mlock` on tracked memory are handled. Up to 4 GiB tracked at a time. Opt-in; see [agents/external-tracking.md](../agents/external-tracking.md). |
| `SMASH_PREFETCH=adaptive\|fixed\|off` | adaptive | What a fault on a compressed page brings back besides that page. `adaptive`: nothing for a lone access; along a run of faults that looks like a scan, the pages ahead of it (2, then 4, then `SMASH_PREFETCH_MAX`). `fixed`: `SMASH_PREFETCH_WINDOW` pages on each side of every fault. `off`: nothing. |
| `SMASH_PREFETCH_MAX=N` | 8 | Adaptive: the most pages restored ahead of a scan per fault (at most 64). |
| `SMASH_PREFETCH_WINDOW=N` | 2 | Fixed: pages on each side of a fault (at most 64). `0` switches prefetch off under every policy. |
| `SMASH_PREFETCH_SPECULATE=0` | on | Adaptive: do not give lone faults the fixed window in size classes whose faults usually come in adjacent pairs. |
| `SMASH_PREFETCH_SPAN_ONLY=1` | unset | Adaptive: a scan's read-ahead stops at the end of its block instead of going on into the next. |
| `SMASH_PREFETCH_FAST_RECOMPRESS=0` | on | A page that was brought back ahead of need and not seen used since waits its bucket's back-off before it is compressed again, like any page, instead of only the cold timeout. |
| `SMASH_PREFETCH_STREAM_SEEN=0` | on | Adaptive: do not count the pages a scan was read ahead of and has passed as used. Leave it on: without it a heap that is scanned again and again is compressed again before every scan. |
| `SMASH_RETENTION=breakeven` | off | Size each page's window (the row below) from a price instead of a fixed 8 seconds: a page read again sooner than its break-even time, when the memory it saved has paid for the CPU of compressing it and bringing it back, waits longer before its next compression. `SMASH_RETENTION_PRICE` (default 0.5) is how many CPU-seconds one GiB held uncompressed for one second is worth; lower trades memory for CPU. Never shorter than the row below. See [ADAPTIVE_RETENTION.md](ADAPTIVE_RETENTION.md), whose measurements are upstream's. |
| `SMASH_THRASH_WINDOW_TICKS=N` | 8 | A page that is read again after it was compressed waits longer before its next compression only if it had been compressed for fewer than N seconds. `0`: it always waits longer. |
| `SMASH_WAIT_PIN=0` | on | Do not keep the pages under a mutex, condition variable, rwlock, barrier or semaphore accessible while a thread is blocked on it. Leave it on: without it a blocked thread whose wait is interrupted (a signal, a debugger attaching, `SIGSTOP`) on memory that has gone cold aborts the process. |
| `SMASH_WAIT_SCAN=0` | on | Do not look, once a tick, for threads blocked on a futex outside the pthread functions (an inline system call, libc's internal locks, a robust mutex whose holder may die) to keep those pages accessible. Leave it on; it costs about 10 µs per thread per scan and spaces itself out in a process with many threads. `SMASH_WAIT_PIN=0` switches it off too. |

## When pages are compressed

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_COLD_TIMEOUT_SEC=N` | 10 | Seconds a page must go untouched before it can be compressed (at most 254). The main time/space dial. It sets this floor and nothing else: the cost model decides the same way whether the timeout is the default or was set. A CPU-pressure cap can raise it on a busy machine. |
| `SMASH_COLD_TICKS=N` | 10 | The same threshold in compressor ticks (one per second); used when `SMASH_COLD_TIMEOUT_SEC` is unset. |
| `SMASH_ROI_THRESHOLD=N` | 1024 | Bytes saved per microsecond of compression CPU a page group must offer to be compressed. `0` switches the check off: every page past the cold timeout goes to the codec. |
| `SMASH_MIN_COMPRESS_RATIO=F` | 0.75 | Keep a compressed page only if it shrinks to less than `F` of its size. |
| `SMASH_RECOMPRESS_BACKOFF=0` | on | Disable the back-off for page groups that keep getting decompressed and recompressed (ablation switch). |

## Tracking and reclaim

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_WRITE_TRACK=auto\|softdirty\|uffd\|none\|idle\|yt` | auto | How writes are detected. `auto` tests soft-dirty and `userfaultfd` write-protection and takes what works; `idle` and `yt` (root) read the kernel's accessed bit instead and protect nothing. Upstream's `SMASH_UFFD` (restore through `userfaultfd`, Linux 6.8+) is not on this branch yet. |
| `SMASH_READ_CHECK=0` | on | Skip the read check: compress a page that has gone unwritten without first watching it for reads. |
| `SMASH_READ_CHECK_TICKS=N` | 1 | Under a tracker that sees only writes and without `smash-idled`, how many ticks a cold candidate page stays protected to catch reads before it is compressed (1–60). |
| `SMASH_DEFERRED_RECLAIM=0` | on | Release a page's memory as soon as it is compressed, instead of keeping the original until it is confirmed unwritten. Off is not recommended: the immediate path can deadlock with concurrent faults. |
| `SMASH_DEFERRED_RECLAIM_DELAY=N` | 1 | Ticks a compressed page's original is kept before its memory is released. A write in that window discards the compressed copy. |
| `SMASH_SHADOW_CAP_DIV=N` | 8 | While originals are kept, their compressed copies are extra memory: at most 1/N of the heap (at least 4 MB) may be in that state at once, which bounds how far memory rises above its level when a whole heap goes cold together. `0` removes the cap. |
| `SMASH_AGE_ORDER=N` | unset | Placement policy; none unless set (upstream defaults to `3`). `3` is temperature-aware placement (TAP): never fill a free slot on a cold page. `1`, `2` and `4` are experimental alternatives. |
| `SMASH_EMPTY_RESIDENT_MB=N` | RAM/32 (64 MB–1 GB) | How much memory in fully empty spans to keep resident for reuse before returning it to the kernel. |
| `SMASH_NUM_ARENAS=N` | from CPU count | Number of call-site arenas (a power of 2). |

`smash-idled`, built on Linux alongside the library, is a small root helper that gives smash processes exact read tracking from the kernel's idle-page bitmap. smash connects to it automatically. Run it as `sudo build/smash-idled`; it serves only the process that launched it (or the shell behind `sudo`) and that process's descendants. See [`tools/smash_idled.cpp`](../tools/smash_idled.cpp) for its options and safety rules.

## Compressor thread

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_DEFER_PHASES_MS=N` | 0 | Don't compress or protect pages for the first N ms. For programs that set up IPC buffers in heap memory at startup (Firefox: 30000). |
| `SMASH_NO_MONITOR=1` | unset | Never write-protect pages for access tracking. Trades accuracy for compatibility with code that checks page protection synchronously. |
| `SMASH_CPU_PRESSURE_CAP=0` | on | Let the compressor scale up its workers even when the CPU is saturated. |
| `SMASH_NO_COMPRESSOR=1` | unset | Run as a plain allocator with no compression (diagnostic). |
| `SMASH_COMPRESSOR_IDLE=1` | unset | Run the compressor threads at `SCHED_IDLE` (Linux), so they only use otherwise-idle CPU. Set by `SMASH_PROFILE=latency`. Not for a host that is always saturated: a compressor thread left off the CPU can hold a lock a faulting thread needs. |
| `SMASH_EAGER_ZERO=1` | unset | Zero memory on `malloc` instead of in the background after `free`. For programs that wrongly assume `malloc` returns zeroed memory. |

## Calibration

At startup smash measures compression speed on this machine to feed its cost model.

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_CALIBRATE=always\|never` | auto | Force or skip startup calibration. |
| `SMASH_CALIBRATION_FILE=path` | unset | Save calibration results and reuse them on later runs (faster startup). Saved through a temp file and `rename`, so processes that calibrate at the same time each replace the file whole. See [Output files](#output-files-and-multiple-processes). |
| `SMASH_FAST_COMP_MBS_HI/LO`, `SMASH_FAST_DECOMP_MBS_HI/LO` | calibrated | Override the measured compression/decompression speed (MB/s) for highly and poorly compressible pages. |

## Safety: kill switch, watchdog, refault budget

See [agents/safety.md](../agents/safety.md) for the mechanism and what it guarantees.

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_DISABLE_SIGNAL=SIG` | unset | Signal (`SIGUSR1`, `SIGUSR2`, `SIGHUP`, `SIGWINCH`, `SIGRTMIN+n`, `SIGRTMAX-n`, or a number) that switches compression off and restores every page. Other names, fault signals and the stats signal are refused with a warning on stderr. |
| `SMASH_ENABLE_SIGNAL=SIG` | unset | Signal that switches compression back on. Must differ from the disable signal. |
| `SMASH_CONTROL_FILE=path` | unset | Read once a second; a change of its first word to `disable`/`off`/`0` or `enable`/`on`/`1` switches compression off or on. |
| `SMASH_START_DISABLED=1` | unset | Start with compression off (enable later by API, signal or control file). |
| `SMASH_WATCHDOG_FAULT_RATE=N` | off | Switch compression off when the faults that decompress a page, averaged over the window, exceed N per second. |
| `SMASH_WATCHDOG_P99_US=N` | off | Switch compression off when the p99 of the time such a fault takes exceeds N µs for the whole window (ticks with fewer than `SMASH_WATCHDOG_MIN_SAMPLES`=20 faults are ignored). |
| `SMASH_WATCHDOG_DECOMP_FAIL=N` | off | Switch compression off after N failed decompressions. |
| `SMASH_WATCHDOG_WINDOW=N` | 5 | The watchdog's window in ticks (seconds), 1..120. |
| `SMASH_MAX_FAULT_RATE=N` | off | Refault budget. Once per page cycle (the cold threshold plus 4 s): if the faults averaged more than N per second, the cold threshold grows by the factor they were over (a quarter at least, up to 254 s); under N/2 it halves. |

C API (`include/smash/smash.h`): `smash_disable()`, `smash_enable()`, `smash_safety_status()`.

## Peak memory

Both are off unless set. See [PEAK.md](PEAK.md).

| Variable | Default | What it does |
|---|---|---|
| `SMASH_EAGER_FILL=1` | off | During a bulk load (the heap growing by 4 MiB or 1/64 of itself per second), a page that has gone one second unwritten is treated as cold at once instead of after the cold threshold. For loads that write their data once. |
| `SMASH_EAGER_FILL_TAIL=N` | 1 | Seconds eager fill stays on after the heap stops growing (0..60). |
| `SMASH_PEAK_GUARD=1` | off | When much memory goes cold at once, compress only as fast as keeps the process under its own peak (`VmHWM`), at least 4 MiB of compressed data a second. |

## Containers (cgroup v2 memory limits)

At start smash looks for a memory limit on the process's cgroup and its ancestors. With none, nothing here applies.

| Variable | Default | What it does |
|---|---|---|
| `SMASH_CGROUP=0\|1` | unset | Unset: the policy is on when a limit is found. `0`: off. `1`: on, and one line on stderr says what was found. |
| `SMASH_CGROUP_HEADROOM_PCT=N` | 10 | Headroom, in percent of the limit, under which pages the kernel has swapped out are no longer compressed. The critical level is 3/10 of it. |
| `SMASH_CGROUP_PSI_PCT=N` | 10 | The cgroup's PSI memory `some avg10`, in percent, that counts as critical whatever the headroom. |
| `SMASH_CGROUP_WARM=0` | on | Do not keep the compressed data's pages young (under 25 % headroom smash reads one byte of each such page that is in memory, once a second, so that reclaim takes other pages). |
| `SMASH_CGROUP_SWAPIN=0` | on | Do not ask swapped-out pages of compressed data back (`MADV_WILLNEED`) while there is room. |
| `SMASH_CGROUP_SKIP_SWAPPED=0\|1\|2` | 2 | Pages the kernel has swapped out: `2` leaves them alone whenever a limit is found, `1` only while memory is short, `0` compresses them like any other. |
| `SMASH_CGROUP_WARM_MS=N` | 0 (off) | While memory is short, also keep the compressed data's pages young every N ms between ticks. For a container with swap that runs at its limit; costs up to a tenth of a CPU while it acts. |
| `SMASH_CGROUP_ROOT=dir` | unset | Take `dir` as the process's cgroup directory (tests). |

## Diagnostics

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_BANNER=1` | unset | Print a line when smash loads, to confirm the preload took effect (useful for multi-process programs). |
| `SMASH_REPORT=1\|path` | unset | Print a human-readable summary at normal exit: peak RSS and the deepest drop below it, bytes managed and compressed, compression ratio, decompression-fault count and service-time p50/p99, compressor CPU, and a hint when nothing was compressed. `1` writes to stderr; a path is appended to (`O_APPEND`, one write per report, each headed `[smash report] pid=N`), with `%p` replaced by the pid (each forked child reports for itself, from its fork on). Use a path for a program that closes stderr while exiting, as GNU coreutils do: the report is written after that. A process that ends in `_exit` or by a signal prints none. |
| `SMASH_METRICS_FILE=path` | unset | Write metrics in the Prometheus text format to `path` (`%p` becomes the pid), replacing it atomically through a temp file and `rename`. Without `%p` the path belongs to the first process that writes it; any other process with the same setting (a fork child that starts threads, a preloaded helper such as `sh` or `redis-cli`) writes `path.<pid>` instead of replacing the owner's file. See [Output files](#output-files-and-multiple-processes). Point node_exporter's textfile collector at the directory (the file name must end in `.prom`). No network listener. Metrics: `smash_info`, `smash_config_*`, RSS, managed/compressed/store bytes, compressions, ratio-gate rejects, tracking faults, compressor CPU seconds and the `smash_fault_service_seconds` histogram (buckets at powers of two from 2 µs to 32.768 ms). The file is not removed at exit. |
| `SMASH_METRICS_INTERVAL_SEC=N` | 10 | How often the metrics file is rewritten (minimum 1). |
| `SMASH_METRICS_RSS_PARTS=1` | unset | Add `smash_rss_part_bytes{part=...}` to the metrics file: the resident bytes of smash's data pages by state (live, shadow, compressed with the release pending, compressed and still resident, empty), of the blob store (header and data pages; `smash_store_live_bytes` and `smash_store_regions` beside them), of smash's metadata, and `other` for the rest of RSS. For measurements: it reads one page-map entry per page of the heap in use and per tracked external page at every interval, and reports what that cost (`smash_rss_parts_scan_seconds_total`, `smash_rss_parts_scan_last_seconds`, `smash_rss_parts_scan_pages{range=...}`); `smash_rss_external_data_bytes` is the share of `SMASH_TRACK_EXTERNAL` pages. While a forked child shares the heap, the shared pages count as `other`. |
| `SMASH_STATS_SIGNAL=1` | unset | Install a SIGUSR2 handler that prints a stats line. Off by default because some programs use SIGUSR2 themselves (MariaDB's shutdown hangs if it is taken). |
| `SMASH_STATS=1` | unset | Print a stats line at normal process exit. Inherited across `fork()`, so each child prints its own. |
| `SMASH_DEBUG=1` | unset | Print a stats line periodically while running. |
| `SMASH_PRESSURE_LOG=path\|stderr` | unset | Write a per-tick log of compressed pages, compressed bytes, RSS, fault counts and compressor CPU (read by `scripts/pressure_report.py`). Appended to (`O_APPEND`), `%p` becomes the pid; every line starts with its kind and `pid=N`, and each process, a fork child included, starts with a `meta` line, so several processes can share one file. A log that cannot be opened is said on stderr. |
| `SIGUSR2` | — | With `SMASH_STATS_SIGNAL=1`, sending SIGUSR2 prints a stats line on the process's stderr (`smash stats <pid>` does this). Without it, SIGUSR2 keeps its default action, which terminates the process. |

## Output files and multiple processes

A preloaded smash runs in every process that inherits the environment: fork
children (Redis/Valkey BGSAVE) and programs started with `LD_PRELOAD` still
set (`sh`, `redis-cli`, another copy of the program). They all read the same
settings. smash's output files follow one convention, so that no process
writes over another's data:

| Kind | Variables | When several processes share a path |
|------|-----------|-------------------------------------|
| Append | `SMASH_PRESSURE_LOG`, `SMASH_REPORT=path` | Opened with `O_APPEND`, never truncated. Every record is one `write` and carries `pid=N`, so records of different processes interleave whole and none is lost. The two may share one file. A fork child goes on appending to the parent's file, unless the path contains `%p`: then it opens its own. |
| Snapshot | `SMASH_METRICS_FILE`, `SMASH_OBSERVE_REPORT` | The whole file is replaced (temp file and `rename`) at each write. A path without `%p` belongs to the first process that writes it, which holds an `flock` on `<path>.lock` for as long as it lives (not inherited across `exec`). Every other process, fork children included, writes `<path>.<pid>`. The `.lock` file stays behind. |
| Cache | `SMASH_CALIBRATION_FILE`, `SMASH_PROFILE_FILE` | Shared on purpose. Saved through a temp file and `rename` (the profile file is also merged under an `flock`), so savers at the same time never leave a torn file. |
| Stream | stderr: stats lines, `SMASH_REPORT=1`, `SMASH_PRESSURE_LOG=stderr`, `SMASH_ARENA_TRACE` | smash never opens or truncates stderr and writes one `write` per line; stats, report, pressure-log and arena-trace lines carry the pid. |

`%p` in any of these paths becomes the pid, which gives each process its own
file. A snapshot or cache file set to the same path as another sink (say
`SMASH_METRICS_FILE` and `SMASH_PRESSURE_LOG` both `smash.log`) is switched
off with a warning on stderr, because its `rename` would delete the other
sink's records. Paths are compared as text after `%p` is expanded: two
spellings of one file (a symlink, `./x` and `x`) are not noticed.

`SMASH_REPORT` and `SMASH_METRICS_FILE` are read once per process tree: a
fork child reports to the path its parent read, whatever the environment
says by then.

On macOS, alloc8 removes `DYLD_INSERT_LIBRARIES` from the environment, so
programs started by a preloaded one run without smash unless
`ALLOC8_NO_STRIP=1` is set.

## macOS

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_USE_MACH_EXCEPTIONS=1` | unset | Catch protection faults through Mach exception ports before they become signals. Needed for Objective-C runtimes that swallow `SIGSEGV`. |
| `SMASH_MACH_TRACE=1` | unset | Trace each Mach exception to stderr (with `SMASH_USE_MACH_EXCEPTIONS=1`). |

## Experimental: compression tiers

smash compresses every page with **zstd level 1**. The cost model decides only *whether* a page is worth compressing. Other options exist but are off by default:

- **A zstd-9 "deep" tier**, built with `-DSMASH_ENABLE_DEEP_TIER`. On 4 KB pages zstd-9 produces blobs about the same size as zstd-1, because its larger match window needs more input, so it costs CPU with no memory gain. `SMASH_VERY_COLD_TICKS` (default 60) sets when it applies. A UCB bandit can pick between tiers per page group: `SMASH_UCB=1`, with `SMASH_UCB_VARIANT`, `SMASH_UCB_MIN_PULLS`, `SMASH_UCB_WARMSTART` and `SMASH_UCB_FORCE_DEEP_EVERY`. With the deep tier, `SMASH_DEEP_COMP_MBS_HI/LO` and `SMASH_DEEP_DECOMP_MBS_HI/LO` override its calibration.
- **LZ4 as the compressor**, with `SMASH_CODEC=lz4` at run time (faster, lower ratio). There is no `SMASH_USE_LZ4` variable, and the build option of that name is gone.
- **Dictionary compression** (zstd + trained dictionary), enabled by setting `kDictTrainSamples` above 0.

A page keeps the algorithm it was first compressed with until an access decompresses it.

## Compile-time constants

From [`include/smash/config.h`](../include/smash/config.h):

| Constant | Default | Description |
|----------|---------|-------------|
| `kCompressIntervalMs` | 1000 | Compressor tick interval (ms) |
| `kColdTicksDefault` | 10 | Default cold threshold in ticks |
| `kMinCompressRatio` | 0.75 | Keep a compressed page only below this ratio |
| `kPrefetchWindow` | 2 | Neighboring pages the fixed prefetch policy restores in each direction on a fault (`SMASH_PREFETCH_WINDOW=N` at run time; 0 = off) |
| `kPrefetchMaxWindowDefault` | 8 | Pages the adaptive prefetch policy restores ahead of a scan, at most (`SMASH_PREFETCH_MAX=N`) |
| `kDictTrainSamples` | 0 | Pages sampled before training a dictionary (0 = off) |
| `kNumClasses` | 52 | Small-object size classes (16 B–16 KB): steps of 16 B up to 128 B, then 4 per doubling up to 1 KiB and 8 per doubling above. Built with `-DSMASH_FINE_1K_CLASSES=ON`: 60, with 16 per doubling between 1 and 2 KiB |
| `kMaxArenas` | 128 | Upper bound on call-site arenas |
| `kMaxCompressorWorkers` | 32 | Size of the compressor's worker pool; the run-time cap is `SMASH_MAX_WORKERS` (default `clamp(nproc/4, 8, 32)`) |
| `kCompressStoreShards` | 8 | Lock shards in the compressed-page store |
