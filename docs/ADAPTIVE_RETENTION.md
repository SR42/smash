# Adaptive retention: how long to keep pages uncompressed

Smash pays for memory with CPU in two places:

1. **Uncompressed retention.** A page is compressed once it has been idle for
   the cold floor (10 s). If it comes back too soon, the per-page back-off
   (`recompress_count_`) doubles its next wait. "Too soon" means within the
   thrash window, which is `SMASH_THRASH_WINDOW_TICKS` and defaults to the
   cold floor.
2. **Retained compressed copies.** #193 (`SMASH_KEEP_BLOB`) keeps the blob of
   a page after a read refault. If the page goes cold again unchanged, that
   blob is reused instead of being recompressed.

This study asks how both should adapt. It covers:

- a cost model;
- a per-page trace of real runs;
- a simulator that replays candidate policies against an offline oracle;
- a prototype, `SMASH_RETENTION=breakeven`;
- live measurements.

Everything below is measured unless it is labelled *hypothesis*.

## 1. Cost model

The objective uses one exchange rate, **λ**: how many CPU-seconds one GiB
held uncompressed for one second is worth (CPU-s per GiB·s). For one run,

    J(λ) = CPU_compress + CPU_fault + λ · (GiB·s held uncompressed that could have been compressed)

Minimising J for each λ traces out the RSS-vs-CPU Pareto frontier.

**Choosing λ.** A rough cloud price ratio puts λ near 0.1. One vCPU-hour costs
about as much as 8 to 10 GiB-hours of RAM, so λ ≈ 0.08 to 0.125. That is an
assumption about prices, not a measurement. Tables report λ from 0.03 to 4.

**One compression.** A page gap is an idle period between two accesses.
Compressing a gap of length g:

- saves m·g bytes·s, where m = 4096 − blob size;
- costs c = c_comp + c_fault if the gap ends in an access;
- costs only c_comp if the gap ends in a free.

Measured costs, on the x86-64 test host from the traces and the live master runs:

| term | value | source |
|---|---|---|
| codec time per page | 3.6 µs mean (Unbound), 5.4–5.8 µs (Jupyter, clangd) | trace `aux` field (codec µs) |
| other compressor CPU per compression | ≈ 12 µs | Unbound no-auth W sweep: Δ compressor CPU / Δ compressions, 12–19 µs per compression in total |
| fault service | 10–14 µs mean | `smash_fault_service_seconds` sum / count |

The simulator uses c_comp = 12 µs + the per-bucket codec time and
c_fault = 14 µs.

The **break-even gap** is

    g* = c / (λ · m)

For c ≈ 30 µs and m ≈ 3.4 KB this gives g* ≈ 9.5/λ seconds. At λ ≈ 1 that
is the current 10 s floor. Nothing in the existing code chose 10 s from this
formula; the match is a coincidence.

**Existing mechanisms this builds on.** None of these is duplicated:

- the per-page back-off (`recompress_count_`, `comp_age_`);
- the rate-based bucket bias;
- TAP refault probation;
- the C1b adaptive cap;
- `SMASH_CPU_PRESSURE_CAP`;
- the SLO controller (`health_.multX256` scales the floor);
- the cgroup/PSI policy;
- `SMASH_PROFILE`.

The prototype changes one input of the back-off: the thrash window.

## 2. Competitive ratio (ski rental with invisible reads)

On the uffd-wp path without the idle bitmap, a read of a resident page is
invisible. Writes and refaults are visible. Consider the ski-rental policy:
compress once the time since the last visible access reaches T* = c/(λm).
Split time into epochs that each start at a visible access.

- **The epoch ends with a visible write at w < T*.**
  - Online pays λmw.
  - Every policy pays at least min(λmw, c) = λmw.
  - Ratio: 1.
- **The page is compressed at T* and the next access refaults at r ≥ T*.**
  - Online pays λmT* + c = 2c.
  - Invisible reads may split [0, r] into true gaps h_1 … h_k. The oracle
    pays Σ min(λm·h_j, c) for them.
  - min(λm·x, c) is subadditive, so that sum is at least min(λm·r, c) = c.
  - Ratio: at most 2.
