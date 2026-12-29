# Configuring smash

smash needs no configuration: the defaults are the tuned settings. Everything here is for special cases, experiments and diagnosis.

All runtime behavior is controlled by `SMASH_*` environment variables, read once at process start. Compile-time constants live in [`include/smash/config.h`](../include/smash/config.h).

A classified inventory of every variable (user-facing, expert, debug) is in [agents/env-vars.md](../agents/env-vars.md).

## Optional C API

Programs can give smash hints directly:

```c
#include <smash/smash.h>
smash_hint_cold(ptr, size);   // done with it: may compress at the next tick (~1 s)
smash_hint_hot(ptr, size);    // about to use it: decompress now, restart its cold wait
struct SmashStats s; smash_get_stats(&s);   // s.compressed_bytes, s.stored_bytes, ...
smash_disable();              // stop compressing, restore every page
smash_enable();               // resume
struct SmashSafetyStatus st; smash_safety_status(&st);
```

## Optional: exact read tracking on Linux

The build also produces `smash-idled`, a small root helper. It gives smash processes read tracking through the kernel's idle-page bitmap. smash connects to it automatically when it is running. It serves only the process that started it, plus that process's children:

```bash
sudo build/smash-idled &      # serves the shell that launched it and its children
LD_PRELOAD=$PWD/build/libsmash.so ./your_server
```

## Profiles

`SMASH_PROFILE=latency|balanced|memory` sets defaults for several of the variables below at once. A variable you set explicitly always wins over the profile. `balanced` is the built-in behaviour; leaving `SMASH_PROFILE` unset is the same.

| Variable | latency | balanced | memory |
|---|---|---|---|
| `SMASH_COLD_TIMEOUT_SEC` | 30 | 10 | 2 |
| `SMASH_COMPRESSOR_IDLE` | 1 | off | off |
| `SMASH_PROMPT_TRIM_MB` | off | off | 8 |
| `SMASH_EMPTY_RESIDENT_MB` | RAM/32 | RAM/32 | 64 |

