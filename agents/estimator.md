# Estimating savings before a run: `SMASH_MODE=observe` and `smash-estimate`

From upstream #118. Two ways to find out how much smash would save before running it for real:

| | `SMASH_MODE=observe` | `smash-estimate <pid>` |
|---|---|---|
| Needs | preload and restart | nothing (Linux, a running process) |
| Allocator | smash's (full or `SMASH_LARGE_ONLY=1`) | the application's own (glibc, jemalloc, ...) |
| Cold detection | smash's own (floors, ROI gate, back-offs, shadow cap) | idle over one window |
| Compression | smash's codec and gates per page, blob thrown away | zstd-1 on a random sample |
| Faults back | projected (see below) | not estimated |
| Output | `[smash observe]` lines on stderr, a JSON file | text or `--json` |

## Observe mode (`SMASH_MODE=observe`)

```
LD_PRELOAD=libsmash.so SMASH_MODE=observe SMASH_OBSERVE_REPORT=/var/tmp/smash.json ./server
LD_PRELOAD=libsmash.so SMASH_MODE=observe SMASH_LARGE_ONLY=1 ./server       # large-only
```

`getSmashMode()` says `Full` for `observe`: the allocator is the one a run uses. Only the compressor differs (`compressor_thread.h`, `observe_`, `obs_*`, the block above `runStatsInit`).