- **The page is compressed at T* and then freed.**
  - Online pays λmT* + c_comp = c + c_comp.
  - The oracle pays at least c_comp.
  - Ratio: at most 2 + c_fault/c_comp, which is ≈ 2.8 here.

So the deterministic ski rental is 2-competitive per access-ended epoch even
though reads are invisible. Decisions are made on a 1 s tick, which adds at
most λm·(1 tick) per epoch.

Smash's policy is not plain ski rental. It keeps a per-page history: the
back-off doubles a page's wait after each thrash refault. That makes it a
learning-augmented ski rental, in which the prediction is "this page's last
reuse distance".

*Hypothesis, not proven:* with the thrash test set to "the refault came before
g*", the back-off keeps the 2-competitive bound on pages whose reuse distance
is stationary. The bound is lost only while a page's reuse distance is
changing. `SMASH_RETENTION=breakeven` implements exactly that thrash test.

## 3. Trace and simulator

**Trace.** Build with `-DSMASH_RETENTION_TRACE=ON`
(`src/util/retention_trace.h`). Each run logs per-page events, 24 B each:

- compress (idle ticks, bucket, blob size, snapshot hash, codec µs);
- read refault and write refault;
- write seen by Phase 1;
- free.

The buffer is written with raw syscalls. Otherwise smash's own interposition
and external-mapping tracking compressed the trace buffer. The first Unbound
trace showed 3.07M compressions and 1.42 GiB RSS from that.

Traces were taken with:

- `SMASH_COLD_TIMEOUT_SEC=1`, `SMASH_RECOMPRESS_BACKOFF=0` and
  `SMASH_PREFETCH=off`, so every idle gap of 1 s or more is observed;
- six workloads: Unbound (with and without the upstream authoritative
  server), Redis, SQLite, clangd and Jupyter.

**Simulator.** `tools/retention_sim/retention_sim.py` replays the trace.

- Reads on resident pages are invisible to the policy.
- A read of a compressed page is a refault.
- Blob size and content hash come from the trace.

The policies replayed are:

| name | policy |
|---|---|
| master | floor T, window W, back-off as in `compressor_thread.h`, bucket bias, rc decay, TAP credit = floor/2 |
| fixed | no back-off |
| bewin | break-even window: master with W = clamp(c/(λ·m_bucket)) |
| ski, skibo | pure ski rental, without and with back-off |
| aimd | AIMD controller of the window |
| pi | PI controller holding a CPU budget |
| quant | per-bucket reuse-distance quantile |
| pay | low floor after a compression that paid |
| two | two-level per-bucket floor by unpaid share |
| keep | kept-blob controllers: none, all, adaptive |

Each policy is compared with an oracle that knows every access. The oracle
compresses a gap at its start if and only if λmg > c. "oracle+2s" is the same
oracle waiting 2 s first. `frontier.py` and `cross.py` build the tables.

**Validation against live runs.** Under master T10/W10 on the Unbound trace,
the simulator gives 802K compressions and 927 MiB saved. A live master run
holds about 267K compressed pages in a 165 MB store, which is ≈ 880 MB saved.

### Unbound's upstream

The Unbound numbers in the task, and the old `ub_run.sh` runs, had no
authoritative server on :5301. Every recursion failed, so the cache held
SERVFAIL entries. `res.log` shows mostly recursions and no cache answers. The
last start of the auth server in `~/tmp/esteval/unbound/auth.log` was Dec 9.

With the auth server running, a master run reaches:

- 1.13 GiB peak and about 850 MB hot RSS;
- 1.22M compressions and 846K faults;
- 36.7 s compressor CPU;
- DNS p50 2.05 ms and p99 14.9 ms.

Both setups are reported: `unbound` (with auth) and `ubnoauth` (matching the
old runs).

## 4. Frontier results

