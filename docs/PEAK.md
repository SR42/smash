# Peak RSS: eager fill and the peak guard

Machines are sized for a process's peak resident set, so what smash saves in
the steady state counts only if the peak does not grow. Two switches lower
the peak. Both are **off unless set**. They come from upstream #125; how
eager fill works here differs from upstream's, and the differences are
listed below.

## Overview (moved from CLAUDE.md, 2026-12-23)

From upstream #125; both opt-in, both off unless set. Measurements on this branch and upstream's: [docs/PEAK.md](PEAK.md).

- **Eager fill.** While the committed heap grows by at least max(4 MiB, 1/64 of it) a tick (`updateGrowth`), a page that a scan reports written for the first time is a fill page (`fill_mark_`, one byte per page, allocated only when the switch is set). **Written, not seen**: a block is live from its allocation, and marked when first seen (as upstream marks it) a block filled over 8 s was raised whole in its first tick, compressed unwritten, and every later write was a fault (`test_peak_fill_ahead`). Growth is the committed heap's, so a block allocated whole is a fill for its first tick or two only. A fill page that then goes one tick unwritten has its idle count **raised to the cold floor, once**, and from there it is any cold page: read check, every back-off, both gates. **Upstream compresses it at a floor of 1 through a flag carried into `compressPage`, without the read check**; here it takes the way a cold hint takes. The price is one tick (a paced fill peaks at 0.54 of the bytes written against upstream's 0.41); what it buys is that a fill page that is read all the time is not compressed.
- A page compressed after the raise is an eager page until it has stayed compressed for `kRcDecayColdTicks` (it then counts as kept for its bucket, like any page) or is seen resident again. That is a page that came back: counted (`eager_refaulted_`), and its fault is **not counted against its bucket** (`eagerPage()` in the fault paths), since the bucket's verdict is about pages that waited out the floor. More than a quarter back (of at least 256) switches the raise off for the rest of the process. Upstream counts a fault back at any later time. A raised page that is not yet compressed stays one after the fill is over, until it is compressed or its count starts again; made an ordinary page at the fill's end, the last second of every fill came back against its bucket.
- The mark of a page freed while compressed is cleared in `releaseCompressedPages` (Phase 1 visits live pages only, so nothing else would, and the page's next owner would count as a come-back); a page freed while ACTIVE keeps its mark, which costs the free nothing and changes nothing. The kill switch's drain makes every mark ordinary.
- **Peak guard.** A tick may put into shadow only as many blob bytes as lie between RSS and the process's high-water mark (`armPeakGuard`: `VmHWM`, at least 4 MiB), beside the shadow cap's eighth of the heap, which at the end of a fill is all above the peak: a 256 MiB cold wave at 4:1 raised `VmHWM` by 36 MiB, 6.9 MiB with the guard. Deferred reclaim only; not in observe mode.
- The first soft-dirty scan after the tracker's probe takes a page that is in memory for written (`sd_seed_present_`): the probe's clear took the bits, and pages written before it were raised by the scan that first saw them (`test_softdirty_first_scan`).
- Tests: `test_peak_fill*`, `test_peak_guard`. `bench/run_peak_compare.py` measures peak, average and minimum RSS for glibc, smash and the two switches.

## Where the peak comes from

1. **The fill.** Every page of a bulk load is written during the load, and
   none is cold until the cold timeout (10 s by default) after its last
   write. The process peaks at the whole fill, uncompressed, plus the
   allocator's overhead.
2. **The cold wave.** When a whole fill goes cold at once, each tick may put
   blob bytes worth an eighth of the heap into shadow (`SMASH_SHADOW_CAP_DIV`)
   before the reclaim phase gives the pages' frames back. At the end of a
   fill all of that is above the peak: 256 MiB going cold at about 4:1
   raised `VmHWM` by 36 MiB.

## The switches

**`SMASH_EAGER_FILL=1`.** While the committed heap grows by at least
max(4 MiB, 1/64 of itself) per tick, a page that a scan reports written for
the first time is a fill page. A fill page that then goes one whole tick
unwritten has its idle count raised to the cold floor, once. From there it
is any cold page: the read check, every back-off and both gates apply.

- A page compressed after the raise is an eager page until it has stayed
  compressed for 8 ticks or is seen in memory again. The second is a page
  that came back: it is counted, and its fault is not counted against its
  size class's back-off. Once more than a quarter of the eager compressions
  have come back (of at least 256), the raise stops for the rest of the
  process.
- `SMASH_EAGER_FILL_TAIL=N` (default 1) keeps it on for N ticks after the
  growth stops.
- `SMASH_PRESSURE_LOG`'s tick lines carry `eager=` (eager compressions) and
  `eager_back=` (those that came back), both cumulative.

**`SMASH_PEAK_GUARD=1`.** A tick may put into shadow only as many blob bytes
as lie between the process's RSS and its high-water mark (`VmHWM`), and at
least 4 MiB. Each tick's reclaim widens the room, so a cold wave starts
small and grows instead of arriving at once. Linux and macOS; deferred
reclaim only; off in observe mode.

### Differences from upstream

| | upstream #125 | this branch |
|---|---|---|
| What happens to a fill page | compressed at a floor of 1 tick, through a flag carried into the compression | its idle count is raised to the cold floor, so it also passes the read check |
| When a page becomes a fill page | when a scan first sees it | when a scan first reports it written |
| A fault back that counts as an eager one | at any later time | only until the page has stayed compressed for 8 ticks |

The first costs one tick: a paced fill peaks at 0.54 of the bytes written
here against upstream's 0.41 (its measurement, on its host). What it buys
is that a fill page that is read all the time is not compressed.

The second is a correction. A block is live from its allocation, before it
is written. Marked when first seen, a 192 MiB block filled over 8 s was
raised whole in its first tick and compressed unwritten, and each later
write was a fault on a compressed page: 37 thousand of them, and 448 ms of
system time for the fill against 148 ms.

## Measurements on this branch

Development numbers: an 8-CPU x86-64 box, kernel 6.8, nothing pinned, median
of 3 randomized interleaved runs per configuration. Default cold timeout
(10 s) unless marked. Full mode unless marked. MB = MiB.

```
H="python3 bench/run_peak_compare.py --build-dir build --runs 3 \
   --configs glibc,smash,smash_eager,smash_guard,smash_both"
$H --modes full,large --bench rss                    # 256 MiB paced over 8 s
$H --modes full --bench sqlite                       # SQLite 250K rows
$H --modes full --bench sqlite --sqlite-rows 1000000
$H --modes full --bench sqlite --sqlite-rows 1000000 --sqlite-batch 10000
$H --modes full --bench sqlite --sqlite-rows 1000000 --cold-timeout 1
```

Peak / average / minimum RSS in MB; for SQLite also the serve phase's
operations per second.

| Workload | glibc | smash | + eager | + guard | + both |
|---|---|---|---|---|---|
| Paced fill, 256 MiB over 8 s (both modes) | 261 / 216 / 261 | 268 / 153 / 17 | **144 / 56** / 17 | 268 / 153 / 17 | **144 / 56** / 17 |
| SQLite 250K | 261 / 201 / 180, 114.9K | 293 / 204 / 148, 112.3K | 223 / **130 / 74**, 110.5K | 273 / 212 / 156, 110.9K | **204** / 138 / 90, 111.8K |
| SQLite 1M, one transaction | 862 / 719 / 706, 111.2K | 833 / 530 / 293, 103.7K | 802 / **400 / 226**, 105.6K | 775 / 537 / 301, 104.0K | **762** / 401 / 225, 103.6K |
| SQLite 1M, commit every 10K rows | 864 / 719 / 706, 112.4K | 841 / 516 / 287, 105.1K | 820 / **382** / 231, 105.1K | 775 / 525 / 295, 104.5K | **763** / 389 / **228**, 106.4K |
| SQLite 1M, one transaction, 1 s | 863 / 719 / 706, 112.0K | 801 / 379 / 224, 104.1K | 801 / 380 / 224, 104.9K | **762** / 387 / 224, 105.2K | **762** / 387 / 224, 105.4K |

What the numbers say:

- **A fill written once.** Eager fill takes the paced fill's peak from 268 to
  144 MB (below glibc's 261) and its average from 153 to 56 MB, with the
  same 28 faults back out of 65.6 thousand compressions. The guard does
  nothing here: the peak is the fill itself.
- **SQLite.** Eager fill alone lowers the average by 24-36 % and the peak by
  3-24 %; the fill takes 1-4 % longer (3.62 → 3.75 s at 1M rows) and the
  serve phase's throughput is within 2 % either way. Faults back rise by
  about 5 % at 1M rows (63.7 → 67.0 thousand) and by 40 % at 250K rows
  (14.5 → 20.3 thousand), where the serve phase starts 5 s after the fill.
- **The guard alone** lowers the peak by 7-8 % wherever the cold wave meets
  growth (the SQLite rows), for 1-4 % more average RSS.
- **Both** give the lowest peak on every row: against plain smash 5-30 %
  lower on the SQLite rows and 46 % on the paced fill, and 12-22 % below
  glibc's on the SQLite rows.
- **At a 1 s cold timeout** eager fill changes nothing: a page is cold after
  a second anyway.

`test_peak_fill*` and `test_peak_guard` hold the two mechanisms to this:
RSS growth over a paced fill of 192 MiB at most 0.80 of the bytes written
(0.54 measured, 1.01 with the switch off), and `VmHWM` at most 16 MiB up
over a 256 MiB cold wave (6.9 MiB measured, 36 MiB with the guard off).

## Upstream's measurements

On its own library and host (AMD EPYC 9R14, kernel 6.12, 24 pinned cores,
median of 5), upstream reports for both switches together: peak 6 % (1M
rows, 1 s) to 23 % (250K rows) below plain smash and 57 % on the paced fill,
average RSS 3-19 % lower, and one loss, SQLite with 3M rows in one
transaction, where the serve phase was 8 % slower. Eager fill alone was
neutral there on 1M-row SQLite, with about 59 thousand of 243 thousand eager
compressions discarded in shadow. Those numbers are for upstream's
mechanism, not this one; the 3M-row load has not been run on this branch.

## Limits

- **Growth is the committed heap's.** A block allocated whole and filled over
  time is a fill for its first tick or two only: of 96 MiB filled over 4 s,
  13 MiB was compressed eagerly. Nothing is lost against no eager fill.
- **The last tick of a fill is not eager**: its pages go quiet after the
  growth has stopped, and wait out the cold timeout unless
  `SMASH_EAGER_FILL_TAIL` is raised.
- Not measured here: RocksDB, SQLite at 3M rows, large-only mode on SQLite
  (its pages go to the system allocator there), aarch64, macOS, and both
  switches under the `idle` and `yt` trackers and `SMASH_THP_UNIT`.

## Defaults

Neither switch is on by default, as upstream. For a deployment sized by its
peak: `SMASH_EAGER_FILL=1 SMASH_PEAK_GUARD=1`.