The reasoning behind each value is in [agents/env-vars.md](../agents/env-vars.md#smash_profile). A profile's cold timeout keeps the cost-model gate on, as the built-in default does; an explicit `SMASH_COLD_TIMEOUT_SEC` bypasses it.

## Modes

Pick at most one; otherwise smash runs in full mode (it is the program's `malloc`).

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_MODE=compress_only` | unset | Track and compress heap pages without replacing `malloc`, for programs with their own allocator (jemalloc, tcmalloc, …). Pages are found through `/proc/self/maps` (Linux) or `vm_region` (macOS). |
| `SMASH_LARGE_ONLY=1` | unset | Pass allocations of 16 KB or less to the system allocator; only larger ones go through smash. For runtimes with an optimized small-object allocator (Python 3.13+ uses mimalloc). |
| `SMASH_LARGE_ONLY_THRESHOLD=N` | 16384 | The small/large cutoff in bytes when `SMASH_LARGE_ONLY=1`. |
| `SMASH_EXT_UFFD=0` | 1 | Keep external pages on the classic `PROT_NONE` reclaim even where uffd is on (default: `UFFDIO_MOVE` reclaim, no VMA splits). |
| `SMASH_EXT_REMOVE=0` | 1 | Negative tests only. External pages reclaimed through uffd sit on a second userfaultfd opened with `UFFD_FEATURE_EVENT_REMOVE`, so smash learns of discards it cannot interpose (raw `madvise(MADV_DONTNEED)` syscalls, as the Go runtime issues them) and a compressed page reads zero afterwards instead of its old contents. `=0` turns that off. |
| `SMASH_EXT_REMAP=0` | 1 | Negative tests only. The same second userfaultfd also has `UFFD_FEATURE_EVENT_REMAP` and `UFFD_FEATURE_EVENT_UNMAP`: a raw `mremap` syscall (inline, not through libc) of a mapping with compressed pages moves smash's tracking to the new address, where the pages restore with their data instead of reading zero, and a raw `munmap` drops the tracking of its pages. `=0` turns that off. Classic reclaim (`SMASH_UFFD=0`) has no such events: an inline-syscall `mremap` of a compressed page there still faults (SIGSEGV). |
| `SMASH_TWIN_UNREG=0` | 1 | A/B and negative tests only. An external page's reclaim moves its frame into a scratch area registered on that second userfaultfd; smash frees those frames after unregistering the range, so the free queues no `UFFD_EVENT_REMOVE` (each such event blocks the compressor until it is read, and stalls every external-page restore meanwhile). `=0` frees them with the event, as before. |
| `SMASH_RAW_MAP_DISPATCH=0` | 1 | Negative tests only. libc's `syscall()` sends `SYS_mmap`, `SYS_munmap`, `SYS_mremap`, `SYS_madvise` and `SYS_mprotect` to smash's wrappers of those calls, so tracked pages are settled first (as for the libc functions). `=0` makes them raw syscalls again. |
| `SMASH_GO_GUARD=0` | 1 | Negative tests only. In a Go executable, mappings made by the executable itself (the Go runtime) are tracked only while uffd reclaim with REMOVE events is available; under classic reclaim their raw discards would go unseen. `=0` tracks them anyway. |
| `SMASH_TRACK_EXTERNAL=0\|1` | auto | Track private anonymous `PROT_READ\|PROT_WRITE` memory the program maps itself (`mmap`, `sbrk`; `mach_vm_allocate`/`vm_allocate` on macOS), so the compressor sees it. This is how smash reaches a bundled allocator (jemalloc, mimalloc, tcmalloc) or CPython's obmalloc arenas. Unset (auto): on iff smash reclaims through userfaultfd (Linux 6.8+ with `UFFDIO_MOVE`, `SMASH_UFFD` not 0), off on macOS and older kernels; the stats line, `SMASH_REPORT` and `smash doctor` say which. `=1` forces it on (classic `PROT_NONE` reclaim where uffd is unavailable), `=0` off. Shared, file-backed, read-only, executable, locked, stack and hugetlb mappings are never tracked; `munmap`/`madvise`/`mprotect`/`mremap`/`mlock` on tracked memory are handled. See [agents/external-tracking.md](../agents/external-tracking.md). |
| `SMASH_ALTSTACK=0` | 1 | Each thread gets a 64 KiB alternate signal stack and the fault handler runs on it (`SA_ONSTACK`): a fault on a small coroutine, fiber or goroutine stack would otherwise run the handler on that stack and overwrite the memory below it, and a compressed coroutine/fiber stack could not be decompressed on resume. `=0` turns this off (negative tests only). |
| `SMASH_ALTSTACK_PIN=0` | 1 | Do not pin an alternate signal stack the program registers (`sigaltstack`) in smash's heap. Default: its top 16 pages are kept resident and uncompressed while it is registered, because the kernel cannot write a signal frame onto a compressed page and kills the process instead (Ruby mallocs one per thread). `0` exists for the regression test's negative control. |

## When pages are compressed

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_COLD_TIMEOUT_SEC=N` | 10 | Seconds a page must go untouched before it can be compressed. The main time/space dial. A CPU-pressure cap can raise it on a busy machine. |
| `SMASH_COLD_TICKS=N` | 10 | The same threshold in compressor ticks (one per second); used when `SMASH_COLD_TIMEOUT_SEC` is unset. |
| `SMASH_ROI_THRESHOLD=N` | 1024 | Bytes saved per microsecond of compression CPU a page group must offer to be compressed. |
| `SMASH_MIN_COMPRESS_RATIO=F` | 0.75 | Keep a compressed page only if it shrinks to less than `F` of its size. |
| `SMASH_PREFETCH=adaptive\|fixed\|off` | adaptive | What a fault on a compressed page also decompresses. `adaptive`: nothing, unless recent faults form a sequential stream (two adjacent faults, or three if the first two hit objects from different call sites); then pages ahead of the stream (2, 4, then up to `SMASH_PREFETCH_MAX`). `fixed`: `kPrefetchWindow` pages on each side of every fault (the policy before adaptive). `off`: none. |
| `SMASH_PREFETCH_MAX=N` | 8 | Largest adaptive prefetch window, in pages (1–64). |
| `SMASH_RETENTION=breakeven` | off | Size each page's thrash window from a price instead of the cold floor: a refault sooner than the page's break-even time (when the memory it saved has paid for its compress and refault CPU) counts against it. `SMASH_RETENTION_PRICE` (default 0.5) is how many CPU-seconds one GiB held uncompressed for one second is worth; lower trades memory for CPU. See [ADAPTIVE_RETENTION.md](ADAPTIVE_RETENTION.md). |
| `SMASH_RECOMPRESS_BACKOFF=0` | on | Disable the back-off for page groups that keep getting decompressed and recompressed (ablation switch). |

## Tracking and reclaim

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_UFFD=0\|1` | auto | `userfaultfd` tracking is on automatically when the kernel supports it (Linux 6.8+, `UFFDIO_MOVE`). `0` turns it off; `1` also reports why it is unavailable. |
| `SMASH_READ_CHECK_TICKS=N` | 1 | Without `userfaultfd` or `smash-idled`, how many ticks a cold candidate page stays protected to catch reads before it is compressed (1–60). |
| `SMASH_DEFERRED_RECLAIM=0` | on | Release a page's memory as soon as it is compressed, instead of keeping the original until it is confirmed unwritten. Off is not recommended: the immediate path can deadlock with concurrent faults. |
| `SMASH_DEFERRED_RECLAIM_DELAY=N` | 1 | Ticks a compressed page's original is kept before its memory is released. A write in that window discards the compressed copy. |
| `SMASH_SHADOW_CAP_DIV=N` | 8 | Caps compressed copies whose originals are still held (the deferred-reclaim window) at 1/N of the committed heap, minimum 4 MB, which bounds the RSS spike while a large cold wave is compressed. `0` removes the cap. |
| `SMASH_AGE_ORDER=N` | 3 | Placement policy. `3` is temperature-aware placement (TAP): never fill a free slot on a cold page. `0` turns placement policy off. `1`, `2` and `4` are experimental alternatives. |
| `SMASH_EMPTY_RESIDENT_MB=N` | RAM/32 (64 MB–1 GB) | How much memory in fully empty spans to keep resident for reuse before returning it to the kernel. |
| `SMASH_NUM_ARENAS=N` | from CPU count | Number of call-site arenas (a power of 2). |

`smash-idled`, built on Linux alongside the library, is a small root helper that gives smash processes exact read tracking from the kernel's idle-page bitmap. smash connects to it automatically. Run it as `sudo build/smash-idled`; it serves only the process that launched it (or the shell behind `sudo`) and that process's descendants. See [`tools/smash_idled.cpp`](../tools/smash_idled.cpp) for its options and safety rules.

## Compressor thread

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_DEFER_PHASES_MS=N` | 0 | Don't compress or protect pages for the first N ms. For programs that set up IPC buffers in heap memory at startup (Firefox: 30000). |
| `SMASH_NO_MONITOR=1` | unset | Never write-protect pages for access tracking. Trades accuracy for compatibility with code that checks page protection synchronously. |
| `SMASH_CPU_PRESSURE_CAP=0` | on | Let the compressor scale up its workers even when the CPU is saturated. |
| `SMASH_EXIT_DRAIN=1` | unset | Decompress every compressed page when the process exits and uninstall the fault handler (the old behaviour). By default compressed pages stay compressed at exit and the fault handler serves any late access, so exit never grows RSS back to the uncompressed heap size. |
| `SMASH_PROMPT_TRIM_MB=N` | 0 (off) | Return freed compressed-store pages to the kernel as soon as N MB have accumulated, instead of once a second. Lowers the peak while a program reads back a lot of cold data at once (SQLite's close: about 620 → 520 MB), but on memcached it occasionally cost up to 40% throughput, so it is off by default. |
| `SMASH_TRIM_HANDOFF=0` | on | Trim the compressed store with each shard lock held for the whole free-list walk (the old behaviour). By default the walk takes the lock in short chunks and lets a waiting fault in between them, so a waiting fault gets the lock after the current chunk instead of after the whole pass (Unbound DNS on Linux, median of 4 runs: p99 18.4 ms on master, 5.2 ms with the handoff, 15.9 ms with it turned off). Diagnostic kill switch. |
| `SMASH_COMPRESSOR_IDLE=1` | unset | Run the compressor threads at `SCHED_IDLE` (Linux), so they only use otherwise-idle CPU. Set by `SMASH_PROFILE=latency`. |
| `SMASH_NO_COMPRESSOR=1` | unset | Run as a plain allocator with no compression (diagnostic). |
| `SMASH_EAGER_ZERO=1` | unset | Zero memory on `malloc` instead of in the background after `free`. For programs that wrongly assume `malloc` returns zeroed memory. |

## Calibration

At startup smash measures compression speed on this machine to feed its cost model.

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_CALIBRATE=always\|never` | auto | Force or skip startup calibration. |
| `SMASH_CALIBRATION_FILE=path` | unset | Save calibration results and reuse them on later runs (faster startup). Saved through a temp file and `rename`, so processes calibrating at the same time each replace the file whole (never a torn mix). See [Output files](#output-files-and-multiple-processes). |
| `SMASH_FAST_COMP_MBS_HI/LO`, `SMASH_FAST_DECOMP_MBS_HI/LO` | calibrated | Override the measured compression/decompression speed (MB/s) for highly and poorly compressible pages. |

## Safety: kill switch, watchdog, refault budget

See [agents/safety.md](../agents/safety.md) for the mechanism and its guarantees.

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_DISABLE_SIGNAL=SIG` | unset | Signal (name like `SIGUSR1`, `SIGRTMIN+3`, or a number) that disables compression and restores every page. Fault signals and the stats signal are refused. |
| `SMASH_ENABLE_SIGNAL=SIG` | unset | Signal that re-enables compression. |
| `SMASH_CONTROL_FILE=path` | unset | Polled once a second; a change of its first word to `disable`/`off`/`0` or `enable`/`on`/`1` disables or enables compression. |
| `SMASH_START_DISABLED=1` | unset | Start with compression off (enable later via API, signal or control file). |
| `SMASH_WATCHDOG_FAULT_RATE=N` | off | Disable compression when decompress faults/s, averaged over the window, exceed N. |
| `SMASH_WATCHDOG_P99_US=N` | off | Disable compression when the fault-service p99 exceeds N µs for the whole window (ticks with < `SMASH_WATCHDOG_MIN_SAMPLES`=20 faults are ignored). Turns on fault timing. |
| `SMASH_WATCHDOG_DECOMP_FAIL=N` | off | Disable compression after N decompression failures. Opt-in. |
| `SMASH_WATCHDOG_WINDOW=N` | 5 | Watchdog window in ticks (seconds), 1..120. |
| `SMASH_MAX_FAULT_RATE=N` | off | Refault budget: while decompress faults/s exceed N the cold threshold doubles each tick (up to 255×); below N/2 it decays by 1/8 per tick. |

C API (`include/smash/smash.h`): `smash_disable()`, `smash_enable()`, `smash_safety_status()`.

## Diagnostics

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_BANNER=1` | unset | Print a line when smash loads, to confirm the preload took effect (useful for multi-process programs). |
| `SMASH_STATS=1` | unset | Print a stats line at normal process exit. Inherited across `fork()`, so each child prints its own. |
| `SMASH_REPORT=1\|path` | unset | Print a human-readable summary at normal exit: peak RSS and the deepest drop below it, bytes managed and compressed, compression ratio, decompression-fault count and service-time p50/p99, compressor CPU, and a hint when nothing was compressed. `1` writes to stderr; a path is appended to (`O_APPEND`, one write per report, each headed `[smash report] pid=N`), with `%p` replaced by the pid; every process sharing the path (fork children, exec'd helpers) adds its own report. See [Output files](#output-files-and-multiple-processes). |
| `SMASH_METRICS_FILE=path` | unset | Write metrics in the Prometheus text format to `path` (`%p` becomes the pid), replacing it atomically through a temp file and `rename`. Without `%p` the path belongs to the first process that writes it; any other process with the same setting (a fork child, a preloaded helper such as `sh` or `redis-cli`) writes `path.<pid>` instead of replacing the owner's file (see [Output files](#output-files-and-multiple-processes)). Point node_exporter's textfile collector at the directory (the file name must end in `.prom`). No network listener. Metrics: `smash_info`, `smash_config_*`, RSS, managed/compressed/store bytes, compressions, ratio-gate rejects, tracking faults, compressor CPU seconds and the `smash_fault_service_seconds` histogram. The file is not removed at exit. With `SMASH_METRICS_RSS_PARTS=1` also `smash_rss_part_bytes{part=...}`, the RSS split by owner (data pages by state, compressed store, metadata, other; see agents/estimator.md). |
| `SMASH_METRICS_INTERVAL_SEC=N` | 10 | How often the metrics file is rewritten (minimum 1). |
| `SMASH_STATS_SIGNAL=1` | unset | Install a SIGUSR2 handler that prints a stats line. Off by default because some programs use SIGUSR2 themselves (MariaDB's shutdown hangs if it is taken). |
| `SMASH_DEBUG=1` | unset | Print a stats line periodically while running. |
| `SMASH_SIGCHAIN_FIX=0` | on | Negative tests only. `0` restores the old SIGSEGV/SIGBUS chaining: an application's handler is installed and told smash's handler is the old one, and smash takes the signal back on its next tick (a HotSpot crash then cycles between the two handlers and no hs_err is written). `novirtual` / `nocyclebreak` turn off one half of the fix. By default smash's `sigaction` wrapper records the application's handler as the one smash chains to and reports the disposition the application would have had without smash. |
| `SMASH_PRESSURE_LOG=path\|stderr` | unset | Write a per-tick log of compressed pages, compressed bytes, RSS, fault counts and compressor CPU (read by `scripts/pressure_report.py`). Appended to (`O_APPEND`), `%p` becomes the pid; every line starts with its kind and `pid=N`, and each process (including a fork child) starts with a `meta` line, so several processes can share one file. A failure to open or set up the log is reported on stderr. See [Output files](#output-files-and-multiple-processes). |
| `SMASH_SIGACTION_MASK=0` | 1 | Negative tests only. Keep an application's `sa_mask` as given. By default smash's `sigaction` wrapper (and its macOS interposer) removes SIGSEGV and SIGBUS from it, since a handler that runs with them blocked is killed when it touches a compressed page (Go installs every handler with a full mask). |
| `SMASH_FAULT_MASK=0` | 1 | Negative tests only. Run smash's SIGSEGV/SIGBUS handler with the old empty `sa_mask`. By default it blocks every asynchronous signal while it services a fault, so no application handler runs nested inside a page restore, and a chained application handler gets the mask the kernel would have given it. |
| `SIGUSR2` | — | With `SMASH_STATS_SIGNAL=1`, sending SIGUSR2 prints a stats line on the process's stderr (`smash stats <pid>` does this). Without it, SIGUSR2 keeps its default action, which terminates the process. |

## Output files and multiple processes

A preloaded smash runs in every process that inherits the environment: fork
children (Redis/Valkey BGSAVE), and helpers that inherit `LD_PRELOAD` (`sh`,
`redis-cli`, an exec'd copy of the program). They all read the same
settings. smash's output files follow one convention so that no process
overwrites another's data:

| Kind | Variables | Behaviour when several processes share a path |
|------|-----------|-----------------------------------------------|
| Append | `SMASH_PRESSURE_LOG`, `SMASH_REPORT=path` | Opened with `O_APPEND`, never truncated. Every record is a single `write` and carries `pid=N`, so records from different processes interleave whole and none is lost. These two may also share one file. A fork child keeps appending to the parent's file unless the path contains `%p`, in which case it switches to its own. |
| Snapshot | `SMASH_METRICS_FILE`, `SMASH_OBSERVE_REPORT` | The whole file is replaced (temp file + `rename`) on each write. A path without `%p` belongs to the first process that writes it, which holds an `flock` on `<path>.lock` for its lifetime (not inherited across `exec`). Every other process, fork children included, writes `<path>.<pid>`. The `.lock` file is left in place. |
| Cache | `SMASH_CALIBRATION_FILE`, `SMASH_PROFILE_FILE` | Shared on purpose. Saved through a temp file and `rename` (the profile file also merges under an `flock`), so concurrent savers never produce a torn file. |
| Stream | stderr: stats lines, `SMASH_REPORT=1`, `SMASH_PRESSURE_LOG=stderr`, `SMASH_ARENA_TRACE`, traces | smash never opens or truncates stderr; it writes one `write` per line (stats, report, pressure-log and arena-trace lines carry the pid). Whether processes share an offset is up to whoever opened stderr. |

`%p` in any of these paths expands to the pid, which gives each process its
own file. A snapshot or cache file set to the same path as another sink (for
example `SMASH_METRICS_FILE` and `SMASH_PRESSURE_LOG` both set to `smash.log`)
is turned off with a warning on stderr, because its `rename` would delete
the other sink's records. Paths are compared as text after `%p` expansion, so
two different spellings of the same file (a symlink, `./x` and `x`) are not
detected.

On macOS, exec'd children inherit `DYLD_INSERT_LIBRARIES` and run with smash,
as with `LD_PRELOAD` on Linux, except SIP-protected (`/bin`, `/usr/bin`) and
hardened-runtime binaries, for which dyld ignores `DYLD_*`. Set
`ALLOC8_STRIP=1` to inject smash into the first process only.

## macOS

| Variable | Default | Effect |
|----------|---------|--------|
| `SMASH_USE_MACH_EXCEPTIONS=1` | unset | Catch protection faults through Mach exception ports before they become signals. Needed for Objective-C runtimes that swallow `SIGSEGV`. |
| `SMASH_MACH_TRACE=1` | unset | Trace each Mach exception to stderr (with `SMASH_USE_MACH_EXCEPTIONS=1`). |

## Experimental: compression tiers

smash compresses every page with **zstd level 1**. The cost model decides only *whether* a page is worth compressing. Other options exist but are off by default:

- **A zstd-9 "deep" tier**, built with `-DSMASH_ENABLE_DEEP_TIER`. On 4 KB pages zstd-9 produces blobs about the same size as zstd-1, because its larger match window needs more input, so it costs CPU with no memory gain. `SMASH_VERY_COLD_TICKS` (default 60) sets when it applies. A UCB bandit can pick between tiers per page group: `SMASH_UCB=1`, with `SMASH_UCB_VARIANT`, `SMASH_UCB_MIN_PULLS`, `SMASH_UCB_WARMSTART` and `SMASH_UCB_FORCE_DEEP_EVERY`. With the deep tier, `SMASH_DEEP_COMP_MBS_HI/LO` and `SMASH_DEEP_DECOMP_MBS_HI/LO` override its calibration.
- **LZ4 as the compressor**, built with `-DSMASH_USE_LZ4` (faster, lower ratio).
- **Dictionary compression** (zstd + trained dictionary), enabled by setting `kDictTrainSamples` above 0.

A page keeps the algorithm it was first compressed with until an access decompresses it.

## Compile-time constants

From [`include/smash/config.h`](../include/smash/config.h):

| Constant | Default | Description |
|----------|---------|-------------|
| `kCompressIntervalMs` | 1000 | Compressor tick interval (ms) |
| `kColdTicksDefault` | 10 | Default cold threshold in ticks |
| `kMinCompressRatio` | 0.75 | Keep a compressed page only below this ratio |
| `kPrefetchWindow` | 2 | `SMASH_PREFETCH=fixed`: neighbouring pages restored in each direction on a fault (`0` also disables adaptive prefetch) |
| `kPrefetchMaxWindowDefault` | 8 | Default `SMASH_PREFETCH_MAX` |
| `kDictTrainSamples` | 0 | Pages sampled before training a dictionary (0 = off) |
| `kNumClasses` | 52 | Small-object size classes (16 B–16 KB; 8 per doubling above 1 KB) |
| `kMaxArenas` | 128 | Upper bound on call-site arenas |
| `kMaxCompressorWorkers` | 8 | Cap on compressor worker threads |
| `kCompressStoreShards` | 8 | Lock shards in the compressed-page store |