The table below shows J(λ)/J_oracle(λ). λ is in CPU-s per GiB·s and the
columns are 0.125, 0.25, 0.5 and 1. "master (T10 W10)" is today's default.
Every other row is its policy family's **best member in hindsight** for that
λ, so those rows are optimistic for an online policy.

| workload | master T10 W10 | best master T/W | bewin | ski | aimd | pi | oracle+2s |
|---|---|---|---|---|---|---|---|
| Unbound (auth) | 2.42 / 1.95 / 1.85 / 2.08 | 1.82 / 1.75 / 1.78 / 1.87 | 1.85 / 1.75 / 1.76 / 1.77 | 1.69 / 1.89 / 1.80 / 1.78 | 1.44 / 1.84 / 2.52 / 3.68 | 1.82 / 1.77 / 1.82 / 2.12 | 1.02 / 1.04 / 1.07 / 1.14 |
| Unbound (no auth) | 2.20 / 1.79 / 1.73 / 1.97 | 1.64 / 1.59 / 1.63 / 1.75 | 1.67 / 1.58 / 1.61 / 1.64 | 1.46 / 1.81 / 1.76 / 1.75 | 1.47 / 1.72 / 2.12 / 2.89 | 1.62 / 1.61 / 1.68 / 1.80 | 1.02 / 1.04 / 1.07 / 1.14 |
| Redis | 2.16 / 1.72 / 1.55 / 1.61 | 1.61 / 1.57 / 1.54 / 1.56 | 1.63 / 1.57 / 1.50 / 1.47 | 1.88 / 1.64 / 1.52 / 1.42 | 1.58 / 1.76 / 1.96 / 2.32 | 1.70 / 1.59 / 1.58 / 1.51 | 1.02 / 1.03 / 1.06 / 1.11 |
| SQLite | 2.21 / 1.46 / 1.52 / 1.65 | 1.94 / 1.29 / 1.36 / 1.44 | 1.95 / 1.31 / 1.36 / 1.43 | 1.01 / 1.16 / 1.53 / 1.71 | 1.93 / 1.29 / 1.38 / 1.53 | 2.50 / 1.61 / 1.63 / 1.70 | 1.01 / 1.13 / 1.14 / 1.16 |
| Jupyter | 1.67 / 2.05 / 2.80 / 4.27 | 1.53 / 1.77 / 2.24 / 3.18 | 1.38 / 1.55 / 1.89 / 2.56 | 1.22 / 1.28 / 1.40 / 1.64 | 2.27 / 3.94 / 7.24 / 13.7 | 1.50 / 1.72 / 2.14 / 2.97 | 1.05 / 1.09 / 1.15 / 1.27 |
| clangd | 4.34 / 5.26 / 7.18 / 10.6 | 4.15 / 4.98 / 6.73 / 9.90 | 4.05 / 4.85 / 6.55 / 9.62 | 4.09 / 4.88 / 6.58 / 9.65 | 13.8 / 18.9 / 28.1 / 44.0 | 4.67 / 5.49 / 7.29 / 10.6 | 1.04 / 1.07 / 1.12 / 1.21 |

What the frontier shows:

- **Most of the gap is foresight.** The oracle that waits 2 s is within 2–27%
  of the full oracle. Every online policy that uses back-off stays 1.3–2.2×
  above it on Unbound, Redis and SQLite. That matches the ski-rental bound of
  2 (2.8 for free-ended gaps).
- **Feedback controllers of the window are erratic across workloads.**
  - AIMD is the best online policy on Unbound at λ = 0.125, but it reaches
    3.7× on Unbound at λ = 1, 13.7× on Jupyter and 44× on clangd.
  - PI holding a CPU budget is no better than a fixed window anywhere.
  - Neither is a candidate.
