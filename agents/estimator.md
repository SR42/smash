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

## Overview (moved from CLAUDE.md, 2026-12-23)

From upstream #118; details, what is and is not modelled, and the comparison with real runs in [agents/estimator.md](estimator.md).

- **`SMASH_MODE=observe`** is a dry run inside the compressor. `compressPage()` takes its deferred path up to the blob (claim by CAS, ROI gate, snapshot, codec, ratio gate, bucket statistics), then drops the blob and puts the page back in the state it had. A per-page stage (`obs_stage_`: shadow, then reclaimed once Phase 1 finds the page's hash unchanged after the reclaim delay) stands in for the blob; an access the tracker reports on a reclaimed page is a projected fault back. **Nothing is ever made PROT_NONE, dropped or written in observe mode**: every path that would (`armReadBatch`, `escalateBatch`, `escalateToDeepMonitoring`, `makeReadableForSnapshot`, the snapshot's make-writable fallback) returns first, and a new one must too. The run's counters (`cp_stored`, the bytes) do not move.
- **This branch's additions**: a projected fault back backs the page off like a real one (`recompress_count_`; without it a page touched once a period was projected compressed and faulted back every period, where a run gives up after two: `test_observe_backoff`); the shadow cap counts the blobs of pages in the shadow stage, so a heap going cold at once is projected over the ticks a run takes (`test_observe_shadow_cap`); with no write tracker (`SMASH_WRITE_TRACK=none`, or a kernel that offers none) observe mode watches PROT_READ, since a run with no tracker learns of writes from the faults on what it compressed and a dry run compresses nothing (`test_observe_no_tracker`); under `idle`/`yt` a scan that reports the compressor's own read is not taken for the application's.
- **Reads** are seen page by page only where they leave a mark without a fault (the idle bitmap, `idle`/`yt`). Otherwise a page that is read and never written is projected reclaimed, and **the read hold** (from upstream #134; `SMASH_OBSERVE_REFERENCED=0` switches it off) takes back as many pages as must have been read: every second tick the arena's `Referenced` bytes from smaps, less the dry run's own reads (`noteOwnRead` counts them), then `clear_refs 1`; the largest reading of the last cold floor + 2 ticks, less the pages resident and not reclaimed, is held (`obsReferencedTick`, `obsRefreshHold`). It clears the young bits of the whole process and costs about 14 ms per GiB of resident memory each time. `bench_kv_store`: 12.6 points over a run without it, 0.5 with it (`test_observe_projection_*`).
- The saving also charges what a run writes per compressed page (`kRunMetaPerPage`) and credits the dry run's own arrays. **Upstream's hold for refault back-off is not here**, and its tool's back-off model is opt-in (`smash-estimate --backoff`): they model a bucket that waits twice the floor for good after one page comes back; a run of this branch holds 0 to 2 MiB for back-off where upstream measured 54, and with the model on the tool read 8.8 points under a run on `bench_sqlite`.
- **`smash-estimate <pid>`** (`tools/smash-estimate/`, Linux, upstream's but for that default) needs no preload: it samples a running process's idle anonymous pages, compresses the samples under the store's rules and subtracts smash's footprint.
- `bench/validate_estimator.py` compares both with runs on `bench_sqlite`, `bench_kv_store` and memcached, by RSS component (`SMASH_METRICS_RSS_PARTS`). Here: the tool +0.8 / −17.0 / +0.9 points, observe mode +2.0 / +0.5 / +1.5.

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

Reads are seen only where they leave a mark without a fault: the idle bitmap (root, or `smash-idled`; `read_tracking` `page_idle` or `smash-idled`), which the read check arms before compression as in a run and which a reclaimed page is armed with again, and the scanning trackers. Otherwise `read_tracking` is `none`: a page that is read and never written counts as reclaimed, and its faults back are not projected. A run on the same host would have kept such pages uncompressed with the PROT_NONE read check, which a dry run does not apply. What the dry run has instead, since upstream #134, is a count: how many of the arena's pages the kernel saw touched, from which the projection holds back the pages that must be among the reclaimed ones (the read hold, below). The fault rate stays a lower bound for a workload that reads cold-looking memory.

**A page of a transparent huge page** (from upstream #133). The bitmap has one bit for the whole folio, at its head frame. The read check armed such a page by its own frame; the mark, which is read back here before it is trusted, did not take, and the page was armed PROT_NONE instead. A run lost nothing but the huge mapping; observe mode protects nothing, so there the page had no read signal at all, and through `smash-idled`, where nothing is read back, it read as accessed at every check and was never compressed or projected. Both now arm and test the folio's head (`idlePfnForPage`; the daemon's `folioHeadPfn`), where `/proc/kpageflags` can be read and the arena may hold large folios at all (`arenaMayHoldLargeFolios`). One read anywhere in the folio then counts for every armed page of it, as under `SMASH_WRITE_TRACK=idle`; arming a second page of a folio sets the bit again, so a read between the first page's last check and that arm goes unseen for the first. **Not run on this branch: all of it needs root.** `test_observe_read_{root,idled}_{full,large_only}[_thp]` are upstream's tests for it and exit 77 on the dev box; `test_page_idle` checks the head lookup against a flags file it makes.

Upstream's other fix in #133, that Phase 1 tested the idle bit of pages nobody had armed (so with PROT_READ write tracking and the bitmap nothing was ever compressed), was not needed: `idle_armed_` has recorded the armed pages here since this branch's own fix of that defect ([defect-history.md](defect-history.md), "Idle-page read tracking (root only)").

### What a dry run still does to the application

1. **The allocator is smash's.** Full mode replaces malloc for everything, large-only for what it manages. Its bugs, its layout and its metadata are all there. Large-only is the smaller change.
2. **Write tracking**, as above: nothing visible under soft-dirty; under PROT_READ monitoring a fault per first write to a watched page, the EFAULT retry wrappers for syscalls that write into one, and VMAs.
3. **CPU**: a snapshot and a codec run for every page that becomes eligible, and one more read per page at the end of the delay, on the compressor's threads.
4. **Referenced bits** (Linux, where no tracker sees reads; `SMASH_OBSERVE_REFERENCED`, default on): every second tick the coordinator reads `/proc/self/smaps` and writes `1` to `/proc/self/clear_refs`, which clears the young bits of every page of the process. No data and no protection change; the pages look older to the kernel's reclaim, so under memory pressure they may go sooner, as for a process `smash-estimate` measures. It costs the coordinator about 14 ms per GiB of the process's resident memory each time (measured: 2 GiB, 18 ms for smaps and 10 ms for the clear), which is 0.7 % of a CPU per GiB; on a heap of tens of GiB set `SMASH_OBSERVE_REFERENCED=0` and read the saving as an upper bound.

### What the projection holds and what it does not

- `projected_saving_bytes` = reclaimed pages × page size − their blob bytes − the blob bytes of pages still in the shadow window (a run holds both) − the metadata a run writes for each such page + the dry run's own per-page arrays − the read hold. Blob bytes are what `CompressStore::store()` charges (16-byte rounding). `projected_saving_no_backoff_bytes` is the same without the hold (the key is upstream's, where there are two holds).
- **A run's metadata** (`run_metadata_bytes`, from upstream #134): 27 bytes for each page reclaimed or in shadow (`kRunMetaPerPage`: the blob's record, two ticks, three flag bytes). Measured here, `bench_rss` at 128 MiB, 512 MiB and 1 GiB in 256-byte and in 2 MiB blocks, metadata RSS (`smash_rss_part_bytes`) of a run less a dry run's: 3.0 / 4.6 / 6.6 MiB and 2.6 / 4.5 / 6.8 MiB, which is 17 to 19 bytes a page and 2.0 to 2.5 MiB that do not grow with the heap. The dry run's own arrays are 11 bytes a page, so a run writes 28 to 30 where the constant says 27. The fixed part is not charged; what it is has not been established. **The dry run's own arrays** (`observe_metadata_bytes`): the resident bytes of `obs_stage_`, `obs_blob_`, `obs_hash_` and `obs_tick_`, memory a run does not have, read from pagemap when a snapshot has written to them, every other tick at most.
- **The read hold** (`read_held_bytes`, `referenced_bytes`; from upstream #134, Linux, only while `read_tracking` is `none`). Every second tick: the arena's `Referenced` bytes from smaps, less the pages the dry run read itself since the last clear (its snapshots and compares go through `/proc/self/mem`, which marks the page), then the clear. `referenced_bytes` is the largest such reading of the last cold floor + 2 ticks, the time a page a run compresses has gone untouched; −1 before the first reading or with the switch off. Of those pages, the ones that cannot be among the pages still resident and not reclaimed must be among the reclaimed: `max(0, referenced − (resident − reclaimed))` pages are counted as held, each at a frame less the average blob and its metadata. A lower bound: the kernel says how many pages, not which, and a page touched less often than every second tick can be missed. `test_observe_projection_*`: 16 MiB read every 50 ms beside 32 MiB cold and 16 MiB written, hold 16.3 MiB, gone within 10 s of the last read.
- **No hold for refault back-off.** Upstream's dry run assumes, wherever it cannot see reads, that every bucket has backed off, and counts reclaimed pages idle for less than twice the cold floor as resident (`backoff_held_bytes`, `assumes_backoff`). That models its library, where one page that comes back doubles its bucket's wait for good (it measured 54 MiB held on `bench_sqlite`). Here a bucket is biased only while more of its pages come back than stay, a projected fault back already backs its page off, and a run holds 0 to 2 MiB for back-off on the three workloads below. Not ported; the two keys are absent from the report.
- **Not in it**: the stores' fragmentation and regions that are partly drained, the 2.0 to 2.5 MiB of fixed metadata above, the memory real faults back would bring back (the projected faults are reported, not subtracted), and `SMASH_BLOB_MAX_MIB`.
- **Not mirrored**: a run does not back a page off for a restore that an allocation on the page caused (`markAllocReopened`); a dry run cannot tell one, and backs off. The bucket's count of pages that came back (`noteBucketOutcome`, the bias for fresh pages of a call site) is not kept. A run steers allocations away from compressed pages under the placement policies (`SMASH_AGE_ORDER`) and cold-arena feedback; in a dry run the pages stay ACTIVE and those see nothing.
- A write that lands between the tracker's scan and the snapshot is reported at the next scan and counted as a discard, although the snapshot already held it.

### Reports

Every `SMASH_OBSERVE_INTERVAL` seconds (default 10; 0 = at exit only) and once more in `stop()`, one line on stderr:

```
[smash observe] interval pid=… t=…s mode=full write_track=softdirty read_track=none rss=…MiB peak_rss=…MiB
  managed=…MiB would_compress=…MiB blob=…MiB projected_saving=…MiB projected_rss=…MiB reduction=…%
  read_held=…MiB avg_reduction=…% peak_relative=…% refaults=N(w=…,r=…) refault_rate=…% discards=… rejected=…
  hist[rej,<2,2-4,4-8,8-16,16+,zero]=…
```

With `SMASH_OBSERVE_REPORT=path` the same as JSON, written again at every report through a temp file and `rename` (the first process to write the path owns it; a fork child and any other process with the same setting write `path.<pid>`: docs/CONFIGURATION.md, "Output files and multiple processes"); a report that could not be written whole is dropped and the last good one stays. The keys are upstream's: `rss_bytes`, `peak_rss_bytes`, `managed_bytes` (pages in use, from the live bitmap, at report time), `would_compress_bytes` (reclaimed), `shadow_bytes`, `blob_bytes`, `projected_saving_bytes`, `projected_rss_bytes`, `projected_saving_no_backoff_bytes`, `read_held_bytes`, `referenced_bytes`, `observe_metadata_bytes`, `run_metadata_bytes` (all five above; upstream's `rss_parts` is not in the report: set `SMASH_METRICS_RSS_PARTS=1` for the metrics file), `projected_reduction_pct` (saving / current RSS), `avg_projected_reduction_pct` (the time average over ticks), `peak_relative_reduction_pct` (1 − lowest projected RSS / peak RSS), `snapshots`, `rejected` (ratio gate), `zero_pages`, `shadow_discards`, `reclaims`, `refaults_write`, `refaults_read`, `refault_rate_pct` (faults back / reclaims), `freed_while_compressed`, `ratio_hist`. The tracker names are this branch's (`softdirty`, `uffd`, `protread`, `idle`, `yt`), as in the exit report.

The line at exit describes the process as it exits, usually after it has freed its memory: read `avg_reduction` and `peak_relative` there, or an interval line. `SMASH_REPORT` under observe mode says `mode=observe` and that nothing was compressed on purpose; its counts of compressions are 0.

Tests: `test_observe_{full,large_only,protread,no_tracker,no_mem}`, `test_observe_backoff`, `test_observe_shadow_cap`, `test_observe_projection_{full,large_only}`, `test_report_observe` ([tests.md](tests.md)).

## `smash-estimate` (Linux)

```
smash-estimate [--window 10] [--points 3] [--cold-timeout 10] [--samples 4096] [--method auto] [--json] <pid>
smash-estimate --window 21 --points 7 <pid>      # 3 s segments: a point at the age a frame is dropped
smash-estimate [options] [--warmup 5] [--kill] -- <command> [args...]
```

Upstream's tool (`tools/smash-estimate/`, built by default on Linux, `SMASH_BUILD_ESTIMATE`, installed to `bin/`), with one difference: its model of refault back-off is opt-in here (`--backoff`, below). It lists the target's anonymous private writable mappings (`/proc/pid/maps`), records the pages present (`pagemap`), then splits `--window` into `--points` segments and resets the tracker at the start of each, so that every page has one access bit per segment (a page that appears during the window joins at the next point, and a growing mapping's end is read again). A page's idle age **at the end** of the window is its run of trailing idle segments (since upstream #134; it was "idle from the start"), and `idle_age` is that curve. The projection takes the pages idle for the age at which smash drops a page's frame, compresses a sample of them with zstd-1 under the store's rules (an all-zero page is free, a blob over 75 % of a page stays uncompressed, 16-byte blob granularity), scales the mean saving per page by the number of idle pages, and subtracts smash's own footprint. The 95 % interval is the sampling variance (with finite-population correction); it covers neither the idle detection nor the footprint.

**Which idle age.** A page that reaches the cold timeout T is read-checked or snapshotted the tick after and its frame is dropped one deferred-reclaim tick later: T + 2 s. That is the age the projection uses (`--cold-timeout` sets T, default 10). Upstream's tool uses 2T + 1 wherever the window reaches it, for a library whose bucket (arena, size class) waits twice the cold timeout for good once one of its pages has come back; that is `--backoff` here, **off by default, by measurement**: this branch's bias lasts only while more of a bucket's pages come back than stay (`noteBucketOutcome`), a run with `SMASH_RECOMPRESS_BACKOFF=0` is within 2 MiB of a run on all three workloads below (upstream: 54 MiB on `bench_sqlite`), and with the model on the tool read 43.3 % for a measured 52.1 % on `bench_sqlite`, 53.3 % for 52.5 % without. With `--backoff`, `backoff_modeled` says whether the window had the point, and `projected_saving_no_backoff_bytes` is the T + 2 figure; without it the two savings are the same.

**smash's own footprint** (`smash_metadata_bytes`, `smash_runtime_bytes`, `layout_bytes`; upstream's constants, from its library, compared with this branch's below):

- metadata: 4.2 MiB fixed, 28 B per resident page of the slab classes (`heap`, `malloc-arena`), 14 B per page of `anon-mmap`, 30 B per projected compressed page;
- runtime: 4.4 MiB (libsmash's image, its buffers and thread stacks), plus 1.4 MiB for libstdc++ and 0.25 MiB for libm where the program does not map them;
- layout: for `heap` and `malloc-arena` mappings the tool walks glibc's chunk chain (reads only), prices every chunk in use with smash's size classes (`src/core/size_classes.h`, this branch's table and span lengths, since the tool is built from this tree) and charges the resident bytes × (factor − 1). `bench_sqlite`: factor 1.068. A walk that breaks in the first half of a mapping leaves the factor at 1, with a note.

Against this branch's runs (the component table of `validate_estimator.py`, below): the tool's `other` is 0.6 to 1.9 MiB under the measured one, its metadata 2.7 to 4.6 MiB under (11.1 for 14.3 on `bench_sqlite`). Together under 2 % of the RSS; the constants are left as upstream's.

**Idle methods** (`--method auto` takes the first that works):

| method | sees | granularity | needs |
|---|---|---|---|
| `idle` | reads and writes | page | root (PFNs) and `CONFIG_IDLE_PAGE_TRACKING` |
| `soft-dirty` | writes; reads through a cap per mapping | page | same uid; a kernel with soft-dirty (x86-64) |
| `referenced` | reads and writes | mapping | same uid |

- `soft-dirty` also clears the referenced bits and caps each mapping's idle bytes by its unreferenced bytes (`smaps` `Referenced`), thinning that mapping's sample pool to match. A VMA that changes during the window (a growing brk heap) gets `VM_SOFTDIRTY` and every page reads dirty; such mappings (more dirty than referenced bytes, which cannot be otherwise) fall back to `referenced`, and the output says so.
- Referenced bytes are per segment. For "idle for the last m segments" a mapping's unreferenced bytes are its size at the start of those segments less the largest Referenced of any of them, each reduced by the mapping's growth since that start: a page faulted in later is referenced and was never a candidate. Without that a growing heap lost its growth from its idle bytes (upstream #134: about 65 MiB on `bench_sqlite`'s serving phase; `test_smash_estimate` reads 41 MiB idle for 80 with the correction taken out). The largest segment is a lower bound of the union of what the segments referenced.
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

**Not modelled**: which pages smash's layout keeps hot (call sites in arenas, metadata off the data pages: a glibc heap's chunk headers are touched by frees and consolidation, which overstates touches; on `bench_kv_store` the tool is 17 points under a run), the read check and the per-page back-offs, faults back, the stores' fragmentation.

Tests: `test_smash_estimate`, `test_smash_estimate_referenced` ([tests.md](tests.md)), unprivileged, so they run in CI; `test_smash_estimate_idle`, `test_smash_estimate_idle_thp` need root or `sudo -n`.

## Comparing the estimates with a run

`bench/validate_estimator.py --build-dir <bench build> --runs 5 [--workloads sqlite,kvstore,memcached]` (upstream's script as it is; needs `-DSMASH_BUILD_BENCH=ON`, and `memcached` on `PATH` for that workload: the benchmark dependencies build one). Each workload has a load phase, 5 s of cooling and a serving phase that touches a hot part only; everything is measured 25 s into the serving phase, the configurations interleaved in random order:

| workload | what it is |
|---|---|
| `sqlite` | `bench_sqlite --rows 500000 --cool 5 --serve 60` |
| `kvstore` | `bench_kv_store`: a `std::unordered_map` of 1M values of about 200 bytes, lookups of the first 5 % of the keys |
| `memcached` | 400K keys of 1000-byte values over the text protocol, GETs of the first 5 % |

| configuration | measures |
|---|---|
| glibc | RSS, and `smash-estimate --window 21 --points 7` started 21 s earlier |
| observe | RSS and the projection (`SMASH_OBSERVE_REPORT`) |
| smash | RSS (full mode, or `--large-only`) |
| smash_nb | the same with `SMASH_RECOMPRESS_BACKOFF=0`: what of a run's RSS is back-off |

For the runs under libsmash it reads `smash_rss_part_bytes` and prints, per workload, the smash RSS each estimator implies beside the measured one, by component (other, metadata, data pages and store), so that the differences add up to the projection's error. `--methods idle,referenced` runs one glibc configuration per `smash-estimate` method (upstream #133); `--baseline-build-dir` adds another build's estimators for a before/after table.

### Measured here

Development numbers, for no results table: the dev box (8 CPUs, x86-64, kernel 6.8, unprivileged), 2026-12-11, `--runs 3 --no-sudo --workloads sqlite,kvstore,memcached`; `smash-estimate` attached without root (yama `ptrace_scope` 0), method `soft-dirty`; observe mode `write_tracking` `softdirty`, `read_tracking` `none`. Means of three rounds; the standard deviation of a configuration's RSS over its rounds is between 0.0 and 4.6 MiB.

| workload | RSS (MiB): glibc / observe / smash / smash_nb | measured reduction: vs glibc, vs observe | `smash-estimate` | observe mode |
|---|---|---|---|---|
| sqlite | 550.7 / 582.8 / 261.6 / 260.4 | 52.5 %, 55.1 % | 53.3 % (**+0.8**) | 57.1 % (**+2.0**) |
| kvstore | 490.2 / 516.3 / 195.6 / 194.6 | 60.1 %, 62.1 % | 43.1 % (**−17.0**) | 62.7 % (**+0.5**) |
| memcached | 460.9 / 473.5 / 177.3 / 177.2 | 61.5 %, 62.6 % | 62.5 % (**+0.9**) | 64.0 % (**+1.5**) |

The same three workloads on the commit before this port (the tool with upstream's back-off model on, as `--window 21 --points 7` selects it there; observe mode without the read hold and the metadata terms), three rounds:

| workload | `smash-estimate` | observe mode | RSS a run holds for back-off (smash − smash_nb) |
|---|---|---|---|
| sqlite | 43.3 % (−8.8); its no-back-off figure 53.2 % (+1.1) | 57.4 % (+2.5) | 2.0 MiB |
| kvstore | 43.1 % (−16.4) | 74.2 % (**+12.6**) | −0.2 MiB |
| memcached | 62.5 % (+0.9) | 64.5 % (+1.8) | −0.3 MiB |

- **Back-off.** Upstream measured 54 MiB of a run's RSS on `bench_sqlite` as back-off, and both its estimators model that. Here the same comparison gives 0 to 2 MiB on all three workloads (1.1 / 1.0 / 0.0 in the second set of rounds), and the tool with the model on is 8.8 points under a run. So the tool's model is `--backoff`, off by default, and observe mode has no such hold.
- **Reads** (`kvstore`). Lookups walk hash chains through pages nothing writes. Without the read hold the dry run projected 74.2 % for a measured 61.7 %; with it 62.7 % for 62.1 % (the unheld figure in the same runs: 72.9 %). Upstream: 73.7 % to 63.2 % for 60.4 %.
- **`smash-estimate` on `kvstore`**, 17 points under, is upstream's result too (−14.8 there, its explanation: smash's layout leaves fewer pages hot than glibc's, where the chunk headers of neighbours are touched). The component table puts all of it in the data pages: 261 MiB implied for 175 measured. Not modelled; for a program of small objects reached through pointers, read the tool's figure as a lower bound and observe mode's as the estimate.
- **Components, with the port** (MiB, measured / `smash-estimate` / observe): sqlite other 10.7 / 9.2 / 10.6, metadata 14.3 / 11.1 / 10.7, data and store 238.8 / 236.0 / 230.7; kvstore 8.7 / 8.1 / 8.7, 14.0 / 9.4 / 11.1, 175.2 / 261.2 / 173.3; memcached 10.3 / 8.4 / 10.2, 11.6 / 8.9 / 8.5, 155.4 / 155.6 / 151.6. Observe mode's metadata is 2.8 to 3.5 MiB under a run's (the fixed part that is not charged, and about a byte a page), its data 2 to 8 MiB under: what a run holds in pages that have faulted back. The stores had no fragmentation at the point measured (live blob bytes equal to the resident data pages on all three).
- Earlier, 2026-12-10, `bench_sqlite` alone, five rounds, the tool as it was before upstream #134 (`--window 10`): `smash-estimate` 49.0 % for 51.9 % (−2.9), observe mode 57.2 % for 54.4 % (+2.8).

Three workloads on one host: a check that the estimators are not far off, not a calibration.

A pitfall upstream met while measuring: `bench_sqlite`'s in-memory pager rehashes its page cache as the database grows, which reads every page. One such pass lands about 30 s into the serving phase; an estimate whose window holds it reports next to nothing idle, correctly, since a run would decompress everything at that moment too. An estimate is as representative as its window.
