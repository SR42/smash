# Results

Measured December 2026 with smash master 8b7c737:
- **Machine:** an AMD EPYC 9R14 host (192 cores), Amazon Linux 2023, Linux 6.12.
- **Baseline:** glibc `malloc`.
- **Runs:** at least 3 per configuration (4 for Unbound), interleaved; each cell is the median.
- **Load:** every run started with the machine's 1-minute load below 4.
- **Health checks:** each harness checks that the workload actually worked. For example, every DNS query must resolve, and every LSP request must get a response.
- **Settings:** smash runs with its default settings, except where noted.

## Databases and caches

### The paper workloads

Each workload fills its data, sits idle, then serves queries that touch only the newest 5% of it (`bench/run_paper_experiments.py`). This harness sets `SMASH_COLD_TIMEOUT_SEC=1` so the runs stay short. With the default 10 s, expect the same idle numbers about 10 s later.

| Workload | Idle RSS (glibc → smash) | RSS while serving | Peak RSS | Throughput |
|---|---|---|---|---|
| SQLite (in-memory) | 355 → 110 MB (−69%) | 491 → 180 MB (−63%) | −18% | 0.93× |
| RocksDB (block cache) | 275 → 40 MB (−85%) | 281 → 62 MB (−78%) | +14% | 0.95× |
| memcached | 290 → 29 MB (−90%) | 290 → 70 MB (−76%) | +2% | 0.99× |
| Redis | — | 263 → 114 MB (−57%) | +7% | GET 0.84×, SET 1.00× |
| Redis, half the keys deleted | — | 263 → 90 MB (−66%) | +7% | GET 0.95×, SET 1.02× |

What the table shows:
- **Hot queries are unaffected.** Hot-query p99 is within 3–7% of glibc (SQLite 49.6 → 53.0 µs, RocksDB 1.96 → 2.04 µs).
- **Cold queries are slower.** The first touch of a compressed page pays a decompression. Cold-query p99 rises from 1.9 to 80 µs on SQLite and from 18 to 47 µs on RocksDB.
- **Peak RSS is higher on most workloads.** During a fast fill everything is hot, so there is little to compress yet. SQLite's peak is lower because smash's size classes fit its ~4.4 KB pages tightly. For ways to lower the peak, see [PEAK.md](PEAK.md).
- **Redis gains the least.** `redis-benchmark` fills values with random text, which compresses to only about 40%.

### Larger datasets, default settings

`memtier_benchmark` loads about 1.2 GiB, then serves a hot subset. smash runs with its default 10 s cold timeout.

| Workload | RSS while serving (glibc → smash) | RSS after 30 s idle | Throughput | p50 | p99 |
|---|---|---|---|---|---|
| Redis | 1,253 → 293 MiB (−77%) | −93% | 0.82× | 0.18 → 0.22 ms | 0.30 → 0.43 ms |
| memcached | 1,321 → 523 MiB (−60%) | −92% | 1.09× | 0.095 → 0.087 ms | 0.135 → 0.159 ms |

### SQLite on standard benchmarks: TPC-C and YCSB

The paper workload above is SQLite as an in-memory time-series store. It fills once and then queries only the newest 5% of rows, which is close to the best case for smash. These runs use standard benchmarks instead, in three configurations:
- an in-memory database (`:memory:`);
- a file-backed database (WAL, `synchronous=NORMAL`) with an 8 GiB page cache that holds the whole database;
- a file-backed database with SQLite's default page cache.

**Harnesses:**
- **TPC-C:** `py-tpcc`, ported to Python 3, with 15 warehouses (about 1.3 GB). The client is single-threaded, with no think time.
- **YCSB:** a small C program that replays go-ycsb's SQLite workload with the same schema, keys and scrambled Zipfian distribution. It uses 1M records, about 1.35 GB.

**Runs:** each loads the data, idles for 60 s, then runs for 180 s. There are 3 interleaved runs per configuration; cells are medians. Memory is the mean RSS during the run phase.