- **`compressPage()`** takes its deferred path up to the blob: the claim (a CAS out of ACTIVE, like every other), the ROI gate with its probe, tier selection, the snapshot, `zeroFreeSlots`, the codec, the ratio gate, and the bucket's statistics, so later decisions are the ones a run would make. Then the blob is dropped and the page goes back to the state it had (`back`: ACTIVE, or ACTIVE_MONITORING for a page Phase 3 watches). Nothing is stored, protected, dropped or written. The run's counters (`cp_stored` and the bytes behind the exit report and the metrics) do not move: nothing was compressed.
- **The snapshot** is read through `/proc/self/mem` (`readPageViaMem`), which needs no protection change and returns an error for a page that is gone, or directly under a scanning tracker, as in a run. Where a run falls back to making the page writable (no `/proc/self/mem`), observe mode copies it as it is: making it writable would end the watch (`test_observe_no_mem`).
- **A stage per page** mirrors deferred reclaim. `kObsShadow` at the snapshot; after `getDeferredReclaimDelay()` nominal ticks Phase 1 reads the page again and compares a hash of its contents, free slots zeroed, with the snapshot's, which is the reclaim phase's check before it drops a frame. Equal: `kObsReclaimed`, a run would have dropped the frame. Changed, or a write the tracker reports first: a *discard*, which costs a run nothing. Any access the tracker reports on a reclaimed page is a **projected fault back**; a free is not (`freed_while_compressed`).
- **A projected fault back backs the page off** as a real one does (`recompress_count_`, so twice the wait before the next compression). Without it a page touched once a period is projected compressed and faulted back every period; a run gives up after two (`test_observe_backoff`: 16 MiB rewritten every 5 s, 2 faults back per page in 8 periods, 7 without). This branch only.
- **The shadow cap** (`SMASH_SHADOW_CAP_DIV`) counts the blobs of the pages in `kObsShadow`, so a heap that goes cold at once is projected over the ticks a run takes for it (`test_observe_shadow_cap`). Counting none, the whole heap was projected in one tick. This branch only.
- **Never in observe mode**: PROT_NONE of any kind (the read check's `armReadBatch`, `escalateBatch`, `escalateToDeepMonitoring`), `makeReadableForSnapshot`, a charge to the VMA budget for a compression, `SMASH_THP_UNIT` (a unit is compressed and rolled back whole; it says so and stays off). Since no page is ever COMPRESSED, the reclaim phase, the deferred-`madvise` sweep, spill and prefetch find nothing to do.

### Write and read tracking

Observe mode uses the write tracker a run would (`SMASH_WRITE_TRACK`, the report's `write_tracking`), with one exception:

- **soft-dirty, uffd-wp**: no page is protected by smash. The kernel write-protects PTEs after each scan; the faults are minor and the application does not see them.
- **PROT_READ monitoring** (`SMASH_SOFTDIRTY=0`): Phase 3 watches pages as in a run; the first write to a watched page takes a SIGSEGV that smash's handler resolves. A watched page that is projected stays watched.
- **No tracker** (`SMASH_WRITE_TRACK=none`, or `auto` on a kernel with neither soft-dirty nor asynchronous uffd-wp): observe mode takes PROT_READ monitoring and says so. A run with no tracker learns of a write from the fault on the page it compressed; a dry run compresses nothing, so with no tracker every page would look cold for ever and none would ever fault back (`test_observe_no_tracker`). Upstream has no such tracker mode; there the kernel without soft-dirty gets PROT_READ in observe mode too.
- **`idle`, `yt`** (root): nothing is protected and reads are seen. The compressor's own two reads of a page (the snapshot, and the compare at the end of the delay) are what the next scan reports, so that scan is not taken for the application's (`own_read_`), and no scan tells a write from a read: every fault back is counted under `refaults_read`. Not run here (root).

Reads are seen only where they leave a mark without a fault: the idle bitmap (root, or `smash-idled`; `read_tracking` `page_idle` or `smash-idled`), which the read check arms before compression as in a run and which a reclaimed page is armed with again, and the scanning trackers. Otherwise `read_tracking` is `none`: a page that is read and never written counts as reclaimed, and its faults back are not projected. A run on the same host would have kept such pages uncompressed with the PROT_NONE read check, which a dry run does not apply. So without read tracking the saving is an upper bound and the fault rate a lower bound for a workload that reads cold-looking memory.

**A page of a transparent huge page** (from upstream #133). The bitmap has one bit for the whole folio, at its head frame. The read check armed such a page by its own frame; the mark, which is read back here before it is trusted, did not take, and the page was armed PROT_NONE instead. A run lost nothing but the huge mapping; observe mode protects nothing, so there the page had no read signal at all, and through `smash-idled`, where nothing is read back, it read as accessed at every check and was never compressed or projected. Both now arm and test the folio's head (`idlePfnForPage`; the daemon's `folioHeadPfn`), where `/proc/kpageflags` can be read and the arena may hold large folios at all (`arenaMayHoldLargeFolios`). One read anywhere in the folio then counts for every armed page of it, as under `SMASH_WRITE_TRACK=idle`; arming a second page of a folio sets the bit again, so a read between the first page's last check and that arm goes unseen for the first. **Not run on this branch: all of it needs root.** `test_observe_read_{root,idled}_{full,large_only}[_thp]` are upstream's tests for it and exit 77 on the dev box; `test_page_idle` checks the head lookup against a flags file it makes.

Upstream's other fix in #133, that Phase 1 tested the idle bit of pages nobody had armed (so with PROT_READ write tracking and the bitmap nothing was ever compressed), was not needed: `idle_armed_` has recorded the armed pages here since this branch's own fix of that defect ([defect-history.md](defect-history.md), "Idle-page read tracking (root only)").

### What a dry run still does to the application

1. **The allocator is smash's.** Full mode replaces malloc for everything, large-only for what it manages. Its bugs, its layout and its metadata are all there. Large-only is the smaller change.
2. **Write tracking**, as above: nothing visible under soft-dirty; under PROT_READ monitoring a fault per first write to a watched page, the EFAULT retry wrappers for syscalls that write into one, and VMAs.
3. **CPU**: a snapshot and a codec run for every page that becomes eligible, and one more read per page at the end of the delay, on the compressor's threads.

### What the projection holds and what it does not

- `projected_saving_bytes` = reclaimed pages × page size − their blob bytes − the blob bytes of pages still in the shadow window (a run holds both). Blob bytes are what `CompressStore::store()` charges (16-byte rounding).
- **Not in it**: the stores' fragmentation and regions that are partly drained, per-page metadata, the memory real faults back would bring back (the projected faults are reported, not subtracted), and `SMASH_BLOB_MAX_MIB`.
- **Not mirrored**: a run does not back a page off for a restore that an allocation on the page caused (`markAllocReopened`); a dry run cannot tell one, and backs off. The bucket's count of pages that came back (`noteBucketOutcome`, the bias for fresh pages of a call site) is not kept. A run steers allocations away from compressed pages under the placement policies (`SMASH_AGE_ORDER`) and cold-arena feedback; in a dry run the pages stay ACTIVE and those see nothing.
- A write that lands between the tracker's scan and the snapshot is reported at the next scan and counted as a discard, although the snapshot already held it.

### Reports

Every `SMASH_OBSERVE_INTERVAL` seconds (default 10; 0 = at exit only) and once more in `stop()`, one line on stderr:

```
[smash observe] interval pid=… t=…s mode=full write_track=softdirty read_track=none rss=…MiB peak_rss=…MiB
  managed=…MiB would_compress=…MiB blob=…MiB projected_saving=…MiB projected_rss=…MiB reduction=…%
  avg_reduction=…% peak_relative=…% refaults=N(w=…,r=…) refault_rate=…% discards=… rejected=…
  hist[rej,<2,2-4,4-8,8-16,16+,zero]=…
```

With `SMASH_OBSERVE_REPORT=path` the same as JSON, written again at every report through a temp file and `rename` (a fork child writes `path.<pid>`); a report that could not be written whole is dropped and the last good one stays. The keys are upstream's: `rss_bytes`, `peak_rss_bytes`, `managed_bytes` (pages in use, from the live bitmap, at report time), `would_compress_bytes` (reclaimed), `shadow_bytes`, `blob_bytes`, `projected_saving_bytes`, `projected_rss_bytes`, `projected_reduction_pct` (saving / current RSS), `avg_projected_reduction_pct` (the time average over ticks), `peak_relative_reduction_pct` (1 − lowest projected RSS / peak RSS), `snapshots`, `rejected` (ratio gate), `zero_pages`, `shadow_discards`, `reclaims`, `refaults_write`, `refaults_read`, `refault_rate_pct` (faults back / reclaims), `freed_while_compressed`, `ratio_hist`. The tracker names are this branch's (`softdirty`, `uffd`, `protread`, `idle`, `yt`), as in the exit report.

The line at exit describes the process as it exits, usually after it has freed its memory: read `avg_reduction` and `peak_relative` there, or an interval line. `SMASH_REPORT` under observe mode says `mode=observe` and that nothing was compressed on purpose; its counts of compressions are 0.

Tests: `test_observe_{full,large_only,protread,no_tracker,no_mem}`, `test_observe_backoff`, `test_observe_shadow_cap`, `test_report_observe` ([tests.md](tests.md)).

## `smash-estimate` (Linux)

```
smash-estimate [--window 10] [--points 3] [--samples 4096] [--method auto] [--json] <pid>
smash-estimate [options] [--warmup 5] [--kill] -- <command> [args...]
```

Upstream's tool as it is (`tools/smash-estimate/`, built by default on Linux, `SMASH_BUILD_ESTIMATE`, installed to `bin/`). It lists the target's anonymous private writable mappings (`/proc/pid/maps`), records the pages present (`pagemap`), resets tracking, waits `--window` seconds reading the tracker at `--points` evenly spaced times, then samples pages that stayed idle, compresses each with zstd-1 under smash's store rules (an all-zero page is free, a blob over 75 % of a page stays uncompressed, 16-byte blob granularity) and scales the mean saving per page by the number of idle pages. The 95 % interval is the sampling variance (with finite-population correction); it says nothing about the idle detection.

**Idle methods** (`--method auto` takes the first that works):

| method | sees | granularity | needs |
|---|---|---|---|
| `idle` | reads and writes | page | root (PFNs) and `CONFIG_IDLE_PAGE_TRACKING` |
| `soft-dirty` | writes; reads through a cap per mapping | page | same uid; a kernel with soft-dirty (x86-64) |
| `referenced` | reads and writes | mapping | same uid |

- `soft-dirty` also clears the referenced bits and caps each mapping's idle bytes by its unreferenced bytes (`smaps` `Referenced`), thinning that mapping's sample pool to match. A VMA that changes during the window (a growing brk heap) gets `VM_SOFTDIRTY` and every page reads dirty; such mappings (more dirty than referenced bytes, which cannot be otherwise) fall back to `referenced`, and the output says so.
- `referenced` cannot say which pages are idle, only how many, so it samples compressibility from all present pages of each mapping.
- `idle` marks every tracked page's frame idle at the start and reads the bitmap at each point. Two fixes from upstream #133, made there after the tool's first runs on a host with the bitmap:
  - **Transparent huge pages.** The bitmap keeps a large folio by its head frame only: a mark on a tail is ignored and a tail always reads "not idle" (`mm/page_idle.c`), while `pagemap` gives every 4 KiB page its own frame number. Every tail of a huge page read as accessed (upstream: `estimate_target` under THP `always`, 2.2 MiB idle of 80). The tool looks up each page's head in `/proc/kpageflags` (`vm::folioHeadPfn`, `src/vm/page_idle.h`, shared with the compressor and `smash-idled`), so one access anywhere in a folio marks all its pages, which is the kernel's granularity, and the output says how many pages were in large folios.
  - **The zero page.** An anonymous page that was read and never written maps the shared zero page: present in `pagemap`, not in RSS, never idle. It was counted as present (128 MiB "present" against 113 MiB RSS). Where frame numbers are visible (root) such pages are skipped, in every method.
- `--method auto` takes `idle` wherever the bitmap opens and `pagemap` shows frame numbers (root), also where soft-dirty works.
- `smash-idled` does not make `idle` unprivileged: the daemon answers for the connecting process's own pages, in one registered range; the estimator needs another process's many mappings.
- **`idle` has not been run on this branch** (root). `test_smash_estimate_idle` and `_idle_thp` exit 77 on the dev box; upstream's results for them are in [tests.md](tests.md).

**Permissions.** Reading page contents is `process_vm_readv`, so ptrace access: root, being the target's parent (`-- <command>`), yama `ptrace_scope=0`, or a target that called `prctl(PR_SET_PTRACER)`. Without it the idle bytes are printed with no savings (exit code 3).

**What it does to the target** (no memory is written): `clear_refs` makes the kernel write-protect and age the target's PTEs (a minor fault on its next write per page; pages look older to reclaim), and a target that uses soft-dirty itself (CRIU, a smash run) loses one window of write data. The `idle` method sets flags in the global page_idle bitmap.

**Classes, and what smash would manage** (a heuristic from `/proc/pid/maps`): `heap` (brk: full mode; large-only only for allocations of `SMASH_LARGE_ALLOC_VM_THRESHOLD` or more), `malloc-arena` (glibc's 64 MiB-aligned thread arenas: full mode only), `anon-mmap` (malloc'd blocks of 1 MiB or more in both modes, or direct mmaps, which need `SMASH_TRACK_EXTERNAL=1`), `stack` (never). The projection assumes every idle page of a class is managed; read the class notes.

**Not modelled**: smash's own layout (call sites in arenas, metadata off the data pages: a glibc heap's chunk headers are touched by frees and consolidation, which overstates touches), the cold floor and the back-offs (the default cold timeout is 10 s: use a window at least that long), faults back, the stores' fragmentation.

Tests: `test_smash_estimate`, `test_smash_estimate_referenced` ([tests.md](tests.md)), unprivileged, so they run in CI; `test_smash_estimate_idle`, `test_smash_estimate_idle_thp` need root or `sudo -n`.

## Comparing the estimates with a run

`bench/validate_estimator.py --build-dir <bench build> --runs 5` (needs `-DSMASH_BUILD_BENCH=ON`; `--methods idle,referenced` runs one glibc configuration per `smash-estimate` method, from upstream #133) runs `bench_sqlite` under glibc with `smash-estimate`, in observe mode and under smash, in random interleaved order, and compares each projection with the measured RSS reduction at the same point of the serving phase.

### Measured here

Development numbers, for no results table: the dev box (8 CPUs, x86-64, kernel 6.8, unprivileged), 2026-12-10, `python3 bench/validate_estimator.py --build-dir <build> --runs 5 --no-sudo` (`bench_sqlite --rows 500000 --cool 5 --serve 60`, measured 25 s into the serving phase; `smash-estimate --window 10`, method `soft-dirty`, attached without root since yama `ptrace_scope` is 0 there; observe mode `write_tracking` `softdirty`, `read_tracking` `none`). Five rounds in random interleaved order, medians; the five runs of each configuration are within 1.5 % of each other in RSS and 0.3 points in the projections.

| | RSS (MiB) | projected / measured reduction |
|---|---|---|
| glibc | 552.2 | `smash-estimate`: **49.0 %** of glibc's RSS |
| observe (smash's allocator, nothing reclaimed) | 583.5 | observe mode: **57.2 %** of its own RSS (331 MiB) |
| smash, full mode | 265.8 | measured: **51.9 %** against glibc, **54.4 %** against observe (318 MiB) |

`smash-estimate` is 2.9 points under the measured reduction, observe mode 2.8 points over it (13 MiB of 318). What observe mode leaves out points the same way as its error: the stores' fragmentation and metadata, and reads it cannot see. Upstream's own measurement of the same script on its host (EPYC 9R14, kernel 6.12, 24 cores, 2026-11-16) had both over, by 6.6 and 10.8 points, with full mode at 44.2 % against glibc; the two hosts and the two libraries differ, so the smaller gap here is not shown to come from this branch's changes to observe mode. One workload: a sanity check, not a calibration.

A pitfall upstream met while measuring: `bench_sqlite`'s in-memory pager rehashes its page cache as the database grows, which reads every page. One such pass lands about 30 s into the serving phase; an estimate whose window holds it reports next to nothing idle, correctly, since a run would decompress everything at that moment too. An estimate is as representative as its window.
