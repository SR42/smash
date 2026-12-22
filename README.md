# smash

**Shrink your server's memory, often by half or more, without touching its code.**

smash is a drop-in `malloc` replacement. It finds the parts of your heap your program isn't using and compresses them in the background. When the program touches that data again, smash decompresses it on the spot. Your program never notices, but its memory footprint shrinks.

- **No code changes, no recompiling, no kernel settings.** Preload one library; it runs as an ordinary user ([details](#does-it-need-root)).
- **Big savings on real software:** 49–78% less memory while serving on Redis, memcached, RocksDB, Unbound, clangd, rust-analyzer, Jupyter and SQLite as a time-series store, and 14–20% on SQLite running TPC-C (see [results](#what-to-expect)).
- **Safe to try:** estimate the savings on a running process before you switch, and turn smash off in a live process without a restart.

by [Emery Berger](http://www.emeryberger.org), University of Massachusetts Amherst and Amazon Web Services

## Try it in one minute

```bash
git clone https://github.com/emeryberger/smash && cd smash
cmake -B build && cmake --build build -j
build/bin/smash run --report -- ./your_server
```

That's it. `smash run` starts your program with smash loaded. `--report` prints a summary at exit: how much memory dropped, how much was compressed, and what it cost.

Prefer a package? There are `.deb` and `.rpm` packages, a Docker image and a Homebrew formula. See [docs/INSTALL.md](docs/INSTALL.md).

### Does it need root?

No.
- **On Linux 6.8+**, smash tracks memory with `userfaultfd` in its user-mode-only form (`UFFD_USER_MODE_ONLY`). Ordinary users can open that form even when `vm.unprivileged_userfaultfd=0`, as on Amazon Linux 2023.
- **If `userfaultfd` is blocked** (for example by a container's seccomp profile), or on older kernels and macOS, smash falls back to `mprotect`-based tracking. That needs no privileges either, but faults on compressed pages cost more, and memory the program maps itself is not compressed.
- **To check which mode you got,** run `smash doctor` or look at the `--report` summary.

Only two optional tools need more:
- `smash-estimate` needs ptrace access to read another process's memory: root, or launch the program through it.
- The `smash-idled` read-tracking helper runs as root.

**Give it a little time.** smash compresses a page only after it has gone 10 seconds untouched, so a program that exits right away shows no change. smash is built for programs that stay up. To see it act sooner while you experiment, set `SMASH_COLD_TIMEOUT_SEC=2`.

## Know before you switch

Two ways to see the savings first, with no risk to the running program:

- **`smash-estimate <pid>`** (Linux) attaches to a process that is already running, with no restart and no preload. It watches which memory stays idle, compresses a sample the way smash would, and prints the projected savings. It never writes the program's memory. On our benchmarks it came within about 1 point of a real run on SQLite and memcached. On a hash-map workload it came in 15 points low, a conservative error.
- **`SMASH_MODE=observe`** runs smash as a dry run. It does all the work but throws the compressed copies away, then reports what it would have saved.

Details: [agents/estimator.md](agents/estimator.md).

## What to expect

glibc `malloc` against smash with default settings, median of at least 3 runs:

| Program | Memory, glibc → smash | What it costs |
|---|---|---|
| memcached | 1,321 → 523 MiB (**−60%**) | 1.09× the throughput; p99 0.135 → 0.159 ms |
| Redis | 1,253 → 293 MiB (**−77%**) | 0.82× the throughput; p99 0.30 → 0.43 ms |
| RocksDB | 281 → 62 MB (**−78%**) | 0.95× the throughput |
| SQLite, in-memory time series (old rows go cold) | 491 → 180 MB (**−63%**) | 0.93× the throughput |
| SQLite, TPC-C order entry (1.3 GB database) | 1,664 → 1,438 MiB (**−14%**) with an 8 GiB page cache; 2,027 → 1,630 MiB (**−20%**) in memory | 0.99× / 0.77× the throughput; p99 0.75–4.6× glibc's, by transaction type |
| Unbound DNS resolver | 1,617 → 833 MiB (**−49%**) | same throughput; p99 0.9 → 5.2 ms |
| clangd (indexing LLVM) | 2,952 → 1,393 MiB (**−53%**) | indexing 53 → 121 s; completion 1.5–2× slower |
| rust-analyzer | 3,900 → 918 MiB (**−76%**) | start-up 23 → 32 s; requests up to 1.8× slower at p99 |
| Jupyter (pandas/NumPy) | 3,732 → 1,591 MiB (**−57%**) | small cells 5 → 8 ms; loading data ~1.7× slower |

How to read it:
- **Data you use often stays fast.** Queries that touch only hot data are within 3–8% of glibc on SQLite and RocksDB.
- **The first touch of compressed data costs a decompression,** tens to hundreds of microseconds. Programs that keep coming back to data soon after it was compressed pay the most; Unbound is the example above. To trade memory for latency, use `SMASH_PROFILE=latency`, which waits 30 s before compressing.
- **Savings depend on how much data goes cold.** A time-series store, where old rows are rarely read, saves the most. A workload whose hot set is spread across all its data, like a key-value benchmark with skewed reads over the whole database (YCSB), saves nothing while it runs.
- **Peak memory may not drop.** During a fast load everything is in use, so there is little to compress yet. Peak RSS ranged from 48% below glibc's (rust-analyzer) to 14% above (RocksDB).

[docs/RESULTS.md](docs/RESULTS.md) has every metric, idle numbers, the setup and the caveats. [docs/ZSWAP.md](docs/ZSWAP.md) compares smash with Linux's zswap.

## Is it a good fit?

**Great for:** long-running programs with a big heap where most data sits idle at any moment. Caches, in-memory databases, key-value stores, DNS resolvers, language servers, notebooks, and services with large lookup tables or session state.

**Not for:**
- **Short-lived processes** (compilers, batch jobs): they finish before anything goes cold.
- **Programs that touch all their memory constantly:** nothing is ever cold.
- **Databases whose data lives in files and the OS cache,** such as SQLite with its default small page cache: the data isn't on the heap, so there is nothing for smash to compress.
- **Hard memory caps at peak:** smash lowers steady-state memory, not the peak.

On Linux 6.8+, smash also compresses memory in programs that bundle their own allocator (jemalloc, mimalloc, tcmalloc) and CPython's object arenas.

**Java and Go programs run correctly under smash.** That includes HotSpot (JDK 21 and 25) with its five production collectors, DaCapo and Renaissance, and a Go benchmark (go-ycsb). A JVM crash still writes its `hs_err` report. But a busy Java or Go server saves little: −1% to −5% while serving, and memory rose 5–11% with Parallel GC and go-ycsb, because the garbage collector keeps touching the heap. Memory drops 34–56% once the server goes idle. For a busy JVM, a smaller `-Xmx` or lower G1 heap free ratios save more (24–30%, with no slowdown) ([details](docs/RESULTS.md#java-and-go-servers)). Node is untested.

[docs/MEMORY.md](docs/MEMORY.md) lists exactly what smash compresses, including in Java and Go.

## Safe to roll out

- **Back out any time.** Remove the preload and restart: nothing about your program or its data changes.
- **Switch it off without a restart.** Choose a signal (`SMASH_DISABLE_SIGNAL=SIGUSR1`) or a control file (`SMASH_CONTROL_FILE=path`, write `disable`). smash decompresses everything in place, and the program keeps running.
- **Automatic guard rails.** `SMASH_WATCHDOG_FAULT_RATE=N` turns smash off if decompressions exceed N per second. `SMASH_MAX_FAULT_RATE=N` makes smash back off instead.
- **Monitoring.** `SMASH_METRICS_FILE=path` keeps a Prometheus-format metrics file up to date, for node_exporter. No network port is opened.
- **Containers.** smash detects a cgroup memory limit and adapts to it.
- **Checked by machine.** The page lifecycle, and the races behind past bugs, are modeled in TLA+ and proved in Lean (see [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md#formal-models)).

Details: [agents/safety.md](agents/safety.md).

## The few settings worth knowing

You don't need any of these; the defaults are the tuned settings.

| Setting | What it does |
|---|---|
| `SMASH_PROFILE=latency\|balanced\|memory` | `latency` waits 30 s before compressing; `memory` compresses after 2 s. The default is `balanced`. |
| `SMASH_COLD_TIMEOUT_SEC=N` | Seconds a page must sit untouched before it is compressed (default 10). |
| `SMASH_LARGE_ONLY=1` | Only manage allocations over 16 KB. For runtimes with their own small-object allocator, such as Python 3.13+. |
| `SMASH_REPORT=1` | Print a summary when the program exits. |

Everything else is in [docs/CONFIGURATION.md](docs/CONFIGURATION.md).

## Learn more

- [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md): how smash finds, compresses and restores memory, and the formal models.
- [docs/RESULTS.md](docs/RESULTS.md): full measurements.
- [docs/MEMORY.md](docs/MEMORY.md): which memory smash manages, on each platform.
- [docs/INSTALL.md](docs/INSTALL.md): packages, Docker, Homebrew, building from source.
- [docs/CONFIGURATION.md](docs/CONFIGURATION.md): every setting, plus the optional C API.
- [docs/DEVELOPING.md](docs/DEVELOPING.md): tests, benchmarks and reproducing the paper results.

## License

Apache License, Version 2.0. See [LICENSE](LICENSE).