| Workload | Configuration | RSS while running (glibc → smash) | RSS at end of idle | Throughput |
|---|---|---|---|---|
| TPC-C | in memory | 2,027 → 1,630 MiB (−20%) | 1,564 → 903 MiB (−42%) | 0.77× |
| TPC-C | file, 8 GiB cache | 1,664 → 1,438 MiB (−14%) | 1,564 → 838 MiB (−46%) | 0.99× |
| TPC-C | file, default cache | 30 → 30 MiB | 30 → 30 MiB | 1.00× |
| YCSB-A (50% reads, 50% updates) | in memory | 1,485 → 1,576 MiB (+6%) | 1,485 → 977 MiB (−34%) | 0.73× |
| YCSB-A | file, 8 GiB cache | 1,485 → 1,573 MiB (+6%) | 1,485 → 961 MiB (−35%) | 0.98× |
| YCSB-A | file, default cache | 6 → 12 MiB | 6 → 12 MiB | 1.00× |
| YCSB-B (95% reads) | in memory | 1,485 → 1,578 MiB (+6%) | 1,485 → 986 MiB (−34%) | 0.73× |
| YCSB-B | file, 8 GiB cache | 1,485 → 1,576 MiB (+6%) | 1,485 → 941 MiB (−37%) | 0.74× |
| YCSB-B | file, default cache | 6 → 12 MiB | 6 → 12 MiB | 0.95× |

What the table shows:
- **Idle memory drops 34–46%** wherever the data is on the heap. Most of that saving disappears once a workload touches data across the whole database.
- **YCSB's skewed hot set is spread across the whole database.** smash compresses pages that are read again soon after, with 260K–455K decompressions per run. Add the compressed store and smash's own overhead, and RSS while running ends up 6% above glibc's; peak RSS is 18% above.
- **TPC-C leaves more data cold** and still saves 14–20% while running.
- **Latency:** p99 is 1.5–4.6× glibc's on most transaction and operation types. With the 8 GiB cache, TPC-C's New-Order and Delivery p99 are lower than glibc's (0.75× and 0.82×).
- **Default page cache:** SQLite's heap is about 2 MiB and the data lives in the kernel's file cache, so smash has nothing to compress. It adds a few MiB of its own and costs nothing in speed.

## DNS: Unbound 1.17 resolver

The resolver fills its cache with 2M names from a local authoritative server. It is then queried at 2,000 queries/s with a Zipfian (skewed) mix.

| Metric | glibc | smash |
|---|---|---|
| RSS under load | 1,617 MiB | 833 MiB (−49%) |
| Queries answered | 1,989/s | 1,990/s |
| DNS p50 | 0.73 ms | 2.0 ms |
| DNS p99 | 0.88 ms | 5.2 ms |
| DNS p99.9 | 1.1 ms | 6.3 ms |