- **The per-bucket break-even window lies on the fixed-window curve.** For
  example, on Unbound:

  | policy | CPU | RSS |
  |---|---|---|
  | bewin T10, λ = 0.5 | −17.2% | +72 MiB |
  | master W20 | −14.1% | +58 MiB |
  | master W30 | −24.2% | +107 MiB |

  Interpolated, the fixed W gives +73 MiB at the same CPU, so bewin buys
  nothing there. It does slightly better than the interpolated fixed W on
  Redis (−14.3% / +11 MiB against W20's −10.5% / +13) and on clangd. Its
  value is mainly that it replaces a tick count with a price that has a unit
  and that self-calibrates to measured codec and fault costs.
- **The floor is a separate, workload-specific choice.** Lowering it is
  almost free on Jupyter (T5: −92 MiB at equal CPU) and helps Unbound (T5/T6
  with W20 Pareto-dominates master). It costs SQLite +84 to +91% CPU at
  T5/T6, because its rows come back 5–9 s after going cold. No floor is
  better for all six workloads.
- **Pure ski rental (no history) wins only where pages do not come back.**
  That is Jupyter, and SQLite at low λ. Elsewhere it loses to the back-off.
  Per-page history matters.
- **No policy Pareto-dominates master on all six traces** (`cross.txt`). Only
  master T5/W20 and bewin T5 at λ 0.5 dominate it on four of the six.
- **clangd's ratios are 4–10× even for ski rental.** That is above the bound
  derived above, so it is not explained by foresight alone.
  - The oracle saves 2967 MiB against master's 2858 MiB, using 98K instead of
    157K compressions. The ratio is large because J_oracle's memory term is
    tiny.
  - *Hypothesis:* simulator accounting (for example, gaps that start before
    the replay first sees the page) rather than policy.
  - The clangd oracle column is not used for any conclusion.

## 5. Kept blobs (#193)

The kept blob is the #193 mechanism:

- keep the blob after a read refault;
- the first Phase 1 write after the restore is the restore's own write, so
  skip it (`kept_armed_`);
- release the blob on a later write;
- reuse it if the snapshot hash matches.

The trace confirms the skip is needed. Every read refault is followed by
exactly one Phase 1 write 1–4 s later, and 85% of the time the next
compression's snapshot is unchanged.

The table shows master T10/W10 over each hot window. "All" means keep every
blob (#193's cap never binds here). "Adaptive" means per-bucket expected
value at price λ, with 1/32 exploration.

| workload | keep-all: hits / tries | CPU saved | held (mean) | adaptive at λ 0.5: hits / CPU saved / held | keep-all with W30 |
|---|---|---|---|---|---|
| Unbound (auth) | 219K / 419K | 1.47 s of 26.4 (5.6%) | 13.2 MiB | 150K / 1.04 s / 5.3 MiB | 1.13 s, 14.2 MiB |
| Unbound (no auth) | 23K / 196K | 0.04 s of 13.0 (0.3%) | 4.8 MiB | 0.5K / 0.00 s / 0.3 MiB | −0.02 s |
| Redis | 120K / 238K | 0.13 s of 6.6 (2.0%) | 3.6 MiB | 12K / 0.10 s / 1.1 MiB | 0.00 s |
| SQLite | 5 / 2455 | 0 | 0.06 MiB | 0 | 0 |
| Jupyter | 35K / 40K | 0.41 s of 16.3 (2.5%) | 5.0 MiB | 0.6K / 0.01 s / 0.1 MiB | 0.41 s |
| clangd | 2.4K / 3.5K | 0.02 s of 4.3 | 0.1 MiB | 0.2K / 0 / 0 | 0.00 s |

A kept blob is worth keeping when the CPU it saves exceeds λ × the memory it
holds:

- **Unbound with auth:** about 1.47 − λ·1.9 CPU-s, positive for λ < 0.8.
- **Jupyter:** positive for λ < 0.5.
- **Redis, SQLite, clangd and Unbound without auth:** the value is near zero
  or negative.

The adaptive controller keeps almost nothing at λ ≥ 1 everywhere, and nothing
on SQLite. Two effects shrink the value further:

- A longer thrash window (W30, or the break-even window) removes most of it:
  - Redis drops from 0.13 s to 0.003 s;
  - Unbound with auth drops from 1.47 s to 1.13 s.
- The simulator's held memory is the blobs only. #193's live RSS deltas are
  larger:
  - Redis: +16 MiB;
  - SQLite: +43 MB;
  - Unbound: +14 MiB.

  *Hypothesis:* the extra is store fragmentation from pinned blobs.

## 6. Prototype: `SMASH_RETENTION=breakeven`

`src/compress/retention.h` holds the pure helpers (`breakEvenTicks`, env
parsing). The rest is in `src/compress/compressor_thread.h`.

How it works:

- **Window per page.** When a page is compressed, it is stamped with its
  bucket's window. The bucket is (arena, size class) or the large-allocation
  page-count bucket. Pages without a span share one extra accumulator slot.
  Zero pages and buckets not yet measured take the pooled window of all
  buckets.
- **Recomputing the windows.** Every 16 ticks the coordinator recomputes, for
  each bucket, `W = ceil(c / (λ · m))` clamped to [floor, 120] ticks.
  - m is the bucket's mean bytes saved.
  - c is the bucket's mean codec time + 12 µs + the process's measured mean
    fault service time (EMA).
  - The sums are halved after each recompute, so they track recent pages.
- **Uses of the window.** `thrashRefault()` and the rc decay
  (`decayCompressedRecompressCount`) read the page's window in place of
  `thrash_window_`.
- **Observability.** Metrics `smash_retention_window_seconds`, `_buckets`,
  `_window_updates_total`, `_stamped_total` and `_price`, plus a SIGUSR2
  field `retention_w=mean/stamped`.
- **Knobs.**
  - `SMASH_RETENTION_PRICE` (λ, default 0.5);
  - `SMASH_RETENTION_WMIN_SEC` (default: the cold floor);
  - `SMASH_RETENTION_WMAX_SEC` (default 120);
  - `SMASH_RETENTION_FIXED_US` (default 12).

The cold floor is unchanged. The simulator shows the floor is a separate,
workload-specific choice; `SMASH_COLD_TIMEOUT_SEC` and `SMASH_PROFILE` already
set it.

Live smoke run, Unbound with auth, λ = 0.5, compared with the master smoke
run:

| metric | breakeven λ 0.5 | master |
|---|---|---|
| mean window | 24.75 s over 41 buckets | — |
| compressions | 1.007M | 1.22M |
| compressor CPU | 31.7 s | 36.7 s |
| mean fault service | 13.1 µs | — |

### Live campaign

The campaign ran on the x86-64 test host (192 cores), 3 interleaved reps with the order
shuffled per round. The configurations were:

| config | build | settings |
|---|---|---|
| master | origin/master ab37f99f | default |
| w25 | master | `SMASH_THRASH_WINDOW_TICKS=25` (the fixed window nearest the prototype's live mean window) |
| be05 | this branch | `SMASH_RETENTION=breakeven SMASH_RETENTION_PRICE=0.5` |

Columns:

- **RSS** is mean hot-phase RSS. For SQLite it is steady RSS, in MB.
- **CPU** is compressor CPU over the hot window, from
  `smash_compressor_cpu_seconds_total`.
- **comps** and **faults** are counted over the same window.
- **p50/p99** are request latency: DNS for Unbound, `GET`/`SET` for Redis,
  cold-row reads for SQLite, hover for clangd, cell execution for Jupyter.

The table gives medians; ranges are in the next paragraph. One run,
`sqlite-be05-2`, started at load1 4.17 (flagged). Every other run started
below 4.

| workload | config | RSS | CPU s | comps | faults | p50 | p99 | dRSS | dCPU |
|---|---|---|---|---|---|---|---|---|---|
| Unbound (auth) | master | 830 MiB | 25.83 | 842K | 675K | 2.00 ms | 15.65 ms | | |
| | w25 | 886 | 21.51 | 694K | 579K | 1.73 | 10.97 | +55 (+6.7%) | −16.7% |
| | be05 | 901 | 18.76 | 623K | 463K | 1.66 | 6.48 | +70 (+8.5%) | −27.4% |
| Unbound phases | master | 842 | 50.48 | 1.69M | 1.27M | 1.68 | 11.29 | | |
| | w25 | 948 | 42.13 | 1.37M | 999K | 1.37 | 8.21 | +106 (+12.6%) | −16.5% |
| | be05 | 968 | 42.32 | 1.20M | 886K | 1.34 | 15.51 | +126 (+15.0%) | −16.2% |
| Redis | master | 296 | 8.39 | 270K | 237K | 0.21 | 0.41 | | |
| | w25 | 321 | 7.07 | 208K | 192K | 0.21 | 0.42 | +25 (+8.5%) | −15.7% |
| | be05 | 301 | 8.04 | 258K | 228K | 0.22 | 0.44 | +5 (+1.7%) | −4.2% |
| SQLite | master | 340 MB | 2.89 | 56.0K | 13.2K | 2.7 µs | 5.9 µs | | |
| | w25 | 340 | 2.96 | 56.2K | 12.6K | 4.1 | 6.0 | −1 | +2.5% |
| | be05 | 340 | 2.82 | 54.5K | 13.6K | 4.2 | 5.9 | +0 | −2.5% |
| clangd | master | 1416 MiB | 34.75 | 258K | 94K | 2.04 ms | 394 ms | | |
| | w25 | 1399 | 34.52 | 256K | 92K | 1.98 | 435 | −17 | −0.7% |
| | be05 | 1402 | 35.26 | 251K | 96K | 1.84 | 408 | −14 | +1.5% |
| Jupyter | master | 1817 MiB | 82.11 | 414K | 2.6K | 8.3 ms | 15.3 ms | | |
| | w25 | 1825 | 82.16 | 410K | 2.6K | 8.8 | 15.7 | +8 | +0.1% |
| | be05 | 1825 | 84.17 | 414K | 2.6K | 8.9 | 22.3 | +8 | +2.5% |

Ranges (min–max over 3 runs):

- **Unbound:**

  | config | CPU s | RSS MiB | p99 ms |
  |---|---|---|---|
  | be05 | 18.26–19.00 | 892–907 | 6.30–7.36 |
  | master | 22.43–27.95 | 825–844 | 14.8–17.2 |
  | w25 | 21.41–21.88 | — | 9.0–12.0 |

  Over the whole run, be05 used 31.0 s of compressor CPU (30.9–31.5) against
  master's 36.4 s (35.4–40.3).
- **Unbound phases:**

  | config | CPU s | RSS MiB |
  |---|---|---|
  | be05 | 40.7–43.0 | 957–978 |
  | w25 | 39.9–45.5 | 936–951 |
  | master | 48.9–52.3 | 839–861 |
- **Redis:**

  | config | CPU s | RSS MiB |
  |---|---|---|
  | be05 | 7.67–8.15 | 298–306 |
  | master | 8.27–8.42 | 290–298 |
- **SQLite, clangd and Jupyter:** the differences are inside the run-to-run
  ranges. Jupyter's be05 p99 is 19.2–28.0 ms against master's 14.3–26.1 ms.

Fault service time (the SMASH_REPORT histogram) has p50 ≤ 10 µs and
p99 ≤ 50 µs in every Unbound and Redis configuration.

**Reading the table.**

- **Unbound (auth).** The prototype moves along the RSS-vs-CPU curve. It
  buys 27% less compressor CPU and 2.4× lower DNS p99 for 8.5% more RSS.
  Against the fixed W25, it is 2.8 s cheaper in CPU for 15 MiB more RSS, at a
  better rate than master→W25 (4.3 s for 55 MiB).
- **Unbound phases and Redis.** It is no better than a fixed window:
  - Unbound phases: the same CPU as W25 for 20 MiB more RSS.
  - Redis: a smaller step along the same curve.
- **Low-refault workloads (SQLite, clangd, Jupyter).** Nothing changes, as the
  simulator predicted.

**J at the default price, λ = 0.5.** Here ΔJ = ΔCPU + λ · ΔRSS · window
length.

| workload | ΔJ (CPU-s) | window | meaning |
|---|---|---|---|
| Unbound | −2.1 | 145 s | better than master |
| Redis | −0.06 | 118 s | neutral |
| Unbound phases | +11.5 | 320 s | worse; W25 is +8.2 |

On the phase workload the live RSS cost per extra window-second is higher
than the simulator's blob-only accounting. *Hypothesis:* store fragmentation
and the larger working set in the wide phase.

### Phase change (convergence)

The Unbound run has four 80 s phases (`dnsphase.py`):

| phase | starts at | Zipf | hot set (seed) |
|---|---|---|---|
| 0 | 0 s | 1.0 | 7 |
| 1 | 80 s | 1.0 | 8 (new hot set) |
| 2 | 160 s | 0.8 (wider set) | 8 |
| 3 | 240 s | 1.2 (narrower set) | 8 |

Median of 3 runs (`converge.py`). t90 is the time to cover 90% of the RSS move
after the boundary. Settle is the time until the 15 s compression rate stays
within 25% of the phase's final rate.

| config | phase | RSS MiB (move) | t90 s | comp/s | settle s | mean window s |
|---|---|---|---|---|---|---|
| master | 1 new hot set | 840 (+26) | 10 | 5439 | 60 | — |
| master | 2 wider | 1014 (+168) | 25 | 6248 | 44 | — |
| master | 3 narrower | 657 (−357) | 45 | 2863 | 49 | — |
| w25 | 1 | 916 (+41) | 60 | 4508 | 60 | — |
| w25 | 2 | 1125 (+214) | 45 | 3970 | 58 | — |
| w25 | 3 | 767 (−358) | 60 | 2540 | 52 | — |
| be05 | 1 | 918 (−10) | 55 | 4309 | 60 | 26.0 |
| be05 | 2 | 1142 (+232) | 50 | 3283 | 66 | 24.7 |
| be05 | 3 | 793 (−355) | 65 | 2903 | 54 | 24.4 |

- The prototype adapts in both directions: RSS grows when the working set
  widens and falls when it narrows.
- It settles within 50–66 s of a change; master settles in 44–60 s.
- Its window is price-driven, not workload-driven. It moves only with the
  measured costs: 29.8 s in phase 0, falling to 24.4 s as the fault-cost EMA
  settles.
- The extra settling time over master is the longer window itself. A page
  needs up to W seconds compressed before its back-off can relax.

## 7. Correctness

The change is a pure policy change. It alters only how long a refaulted page
waits before its next compression, through the thrash classification that
feeds the existing back-off. It does not add or change:

- a page state or a state transition;
- a lock, a protection change, or a fault-path step.

The new per-page byte (`be_win_`) is written by the compressing worker while
it holds the page lock, next to `compressed_[i]`. It is read with relaxed
loads by the fault handler's thrash classification (after the restore) and by
Phase 1's rc decay, exactly like `comp_age_`. A stale value can only
misclassify one refault as thrash or benign. The shared `thrash_window_` has
the same exposure when it changes between ticks.

Nothing new is reachable in the models:

- In `model/SmashCoreConc.lean`, the compressor's begin step
  (ACTIVE/MONITORING → COMPRESSING) is enabled on every such page,
  independent of cold counts. Its `reachable_safe` theorem quantifies over
  every interleaving.
- A policy that only decides *when* that step fires on *which* page therefore
  produces a subset of the modelled behaviours.
- The TLA+ `SmashCore` threshold (`ColdThreshold`) is a constant of the same
  kind.

The standing TLA+/Lean requirement for page-state or fault-path changes
therefore does not apply.

Tests:

- **`test_retention`** (unit): `breakEvenTicks` arithmetic, clamps and
  degenerate arguments, and env parsing.
- **`test_retention_breakeven` and `_large_only`** (regression, row in
  `tests/ci/check_regression_coverage.py`):
  - A page compressed after the bucket windows are published, with
    λ = 0.0001 so W = 20, refaults 6 s later. It must be classified thrash.
    The default 1-tick window says benign.
  - A page compressed before any window existed must still be classified
    benign.
  - The test fails on master (no window published, `retention_w` missing) and
    passes on the branch.

A shared window of 0 still wins over the stamps, so
`SMASH_THRASH_WINDOW_TICKS=0` and `SMASH_THRASH_BACKOFF_LEGACY=1` keep their
"every refault is thrash" meaning.

Full ctest on the x86-64 test host (Linux x86_64, Release):

- gcc: 251/251 pass;
- clang 15.0.7: 251/251 pass;
- `check_regression_coverage.py`: "OK: 165 regression tests ran and passed
  ... with no skip" for both compilers, including
  `test_retention_breakeven(_large_only)`.

macOS is left to CI.

## 8. Recommendation

### Retention

1. **Keep `SMASH_RETENTION=breakeven` opt-in. Do not make it the default.**
   - It does not Pareto-dominate master on the live workloads. It trades RSS
     for CPU, as every longer window does.
   - At λ = 0.5 it is better than master on Unbound with auth, neutral on
     Redis, and worse on the phase workload.
   - What it adds over `SMASH_THRASH_WINDOW_TICKS` is a dial with a unit (a
     price) that calibrates itself to the machine's measured codec and fault
     costs and to each bucket's compression ratio.
2. **Today's default is already the break-even point for λ ≈ 1.** With
   c ≈ 30 µs and m ≈ 3.4 KB, g* ≈ 9.5 s ≈ the 10 s floor and window. A
   deployment that values memory less than that (λ < 1) can set
   `SMASH_RETENTION_PRICE`. Making that the default would be a choice of
   price, not a better algorithm.
3. **Do not pursue AIMD or PI control of the window.** Both are erratic across
   workloads in the simulator, at 3.7–44× the oracle at λ = 1.
4. **The cold floor is the larger, workload-specific lever.**
   - Jupyter: −92 MiB at T5 at equal CPU.
   - Unbound: T5/T6 with W20 dominates master.
   - SQLite: +84% CPU at T5/T6.

   It belongs in `SMASH_PROFILE`, not in a global default.

### #193 (kept blobs)

**Fold #193 into a priced, adaptive kept-blob controller instead of merging
it with its static cap.** Do not close it yet: its mechanism is right and
should be kept. The cap is what is wrong.

- **What makes the mechanism right.** It keeps the blob on a read refault,
  skips the restore's own write, releases on a later write, and verifies by
  hash. The trace confirms all of this: one Phase 1 write follows every read
  refault, and 85% of the next snapshots are unchanged.
- **Why the static cap is wrong.** Its max(32 MiB, heap/16) never binds in
  these workloads. The simulator shows the value of keeping is concentrated:
  - Unbound with auth: 1.47 s CPU saved per 145 s, 5.6% of compressor CPU,
    for 13 MiB of blobs;
  - Jupyter: 0.41 s, 2.5%;
  - Redis: 0.13 s, 2%;
  - SQLite, clangd, Unbound without auth: about 0.

  #193's measured RSS costs (+43 MB SQLite, +16 MiB and +1.5 s CPU Redis) are
  paid where nothing is gained.
- **What the adaptive controller does.** It keeps per bucket only while
  hit rate × codec time > λ × blob bytes × expected hold, with 1/32
  exploration. At λ = 0.5 it keeps 5.3 MiB on Unbound with auth and saves
  1.04 s (ΔJ ≈ −0.67 CPU-s over 145 s). On SQLite and clangd it keeps
  nothing, and on Redis and Unbound without auth 0.3–1.1 MiB.
- **Priority: low.** The ceiling is a few percent of compressor CPU, and it
  shrinks further with longer thrash windows. With W30, Redis drops to
  0.003 s and Unbound with auth to 1.13 s. So it interacts with
  `SMASH_RETENTION`: the two should share λ.

## Reproducing

See `tools/retention_sim/README.md`. The traces are on the x86-64 test host under
`~/adaptret-tools/runs/*-trace/`. The simulator and frontier commands are:

    retention_sim.py TRACE --window A:B --jobs 64 --policies all,grid --json sim.json
    frontier.py name=sim.json
    cross.py name=sim.json ...