Unbound keeps querying entries soon after smash compresses them, so smash decompresses about 834K pages during the run. That costs resolver CPU (about 10× glibc's during the query phase) and shows up in the latency. If tail latency matters more than memory, try `SMASH_PROFILE=latency`, which waits 30 s before compressing.

## Developer tools and notebooks

| App | Hot RSS (glibc → smash) | Start-up | Typical request latency (p50 / p99) |
|---|---|---|---|
| clangd 15, indexing LLVM | 2,952 → 1,393 MiB (−53%) | index 53 → 121 s | completion 52 / 176 → 106 / 272 ms |
| rust-analyzer (glibc build) | 3,900 → 918 MiB (−76%) | 23 → 32 s to quiescence | hover 23 / 67 → 35 / 112 ms |
| Jupyter kernel (pandas/NumPy) | 3,732 → 1,591 MiB (−57%) | data-load cells 1.6–1.9× slower | small cells 5.2 / 5.7 → 8.3 / 18.2 ms |

Notes:
- **rust-analyzer** release binaries bundle jemalloc. smash still compresses jemalloc's memory on Linux 6.8+, but these numbers are for a build from source that uses glibc `malloc`.
- **Jupyter:** smash is preloaded into the kernel only.
- **clangd** peak RSS drops 43% (19.1 → 10.9 GiB). Definition requests stay under 3 ms at p99.

## Java and Go servers

Measured December 2026 with smash master 0c763ae (before #207, so each smash run logged one `UFFDIO_COPY failed (errno 11)` line; #207 fixes it). Same machine as above: Linux 6.12, so userfaultfd reclaim and external tracking are on. Java is Corretto 21 with `-Xmx3g`. There were 3 interleaved runs per configuration, and each cell is the median. Every run started with the 1-minute load below 4, and every run passed its health check: each GET or read returned its own record.

Each server is filled, serves a skewed (Zipfian, θ 0.99) 95%-read mix for 30 s of warm-up plus 120 s measured, then sits idle for 60 s. "While serving" is the mean RSS over the measured 120 s. "Idle" is the mean RSS over the last 10 s of idle. The clients run in separate processes without smash. Values are JSON-like text, about 2.5× compressible per page.

| Workload | RSS while serving (glibc → smash) | RSS idle | Peak RSS | Throughput | p99 |
|---|---|---|---|---|---|
| Java cache: Caffeine HTTP service, 1.5M values (≈1.5 GB), G1 | 3,332 → 3,284 MiB (−1%) | 3,332 → 1,807 MiB (−46%) | +6% | 0.85× | 201 → 274 µs |
| same, Parallel GC | 2,403 → 2,670 MiB (+11%) | 2,413 → 1,585 MiB (−34%) | +50% | 0.84× | 224 → 284 µs |
| same, ZGC (control) | 3,330 → 3,154 MiB (−5%) | 3,340 → 3,154 MiB (−6%) | −5% | 0.94× | 212 → 230 µs |
| H2 2.2 server, in-memory, 1M rows, YCSB-B over JDBC, G1 | 3,310 → 3,169 MiB (−4%) | 3,316 → 1,979 MiB (−40%) | +3% | 0.92× | 116 → 136 µs |
| Go HTTP cache (cgo), 1.5M values | 3,742 → 3,614 MiB (−3%) | 3,756 → 1,668 MiB (−56%) | −2% | 0.97× | 157 → 182 µs |
| go-ycsb, in-memory SQLite, 1M records, YCSB-B | 1,546 → 1,620 MiB (+5%) | 1,545 → 913 MiB (−41%) | +36% | 0.77× | 49 → 118 µs |

What the table shows:
- **While serving there is almost no saving.** The garbage collector keeps touching the heap. G1 ran a concurrent marking cycle every few seconds, because the live cache sat above its marking threshold. Parallel GC ran full compactions. smash compressed 7–8 GB per run and decompressed 1.0–1.3M pages to get back 1–4%.
- **Idle memory drops 34–56%.** Once requests stop, the collector stops too, and the cold heap gets compressed.
- **ZGC's heap is never compressed** (a shared memory-file mapping). Its 5% comes from the JVM's own `malloc` memory.
- **`SMASH_PROFILE=memory`** saves more when idle for H2 (−57%), but not for the others. It costs more throughput everywhere: 0.57× on go-ycsb.
- **go-ycsb matches the C YCSB replay above:** +5% while running, −41% idle.

### Against JVM tuning without smash

| Java workload, glibc | RSS while serving | RSS idle | Throughput |
|---|---|---|---|
| Caffeine cache, `-Xmx2304m` instead of `3g` | −24% | −24% | 0.98× |
| Caffeine cache, `-XX:G1PeriodicGCInterval=10000` | 0% | 0% | 1.01× |
| Caffeine cache, the same plus `-XX:MinHeapFreeRatio=10 -XX:MaxHeapFreeRatio=20` | −30% | −29% | 0.99× |
| H2, `-Xmx2560m` | −15% | −15% | 1.00× |
| H2, periodic GC + free ratios 10/20 | −29% | −29% | 0.98× |

A periodic GC alone gives nothing back. The live heap is about 60% of what is committed, and G1 only uncommits when more than 70% is free. With the free ratios lowered, plain JVM tuning saves about 30% while serving, at no cost in throughput. smash beats it only when the JVM is idle (−40 to −46%). For a Java service under steady load, size the heap first.

## Inside a memory-capped container, against zswap

[ZSWAP.md](ZSWAP.md) covers this: smash against Linux's zswap under a cgroup memory cap, and against zswap at equal memory.

## Estimates against real runs

`smash-estimate` and observe mode, compared with real smash runs, are in [agents/estimator.md](../agents/estimator.md).

## Reproducing

[DEVELOPING.md](DEVELOPING.md) has the benchmark harnesses and how to run the paper experiments.
