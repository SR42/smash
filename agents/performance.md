# Performance: measured costs and limits

Measured costs of the hot paths, compression throughput and its limits, codec and unit-size trade-offs, and the open performance defects. Moved from CLAUDE.md.

## The base small-object path: the thread cache is 4 deep, and that is the cost

**Superseded twice.** 2026-11-06, the merge of upstream #93: 16 lanes x depth
16 (counts split from the pointers), with lean `xxmalloc`/`xxfree` entry points
in front of it ([fast-path.md](fast-path.md)). Upstream measured the depth
change on a Xeon 8175M: batch 1.58x -> 1.40x glibc, random replace 1.21x ->
0.88x, 8-thread random 1.34x -> 1.04x. 2026-11-09: **the lanes follow the
runtime arena count** (`ThreadCache::layout()`), the fix proposed at the end of
this section, because 16 fixed lanes broke placement above 16 arenas.
2026-11-10: **the depth is capped at 16**, so fewer than 16 arenas no longer
buy a deeper cache ("The depth cap" below).

**A shared lane mixes placement on every refill, not only for recycled
objects.** `refill(sc, arena)` fills the lane from the asking arena's slab and
`allocate()` hands out whatever the lane holds, so with arenas a and a + 16 in
one lane, a's refill feeds a + 16's next allocations. The fixed-16 layout's own
comment said only recycled objects crossed; measured, it is most of them. On
this 8-CPU host, 72 KB per thread in every layout, `SMASH_NUM_ARENAS` varied
(32 noinline call sites of 256 B, 2048 objects each allocated round robin;
`$S/lanes/purity.cpp` and `hotcold.cpp` in the 2026-11-09 session):

| arenas | lanes x depth | objects in their site's arena | pages holding several arenas' objects |
|---|---|---|---|
| 16 | 16 x 16 | 100% | 0% |
| 32 | 16 x 16 | 61% | 81% |
| 64 | 16 x 16 | 57% | 81% |
| 64 | 32 x 8 | 93% | 16% |
| 32, 64 | 8 x 32 | 37–40% | 97% |
| any | lanes = arenas | 100% | 0% |

and what it costs compression (half the arenas' objects written every 250 ms,
the other half idle; `SMASH_COLD_TIMEOUT_SEC=2`, 16 s): at 64 arenas 100% of
the cold objects' pages left RAM with 64 lanes, 60% with 32 and 40% with 16
(RSS drop 7.5 / 4.5 / 3.0 MB); at 32 arenas, 100% with 32 or 64 lanes, 87.5%
with 16. `bench_sqlite --quick` cannot see any of it: 66.5–66.6% RSS reduction
in every layout and arena count, its heap being a couple of call sites.

**Depth is what buys speed** (same host, median of 7 interleaved runs, ns per
malloc+free; 64-byte objects except random replace, 16–1024 B):

| benchmark | 64 x 4 | 32 x 8 | 16 x 16 | 8 x 32 | glibc |
|---|---|---|---|---|---|
| random replace, 1 thread | 20.0 | 14.4 | 11.3 | 9.8 | 16.6 |
| random replace, 8 threads | 37.9 | 24.6 | 16.6 | 13.4 | 20.5 |
| batch of 64 | 28.0 | 21.8 | 16.8 | 13.8 | 8.7 |
| batch of 256 | 29.8 | 24.2 | 19.7 | 18.3 | 8.8 |
| malloc+free pair | 11.2 | 11.0 | 11.0 | 11.1 | 7.0 |

So the runtime layout keeps the 16 x 16 split where there are 16 arenas (5–16
CPUs) and is slower where the 16-lane speed came from broken placement: 32 x 8
on 17–64 CPUs, 64 x 4 on 65–256. At 128 arenas (more than 256 CPUs, or 64 with
cold-arena feedback) the budget would give depth 2; the floor keeps 4, at
144 KB per thread. On 4 CPUs or fewer (4 arenas) the budget would give depth
64; the cap keeps 16. (Since 2026-12-17 there is no budget: the depth is 16
at every arena count. "The thread cache's fixed geometry", below.)

**The runtime layout itself costs 1–5%** (as measured in November, on a pair
of 11 ns; on the 7 ns pair of December the same loads were 18-30 %, and the
layout no longer has them: "The thread cache's fixed geometry" below).
Against the compile-time 16 x 16, at
16 arenas, where the split is the same (`L16` and `RT` in `$S/lanes/speed3.tsv`
and `speed4.tsv`, two campaigns of 11 interleaved runs each on a quiet machine,
paired medians):

| benchmark | compile-time | runtime | ratio |
|---|---|---|---|
| malloc+free pair | 10.93–10.96 ns | 11.36–11.44 | 1.036–1.037 |
| batch of 64 | 16.77–16.85 | 17.50–17.56 | 1.041–1.044 |
| batch of 256 | 19.39–19.60 | 20.36–20.39 | 1.042–1.050 |
| random replace, 1 thread | 11.35–11.50 | 11.64–11.68 | 1.012–1.026 |
| cross-thread free, 1 thread | 11.40–11.46 | 11.61–11.70 | 1.019–1.023 |

The fast path now reads the lane mask, the depth shift and the stack base from
the cache's header and shifts by a variable; that is all that changed in
`xxmalloc` and `ThreadCache::deallocate`. Putting the stacks at a fixed offset
(the counts sized for 128 lanes), which removes the stack-base load, did not
help: 1.014–1.048 on the same runs. Measured on a Ryzen 9 5950X (Zen 3, where
`shl %cl` is one µop; on Intel before Ice Lake it is three: not measured).
On 4 arenas the deeper cache more than paid for it (batch of 64: 16.8 -> 9.0
ns; random replace: 11.4 -> 9.2), until the cap below took the depth back to
16.

**The depth cap (2026-11-10).** `layout()` stops at depth 16
(`kMaxLaneDepthShift`), so 4 and 8 arenas get 16 where the budget alone gave
64 and 32. The reason is compression, not speed. Cooling-page closing works in
the slab's slot scan, and a lane hands the slots it holds out again whatever
page they are on. `test_cooling_close` counts the churn allocations that land
on pages going cold: 128 of 38272 at depth 16, 256 at 32 and 392 at 64, which
is over its 1% limit. It failed on a host with 4 CPUs or fewer (4 arenas) and
passed here, at 16 arenas; `test_cooling_close_4_arenas` now shows it on any
host. What the cap costs, the capped library against the one before it (same
flags, `SMASH_NUM_ARENAS` set, this 8-CPU host, medians of 9 interleaved runs,
ns per malloc+free; `$S/lanes/speed5.tsv` in the 2026-11-10 session):

| benchmark | 4 arenas, depth 64 | capped (16) | 8 arenas, depth 32 | capped (16) |
|---|---|---|---|---|
| malloc+free pair | 11.5 | 11.4 | 11.4 | 11.4 |
| batch of 64 | 9.0 | 17.5 | 14.5 | 17.4 |
| batch of 256 | 17.6 | 20.4 | 19.0 | 20.3 |
| random replace, 1 thread | 9.3 | 11.7 | 10.1 | 11.8 |
| random replace, 8 threads | 11.4 | 16.8 | 13.2 | 17.4 |
| cross-thread free, 1 thread | 11.6 | 11.6 | 11.7 | 11.7 |

At 16 arenas nothing moved (ratios 0.97–1.00). A small host is back at the
speed of the fixed 16 x 16 layout: ahead of glibc on random replace and behind
it on batches, like the 16-arena column of the table above. Keeping the depth
and taking cooling slots out of the lanes instead was not tried.

The analysis below is of the 64-lane layout #93 replaced.

An alloc+free pair of 64-byte objects costs **35 ns against glibc's 9 ns** with
no drains involved, and the reason is `kPerLaneDepth`:

```
kCacheLanes = 64, kThreadCacheMaxPerClass = 256
kPerLaneDepth = 256 / 64 = 4
```

Each (lane, size-class) cache holds **four pointers**, so roughly every fourth
allocation goes to the slab through `ThreadCache::refill` and every fourth free
drains through `drainRangeToSlabs`. A `perf` profile of a pure cache-hit
workload (batch 64, far below the nominal 256 capacity) confirms it:
`drainRangeToSlabs` 22.3%, `refill` 14.4% — a third of the time in paths that
should not run at all on a cache hit.

The lanes exist to keep arenas separate, so the depth cannot simply be bought
by reducing them — that caps segregation. Measured, all on this 8-CPU host
(16 arenas, 32 with cold-bias doubling):

| lanes | depth | memory/thread | alloc+free | distinct arenas over 32 call sites |
|---|---|---|---|---|
| **64 (stock)** | **4** | **72 KB** | **35.5–36.7 ns** | **14** |
| 32 | 8 | 72 KB | 29.7–30.2 ns | 14 |
| 8 | 32 | 72 KB | 21.0 ns | **8 — collapsed** |
| 64 | 16 | 288 KB | 23.4–23.9 ns | 14 |
| 64 | 64 | 1152 KB | 15.3–17.0 ns | 14 |
| glibc | | | 9.0 ns | |

Two things follow. **Depth is worth a lot** — 4 → 64 takes the path from 35 ns
to 15 ns, within 70% of glibc — but buying it with `kThreadCacheMaxPerClass`
costs 1.15 MB per thread, and per-thread memory is exactly what
`test_thread_cache_reclaim_*` exists to police. **Cutting lanes is not free
either**, even though it looks it: at the same 72 KB, 8 lanes give 21 ns but
collapse 32 call sites from 14 distinct arenas to 8, because the lane count
caps how many arenas a thread can hold objects for. `bench_arena_segregation`
does *not* see this (it reports ratios for homogeneous pages only, not how many
pages stay homogeneous), so the routing test is the instrument that matters.

**All of that is measured at low thread counts, and it does not extrapolate.**
The same alloc/free workload across threads (8 physical cores, so 128 threads
is oversubscribed), with one free in eight handed to a peer:

| threads | stock (depth 4) | depth 64 | glibc |
|---|---|---|---|
| 1 | 35.3 ns | **16.0** | 12.0 |
| 8 | 48.8 ns | **31.5** | 20.9 |
| 32 | 43.3 ns | **35.5** | 21.5 |
| 128 | **53.5 ns** | 75.3 | 25.6 |

A deeper cache wins by 2x at one thread, by a third at eight, barely at 32, and
**loses at 128** — 1.15 MB per thread is 147 MB of thread caches across 128
threads, and that stops fitting anywhere. Whether that crossover is the same on
a machine with 128 *real* cores is not something an 8-core host can answer;
treat the last row as a warning that depth is not free at scale, not as a
measurement of a 128-core box.

**Arena and lane counts scale with CPUs, and the interesting case is 128
cores**: `getNumArenas()` gives 64 there, so 128 arenas with cold-bias against
64 lanes — 2:1 collisions. Those collisions are benign by construction:
`lane = arena & 63` and the cold-bias arena is `base + 64`, so each arena
collides with exactly its own twin, never with an unrelated call-site group.
It also means the lane-sizing fix below buys such a machine nothing — its lanes
are already saturated, and matching lanes to 128 arenas within a fixed budget
would *halve* the depth to 2. (Since 2026-11-09 128 arenas get 128 lanes of the
floor depth 4. What the twin sharing did, unmeasured: the flip is per (base
arena, size class), so the twins are never asked at once, but after a flip the
objects freed into the hot arena went to the shared lane and from there to the
call site's cold-routed allocations.)

**The principled fix is to size the lanes to the runtime arena count** (done
2026-11-09, see the top of this section), which is known at thread-cache
creation: `getTotalArenas()` is 32 here and 8 on a
4-CPU host, against a fixed 64 lanes. That wastes half the cache on this host
and 87% of it on a small one, and pays for it in depth. Matching them is worth
**17% here at identical memory with routing untouched** (35.5 → 29.7 ns,
distinct arenas 14 either way) and considerably more on smaller hosts, where 8
arenas would give depth 32. It needs ThreadCache to use a runtime stride and a
runtime per-lane depth instead of the compile-time `void* ptrs[kPerLaneDepth]`,
so it is a refactor of the hottest path, not a constant change.

## The thread-cache drain path, and what actually costs in it

`drainRangeToSlabs` (`smash_heap.cpp`) returns a lane's worth of pointers to
their arenas' slabs: resolve each pointer's span, counting-sort by arena into
stack buffers, then one batch per non-empty arena. It runs whenever a free
finds its lane full (every ~128 frees, draining half a 256-entry lane) and on
every thread teardown, so it is the cross-thread-free path.

**It is expensive, and worth knowing by how much.** A batch allocate/free loop
of 64-byte objects, varying the batch across the 256-entry lane capacity so
drains go from never to constant:

| batch | smash | glibc |
|---|---|---|
| 64 (no drain) | 41.5 ns | 8.7 ns |
| 256 | 84.1 ns | 8.8 ns |
| 4096 | 117.4 ns | 9.4 ns |
| 32768 | 118.7 ns | 9.5 ns |

So draining roughly triples the per-operation cost of this pattern.

Two things in it were wasteful, and **the one that mattered was not the one
that looked like it would**:

- `uint32_t counts[kTotalArenas]{}` zeroed **1 KiB on every drain**
  (`kTotalArenas` was 256 — `kMaxArenas` 128, doubled for cold-arena
  feedback; it is 128 since feedback became a runtime switch)
  while `getTotalArenas()` is typically 8. Zeroing only the live entries:
  **119.0 → 110.5 ns, −7.1%** on the hot workload above.
- The span lookup used `PageMap::get()`, the two-level radix walk, where
  `free()`'s own fast path uses one load from the flat per-page table. Adding
  `PageMap::getFast()` and using it here gains **nothing measurable when the
  tables are hot** (110.5 → 111.4 ns, inside noise) and **−1.1% on a large
  shuffled working set** where they are not (779.4 ± 5.0 → 770.6 ± 4.5 ns over
  six runs). Keep both, but do not expect the second one to show up on a
  microbenchmark that reuses the same pages.

The frame is also ~9.5 KiB of stack buffers per call (`spans`, `arenas`,
`counts`, `offsets`, `cursor`, `out_ptrs`, `out_spans`, all sized for the
compile-time maxima). Suite 66/66.

## Per-page metadata costs ~1% of the arena, and it is sized for the whole arena

The compressor keeps fifteen per-page arrays (`compressed_`, `cold_count_`,
`page_tier_`, `shadow_tick_`, the page-state table, the per-page `Span*` table,
…). Summed, they are **43 bytes per 4 KiB page — 1.05% of whatever the arena
covers** — and they come from BootstrapAlloc sized for `vm->totalPages()`, not
for the pages actually used. `MAP_NORESERVE` keeps the untouched part off RSS,
but the bootstrap *capacity* must cover the whole arena:

| `SMASH_VM_GIB` | metadata capacity needed |
|---|---|
| 16 (default) | 0.18 GB |
| 128 | 1.44 GB |
| 512 | 5.77 GB |
| 1024 (ceiling) | 11.54 GB |

Against a capacity of 15.4 GB after the geometric-growth fix, and **1.07 GB
before it** — which is exactly why a run with `SMASH_VM_GIB=512` died at
~169 GB RSS with a write to address 0. Raising `SMASH_VM_GIB` is not free: it
costs ~11 MB of metadata capacity per GiB of arena even if the arena is empty.

For a workload's *resident* cost the same 1% applies to pages actually used, on
top of the compressed blobs. A 50 GB cold set that compresses 16.7x (measured
on a real application under zram, LZ4, which compresses page-at-a-time exactly
as smash does) lands at roughly 3.0 GB of blobs plus 0.56 GB of metadata —
about **14x effective**, against the codec's 16.7x.

## The ratio you measure depends entirely on the data you measure it with

`test_compression_ratio` and `bench_compression` both build their page with
`fillCompressiblePage()`: a fixed record header, a zeroed middle and a tail of
`(off + i) & 0xFF`. The comment rightly rejects an all-one-byte page as
degenerate, but the replacement is still **periodic** — the pattern repeats
with a period of at most 256 bytes — and periodicity is exactly what a
compressor is best at. Measured consequences, same codecs, same machine:

| data | zstd-1 at 4 KiB | zstd-1 at 2 MiB |
|---|---|---|
| smash's generator | 25–26x | **6043x** |
| synthetic heap-shaped (pointers, strings, ints, padding) | 3.13x | 3.52x |
| 64 MiB of real system binaries | 2.01x | 2.37x |

A 6000x ratio is not a compression result, it is a statement that the input
repeats. Two things follow. The **25–26x the in-tree test reports is an upper
bound**, not what an application should expect — the paper's own RQ2 figures
(LZ4 4.7–12.3x, zstd-1 8.8–20.4x) sit well below it. And **that data must
never be used to reason about unit size**: it says a 2 MiB unit is 240x better,
where realistic data says 8–20%. The test is still a good regression guard for
"did the codec break", which is what it claims to be; it is not a model of a
heap.

The same caveat applies to the codec choice. On smash's generator LZ4 gives up
only 4% of zstd's ratio (25.3x against 26.3x), which would make LZ4 look nearly
free; on realistic data it gives up 25–40%. Which of those an application sees
depends on its own bytes.

## The compression unit is one page, and bigger is only worth it up to ~64 KiB

A recurring question, and the reason THP degrades under smash (the compressor
protects and reclaims 4 KiB at a time, which splits a huge page). Measured with
zstd level 1, the tier smash actually uses, over 64 MiB of two data sets —
synthetic heap-shaped bytes (pointers, short strings, small ints, zero
padding) and 64 MiB of real system binaries — compressing the same bytes as
independent units of each size:

| unit | ratio (heap / real) | decompress per unit | compress per unit |
|---|---|---|---|
| **4 KiB** (today) | 3.13x / 2.01x | 7.9 / 7.4 µs | 15.5 / 16.4 µs |
| 16 KiB | 3.37x / 2.25x | 19.3 / 16.6 µs | 41.5 / 46.7 µs |
| 64 KiB | 3.36x / 2.32x | 58.4 / 48.0 µs | 145 / 151 µs |
| 256 KiB | 3.37x / 2.41x | 219 / 175 µs | 551 / 555 µs |
| 1 MiB | 3.52x / 2.36x | 853 / 675 µs | 2007 / 1953 µs |
| 2 MiB (THP-sized) | 3.52x / 2.37x | **1684 / 1338 µs** | 3947 / 3852 µs |

Two things follow. **The ratio gain is front-loaded and small**: +8% (heap) to
+12% (real) by 16 KiB, +20% at best anywhere, and it plateaus — real data is
*worse* at 2 MiB than at 256 KiB. **The latency is linear and unforgiving**: a
THP-sized unit makes every first touch cost 1.3–1.7 ms, against 8 µs today.
That is the argument against ever matching the compression unit to a huge page,
independent of how convenient it would be for THP.

(Numbers below are with compression contexts reused, as smash does —
`ZSTD_compressCCtx` / `ZSTD_decompressDCtx` and `LZ4_compress_fast_extState`.
Using the one-shot APIs instead inflates the 4 KiB rows by ~25% and leaves the
large ones unchanged, which flatters big units.)

**LZ4 shifts the trade but does not change the conclusion.** Same data, same
unit sizes, `LZ4_compress_fast` at acceleration 1 against zstd-1:

| unit | zstd-1 ratio | zstd-1 decomp | LZ4 ratio | LZ4 decomp |
|---|---|---|---|---|
| 4 KiB | 3.13x / 2.01x | 8.4 / 7.8 µs | 1.86x / 1.59x | **1.8 / 1.2 µs** |
| 16 KiB | 3.37x / 2.25x | 19.8 / 17.0 µs | 1.91x / 1.74x | 7.0 / 4.1 µs |
| 64 KiB | 3.36x / 2.32x | 58.8 / 48.8 µs | 1.93x / 1.84x | 27.3 / 15.9 µs |
| 2 MiB | 3.52x / 2.37x | 1644 / 1394 µs | 1.93x / 1.81x | 857 / 460 µs |

LZ4 decompresses **4–6x faster** and compresses **25–40% worse**, and it gains
even less from a larger unit than zstd does (1.86x → 1.93x across the whole
range on heap-shaped data) because it finds no long-range matches to exploit.
So the unit-size conclusion holds for both codecs: 2 MiB still costs half a
millisecond per fault under LZ4, which is 60x worse than the 8 µs a zstd-1 page
costs today.

The choice is therefore between axes, not sizes: **zstd-1 at 16–64 KiB** for
ratio, **LZ4 at 4 KiB** for fault latency (1.2–1.8 µs). smash exposes
the codec at startup (`SMASH_CODEC=lz4` picks LZ4 as the fast tier), and the ROI model chooses fast versus deep tier per page, so the
tiering to build on is in place.

The interesting range is **16–64 KiB**, and there is a second reason to look
there: the fault path already decompresses `SMASH_PREFETCH_WINDOW` = 2 pages in each
direction, so a fault that finds its neighbours compressed already pays up to
5 x 7.9 = 40 µs. One 16 KiB unit covers 4 pages for 19 µs *and* compresses 8–12%
better — cheaper than what the prefetch window already does, for a better
ratio. Nothing is implemented; the compressor is page-indexed in ~120 places,
`PageState` is per page and the store is keyed by page index, so this is a
refactor rather than a constant.

## Coalescing the reclaim syscalls (+41% compression throughput)

`reclaimShadowRange()` — the dominant path in the default deferred-reclaim
mode — issued **one madvise and one mprotect per reclaimed page**, and under
FixAv one membarrier per page as well. Its own comment said so ("each reclaimed
shadow page gets its own mprotect(PROT_NONE) … with no coalescing"), and an
interposer that counts calls by caller confirmed it: **422,151 madvise calls
over a 2 GiB cold set, every one of them 4096 bytes**. (The deferred-madvise
sweeper already coalesced; this path did not. Note that `protectPages` reaches
the kernel through `syscall(SYS_mprotect, …)`, so an `LD_PRELOAD` shim that
interposes libc's `mprotect` sees none of them — use `strace` for those and the
shim for `madvise`.)

Pages are visited in ascending index order within a chunk, and chunks ascend,
so reclaimable pages are usually adjacent. Accumulating a contiguous run and
issuing one syscall per run gives, measured on the same workload:

| | per page | coalesced |
|---|---|---|
| madvise calls | 422,151 × 4 KiB | **13,386 × 128 KiB** |
| compression throughput | 142–152 MB/s | **193–222 MB/s** |

**The run cap is 32 pages on purpose.** A page stays locked from the moment it
joins a run until the flush, so an application thread faulting on it waits for
the rest of the run's verification work (~10 µs per page). 32 bounds that at a
few hundred µs while still removing 97% of the syscalls; the sweeper can use
512 because it holds no page across decompression. Measured cold re-access
latency is unchanged at 0.2 µs/object.

Correctness rests on the locks being held across the flush: state and
`shadow_tick_` are set there too, so a fault on any page of a pending run still
sees `COMPRESSED_SHADOW` and blocks on the lock exactly as before. Every exit
from the loop flushes, including the VMA-budget breaks and the function's
return — a missed flush would leave pages locked forever. Suite 66/66 in both
the default and `SMASH_FIXAV=1` configurations, integrity checks clean in both.

## Batching the PROT_READ arm (+60% on top of that)

Coalescing the reclaim tail left **one** per-page mprotect in
`reclaimShadowRange()`: the `PROT_READ` arm that precedes the content check.
It was invisible to the counting interposer for the reason noted above —
`protectPages` goes through `syscall(SYS_mprotect, …)` — so it was attributed
with a temporary return-address counter compiled into `protectPages` itself.
Over a 1 GiB cold set it was **254,803 of the 794,668 remaining calls**, and
`compressPage`'s defensive `PROT_RW` was the other 539,865.

A look-ahead now arms a whole contiguous run in one call and remembers the
window (`armed_hi`), so the per-page path re-arms nothing. The run stops at the
chunk edge, at 32 pages, at the first page that is not `COMPRESSED_SHADOW` or
not yet past the delay, and at any address discontinuity.

**The look-ahead takes no locks on the pages it arms**, and that is safe for a
specific reason: arming only *tightens* protection, which this path already has
to tolerate racing with. Every page re-checks its state under its own lock
immediately afterwards, and a write that lands first faults, the handler drops
the blob and restores `PROT_RW`, and the loop then skips the page. A page armed
but never reached — the chunk ends, the VMA budget trips — costs one spurious
fault and heals the same way. Locking the look-ahead window instead would
reintroduce exactly the hold time the 32-page cap exists to bound.

Measured on a 1 GiB cold set (`strace -f -c`), all three stages:

| | per page | reclaim tail | + arm |
|---|---|---|---|
| mprotect | 1,048,620 | 794,668 | **540,716** |
| madvise | 262,168 | 8,216 | **8,216** |
| membarrier | 262,145 | 8,193 | **8,193** |
| MB/s (4 GiB, no strace) | 145–153 | ~208 | **237–260** |

The ~2.1 mprotect per page that remain are `compressPage`'s defensive
`PROT_RW`, one per page. Batching those needs per-page protection tracking —
the call exists to repair a page whose protection may have been changed by
another path — so it is left alone.

## Compression throughput is ~250 MB/s and does not scale with cores

**The numbers in this section were measured before the syscall batching above**
and are kept because the *shape* of the limit is unchanged — only the constant
moved. Re-measured on the identical 16 GiB workload after batching:
**254 MB/s** (was 162), CPU 122%, system 66.8 s against user 49.7 s. It is
still system-heavy, still nowhere near using the eight available cores, and
still a full pass over 200 GB in **~13 minutes** rather than ~21.

No counter silently caps compression — `SMASH_TIME_BUDGET_PCT`, the one knob
that marks buckets SKIP, is unset by default and returns -1 (no gating). What
limits it is the per-page syscall cost, and it gets worse with thread count
rather than better.

Measured, 16 GiB of compressible data left cold on an 8-core host:
**162 MB/s**, and 8 GiB gave 161 MB/s — flat. The telling number is the CPU:
**117%**, with system time (50 s) nearly double user time (28 s). Eight workers
are available and the machine has eight cores; compression uses barely one of
them, so it is not CPU-bound and more workers cannot help.

`strace -c -f` over ~485k compressed pages shows why (pre-batching counts;
mprotect is now ~2.1 per page and madvise and membarrier ~0.03):

| syscall | calls | per page |
|---|---|---|
| mprotect | 3,068,894 | **~6.3** |
| madvise | 485,843 | 1.0 |
| pwrite64 (clear_refs) | 485,843 | 1.0 |
| **membarrier** | 485,844 | **1.0** |

Both of the expensive ones scale badly with the application's thread count, not
with smash's: `mprotect` takes the process-wide `mmap_lock` in write mode, so
it serialises against every application thread's faults and mappings, and
`membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)` IPIs **every core running a
thread of the process** — once per page. The membarrier is load-bearing (it
drains other threads' store buffers before the page snapshot; without it a
racing store is lost), so it cannot simply be removed.

Measured effect of the application using its own cores (6 GiB cold, spinner
threads on an 8-core box): **164 MB/s idle, 93–98 MB/s with 4–7 busy threads**.
On this host that is confounded with plain CPU competition, so read it as a
direction, not a coefficient.

**At 200 GB this is still the binding constraint**: a full pass takes ~13
minutes at 254 MB/s (~21 at the pre-batching 160), and new cold pages queue
behind it. Measured directly — with a live
cold set, the time for a *fresh* cold block to compress was 8.0 s at 1 GiB
live, 42.6 s at 8 GiB, and **never within 60 s at 24 GiB**.

Two other fixed sizes matter at that scale, though neither is a silent cap:
`kFaultSlotCount = 128` (each slot's context is built at its first use, and a
thread starts at its own slot, so the number in use follows the number of
threads that restore pages) bounds concurrent decompressions (a 128-thread app
faulting in parallel exhausts it exactly, and `acquireFaultSlot()` spins), and
`kMaxCompressorWorkers = 8` bounds the worker pool — irrelevant while the work
is syscall-bound, but it would become the next limit if the syscalls were
fixed.

## The arena's page allocator has one lock, and it collapses past ~8 threads

`VmRegion::allocatePages()` calls `free_map_.take()` **first on every large
allocation**, and `PageRunMap` is guarded by a single spinlock ("One lock
guards the whole map"). Frees reach the same lock through
`processDecommitEntry` → `insert()`. So every large allocation and every large
free serialises on one lock, whatever the arena count.

Measured with 2 MiB blocks churned across threads (8 physical cores):

| threads | smash total ops/sec | µs per alloc+free | glibc |
|---|---|---|---|
| 1 | 57k | 17.5 | 0.1 µs |
| 2 | **96k** | 10.4 | 0.2 µs |
| 4 | 70k | 14.3 | 0.1 µs |
| 8 | 32k | 31.0 | 0.3 µs |
| 16 | 22k | 45.7 | 0.3 µs |

Throughput peaks at **two threads** and then goes backwards. The cause is
smash's lock, not the kernel — forcing the same workload onto the direct-mmap
path (`SMASH_LARGE_ALLOC_VM_THRESHOLD` above the block size), which skips
`PageRunMap` entirely but still pays mmap/munmap, stays flat:

| threads | arena path | direct mmap |
|---|---|---|
| 1 | 17.5 µs | 19.0 µs |
| 8 | 20.7 µs | 20.3 µs |
| 16 | **49.3 µs** | 21.9 µs |

So beyond ~8 concurrent large allocations the compressible path is *slower than
falling back to uncompressed mappings*. For a workload whose bytes are large
blocks and which runs a thread per core on a large machine, this is the
scalability wall, and it is a design property rather than a tuning parameter:
the slab has per-(arena, class) locks and the mid-size bins are sharded by
arena, but the page allocator underneath them all has one.

Two directions, neither implemented: shard `PageRunMap` by owner/arena the way
everything above it is sharded, and cache freed runs per thread so the common
allocate-free-allocate cycle never reaches the shared map (which would also
address the ~10 µs churn cost below, since a cached run needs no mprotect and
no madvise).

## Every malloc/free cycle over 16 KiB costs ~10 µs (open defect)

Under `SMASH_LARGE_ONLY=1` the band below `SMASH_LARGE_ALLOC_VM_THRESHOLD` is
glibc's since 2026-10-31 (`largeOnlySystemSize`); what follows still holds in full
mode, and at or above the threshold on the paths the sections above describe.

Measured 2026-09-20 while chasing a report of ~1.6% CPU in `xxfree`. A block
larger than `kMaxSmallSize` that is freed and reallocated goes to the kernel
**every time**, in both modes. One block, allocated and freed in a loop
(`-fno-builtin-malloc`, so nothing is elided):

| size | glibc | smash large-only | ratio |
|---|---|---|---|
| 32 KiB | 17.2 ns | 9,664 ns | **562×** |
| 256 KiB | 17.6 ns | 9,684 ns | **550×** |
| 2 MiB | 16.1 ns | 12,773 ns | **793×** |

The cliff is at 16 KiB, not at `kLargeAllocVmThreshold`: 16 KiB costs 26 ns
(system passthrough), 17 KiB costs 11,125 ns. Two mechanisms, same effect —
`strace -c` over 20 k pairs shows **20,115 munmap + 20,198 mmap** for 32 KiB
blocks (below the 1 MiB threshold, so `LargeAlloc` maps each one directly), and
**19,063 mprotect + 10,836 madvise** for 2 MiB blocks (arena path: commit on
allocate, decommit on free). glibc avoids both by caching freed blocks and by
raising its mmap threshold dynamically once it sees mmap'd blocks being freed.

Nothing in the current configuration space mitigates it: `SMASH_NO_DECOMMIT=1`
(11.9 → 11.3 µs, and *worse* at 2 MiB), `SMASH_NO_COMPRESSOR=1` (9.7 → 8.2 µs),
`SMASH_VM_GIB=1` and full mode (10.0 µs) all land in the same range. The fix is
a **warm cache of freed large blocks** — keep a bounded set mapped and committed
for reuse instead of returning them to the kernel on every free, the way
jemalloc's decay-based purging and glibc's dynamic mmap threshold do. The
`PageRunMap` already recycles the *pages*; what costs is the syscall and fault
work around them.

**What this does NOT explain is small-allocation overhead**, which is modest and
was measured separately: a 64-byte malloc+free pair costs 6.7–7.2 ns under
glibc, 18.6 ns in large-only mode and 15.1 ns in full mode. Note the ordering —
large-only is *slower* than full mode for small blocks, because it pays smash's
dispatch and then the system allocator's work.

**Two micro-optimisations of the free path were tried and measured worse**;
neither is in the tree:
- Moving the `SMASH_COUNT_FREE` / `SMASH_TRACE_FOREIGN_FREE` diagnostics out of
  `freeSlow` into cold helpers. Their `char[64]`/`char[160]`+`Dl_info` locals
  give `freeSlow` a 208-byte frame and a `-fstack-protector-strong` canary, and
  `perf annotate` attributed ~18% of the function to the canary instructions.
  Removing it changed nothing: interleaved A/B gave 18.6 ns before, 19.0 ns
  after. The perf attribution was skid — samples landing on the instruction
  after a stalled load.
- A `largeOnlyPassthroughFree()` fast path in `free()`, rejecting non-smash
  pointers with a range compare so they never enter the cold `freeSlow`, gated
  on a counter of live non-arena `LargeAlloc` blocks. Measured **3.5 ns slower**
  (18.6 → 22.2 ns), consistently, interleaved.

The lesson for the next attempt: on this path, `perf` attribution and A/B timing
disagree, and only the timing is load-bearing.

## Two review findings that measured as noise or near it (2026-09-22)

- **An empty `dispatch(5)` every tick.** On Linux the coordinator calls `dispatch(5)` (the NUMA node-queue phase) every tick even when no node group has work, and `dispatch()` bumps `work_gen_` and busy-waits for every active helper. It looks expensive; it is not, because the coordinator ticks once per **second** (`kCompressIntervalMs = 1000`), and at idle the adaptive worker count is 1, so there is no barrier at all. Instrumented with `SMASH_NUMA_COMPRESSOR=0` (the single-node case) under 2 GiB re-dirtied continuously: 162 µs spent in empty phase-5 dispatches over 33 s, with the smash threads using 108% of a CPU. Left as is. Note that helpers poll `work_gen_` with `usleep(100)`, so one barrier with helpers active costs ~100–160 µs of coordinator spin; that bound is what a faster tick rate would have to revisit.
- **`[[gnu::always_inline, gnu::hot]]` on the wrong function.** Inserting `BootstrapAlloc::usage()` above `owns()` moved the attribute onto `usage()`, and `owns()` became an out-of-line `.constprop` clone called from `xxfree`, `xxrealloc` (4 sites), `xxmalloc_usable_size` and the sized frees. Interleaved, pinned, 30M malloc/free pairs: **no difference in full mode** (13.5–13.9 ns either way), but in large-only mode, where every small free goes through `freeSlow()`, the out-of-line call cost 0.6 ns per pair (22.7–22.9 → 22.2–22.4 ns, non-overlapping in 5 of 5 rounds) and ~0.5 ns per batched free. Fixed by moving the attribute back.

## The decommit-entry pool was one lock for every large free (2026-09-23)

A 128-thread `malloc_numa` workload on a 128-core, 4-node box profiled at
**36.6% of all CPU in `smash::Spinlock::lock()`, 32.3% of it under
`VmRegion::releasePages` ← `LargeAlloc::deallocate`**, and 10.2% in
`drainDecommitQueueNow` under `LargeAlloc::allocateOnNode`. `releasePages` takes
exactly one lock: `queueForDecommit` → `newDecommitEntry()` popped a 48-byte
queue record from one global list under one spinlock, and `recycleDecommitEntry`
pushed it back under the same lock — twice per large free, from every thread.
The lock also sat on the same cache line as `decommit_head_`, which every free
CASes, so the line bounced even while the lock was free.

The pool is now 256 shards (64 at first; see below), one cache line each, indexed by `sched_getcpu()`
(rseq-backed in glibc, so no syscall). An entry records its shard and is
recycled to it, not to the recycler's, so shards stay balanced although
entries are taken by freeing threads and returned by whichever thread drains.
No thread-local state, so nothing is stranded at thread exit.

**Measured here it is at best a small win, and that is expected:** an 8-CPU
box cannot reproduce 128 cores contending on one line. `malloc_numa` churn
(1–8 MiB blocks, node = thread % 4), interleaved: 8 threads (1:1) 73.7–75.3k →
75.6–76.5k ops/s, 3 of 3 rounds; at 64 and 128 threads (8x and 16x
oversubscribed) the runs overlap (128: 3.8–4.9k vs 4.2–4.9k over 8 rounds) and
are dominated by the node-allocation path's locks, not this one. The verdict
belongs to the 128-core box.

Profiling traps on the way, both cost a round trip: `perf report` sorts by
`comm,dso,sym`, so with named threads each thread is its own row and a 36%
lock shows as ~0.67% per thread — use `--sort sym`; and `-S` matches the
demangled name, so `-S _ZN5smash8Spinlock4lockEv` silently matches nothing —
use `--symbol-filter="Spinlock::lock"`. libsmash has no frame pointers in
RelWithDebInfo, so use `--call-graph dwarf` (or `lbr` on Intel).

**On the 128-core box it took `Spinlock::lock` from 36.6% to 30%, and the
remainder moved to `LargeAlloc::deallocate` (24%).** Its one direct lock is
the span-descriptor cache (`recycleSpanDescriptor`, and `newSpanDescriptor`
on every large allocation): the same pattern, one global list, justified in
its comment by "span creation is rare next to object allocation", which is
false for churned large blocks. It is sharded the same way now, 64 per-CPU
shards, and a descriptor returns to the shard it was taken from
(`Span::free_shard`, one byte of the descriptor).
Returning it to the freeing thread's shard instead would let a
producer/consumer pattern drain one shard into another and make the empty
side mint descriptors from BootstrapAlloc, which never frees. Neutral at 8
threads here (74.2-75.1k vs 74.2-75.6k); the span-descriptor race test
passes. `util/cpu_shard.h` holds the shard pick both pools use.

What an 8-CPU box does show at 1:1 is the next cost: `releaseHook` —
`releaseCompressedPages` walking every page of every freed block under its
page lock (40% at 8 threads, 30% in the large-only repro) whether or not any
page was ever compressed.

## One free map and one decommit queue per node (2026-09-23)

`smash_sim` swept 1..7 threads (one per core, `--os-call-ns 3000`) and the
Universal Scalability Law fitted the large-block path with a **serial fraction
of 9.1% with the run cache off and 19.5% with it on**, and no coherency term:
Amdahl-shaped, capped near 10x and 5x however many cores. The serialized work
was the one decommit queue and thread every large free goes through (that
thread ran a full core) and the one `PageRunMap` lock every owner's runs sit
behind — although runs of different owners never merge.

Now each node arena has its own `PageRunMap` and its own `DecommitQueue`
(head, in-flight counters, thread), kept in its `NodeArena` slot and created on
the node's first allocation; the shared arena keeps `free_map_` and
`shared_queue_`. A page belongs to one owner for life (a node chunk never
returns to the shared arena), so a map per owner costs address space, not
memory: the maps are demand-paged and each only touches its own pages. An
allocation that misses drains and waits only on its own owner's queue. The run
cache's trim stays on the shared queue's thread.

Interleaved, same sweep, fitted on 1..4 threads (past 4, the four node
threads plus the workers exceed this box's 8 cores):

| | 4-thread speedup | 4-thread ops/s | serial fraction |
|---|---|---|---|
| before, cache off | 3.18x | 631k | 9.1% |
| after, cache off | 3.82x | 740k (+17%) | ~0 |
| before, cache 128 MiB | 2.53x | 1.57M | 19.5% |
| after, cache 128 MiB | 3.55x | 2.13M (+35%) | 2.2% |

Contended free-map acquisitions at 4 threads fell from 101k to 27k, and the
drain waits vanished. No 128-thread projection is claimed: with four points
and little loss left the fit cannot separate serial work from coherency, and it
attributes the remainder to a quadratic term that predicts a spurious collapse.
The 128-core curve should be measured there with `smash_sim` (both builds, 8 to
128 threads), which needs no memory.

Cost: one more decommit thread per NUMA node in use. They polled every 100 us
when idle until 2026-10-14 (31 600 wakeups/s with four nodes); they park now —
see defect-history.md, "Idle decommit threads polled".

## 64 shards paired CPUs across sockets (2026-09-24)

The three per-CPU pools (decommit entries, span descriptors, run cache)
started with 64 shards, picked as CPU mod 64. On the 128-core, 4-node box CPU
c and c + 64 shared a shard, so node 0 shared every shard with node 2 and node
1 with node 3: each shard's lock and cache line crossed sockets, and each
run-cache shard's 8 slots were split between two CPUs. Pinning threads to
their node made the pairing systematic, and `smash_sim` showed the symptom as
pinned threads being *slower* at 32 threads (1.5M against 2.0M
allocate+free/s unpinned), while pinning still helped at 128 (1.3M against
1.0M). All three pools are 256 shards now: one per CPU on hosts up to 256.
The run cache's cap is per CPU, so its worst case is CPUs x cap.

## Every large free bumped one global counter (2026-09-25)

With sub-arenas the node and shared paths no longer meet at a lock, and
`smash_sim` on the 128-core, 4-node aarch64 box still barely scaled with
threads (plain malloc, pinned: ~1.5M allocate+free/s at 128 threads) while the
busiest lock site waited 1.8% of thread time. `perf` put **49% of all time in
`PageMap::set`**: `LargeAlloc::deallocate` clears the block's page-map entry,
and every teardown did `g_pagemap_generation.fetch_add` — one cache line
written by every large free on every core. The counter only invalidates
free()'s per-thread last-span cache, and that cache must then never hold a
large span: descriptors are recycled, so a stale entry would name whatever
block its descriptor describes next (`test_large_free_span_cache` frees a
live 1 MiB block that way when large spans are cached without the bump).
Large spans are no longer cached (the fast path dispatches them before the
fill) and a large free clears its entry with `bump = false`; slab and mid
teardowns still bump.

Since the merge of upstream #93 (2026-11-06) neither exists: the last-span
cache and `g_pagemap_generation` are gone, and the lean `free()` routes a small
block by its VmRegion page tag, so no teardown writes a shared counter.
`test_large_free_span_cache` still runs the scenario, now against the tag.

On the 8-CPU host the bump was worth 1-4% (plain malloc with sub-arenas, 8
threads: 7.21M -> 7.62M). The simulator had its own global counter on the
same path (`g_next_block_id`, a block id taken even with `--no-check`,
removed in `2d4852a`); removing it alone did not help the 128-core box, which
is how the page-map counter was found.

## Freed runs came back too slowly, and the wait for them was too short (2026-09-26)

`test_shared_arena_churn` phase A (32 threads churning 2 MiB blocks through a
1 GiB arena) failed on the 128-core aarch64 box with 1192/1173 of 160000
blocks outside the arena. With that much churn nearly the whole arena is in
the decommit pipeline at any instant, so an allocation that misses has to wait
for a run to be processed. Two things made that wait fail:

- **The drain was serialised by a redundant `mprotect`.** Every entry did
  `mprotect(RW)` before `madvise`, to undo compression's PROT_NONE — even when
  the release had reported no COMPRESSED page. `mprotect` takes `mmap_lock` for
  writing: 0.8 us per call alone, 251 us at 32 threads, and it dragged the
  `madvise` from 6.7 to 123 us. A reusable run now skips it (the entry carries
  `reusable`). Since 2026-12-29 that is a run whose every page is writable; one
  with watched pages takes the `mprotect` (the kernel's first write into it was
  `EFAULT`, upstream #218), and a hot churn has none.
- **The wait was 64 `sched_yield`s**, a few hundred microseconds. It is now
  at least that, then up to 50 ms while runs are still in flight, in the
  shared, node and sub-arena retry loops.

Phase A: 0 of 160000 out, idle and with three copies at once (was 188-264 and
466-548), and the phase takes half the time (1.1-1.3 s vs 2.3-2.5 s). The
timed wait alone also reaches 0; the `mprotect` skip alone 23-85.

## Counting mappings cost more than the compression (2026-09-28)

An application on the 128-core arm64 box under `SMASH_SOFTDIRTY=0` had 503842
mappings, 115 GiB watched, nothing compressed and RSS at 194 GB. Page
protection splits mappings — a write to one page of a read-only run makes that
page writable on its own — and smash counted them by reading
`/proc/self/maps`: once per tick, at the start of every reclaim and sweep range
(every worker, every node group) and again every 256 pages reclaimed. The read
is linear in the mappings (193 ms at 600k, 341 ms at 1M on the 8-CPU host) and
holds the process's `mmap_lock` while the kernel formats it. Reproduced with an
idle 1 GiB next to 1M mappings: 28% compressed after 120 s, against 100% after
16 s without them, a rate matching one read per 256 pages. A shared estimate
(last count plus the runs smash split since, erring high) now serves every
thread; the real count is re-read at most every 20x the last read's cost (at
least 1 s), or every second within a quarter of the cap. 600k mappings: 100%
after 17 s; 900k: 92.8% after 20 s. `test_idle_compress_protread_many_vmas`.

## Phase 3 protected every page with its own mprotect (2026-09-28)

After the `/proc/self/maps` fix the arm64 application still compressed at
~1 MB/s. The new `[smash pipeline]` line showed why: 11 ticks in 9 minutes,
the last 68 s and the slowest 142 s — and everything in the pipeline counts
idle time in ticks. Phase 3 (arm live pages PROT_READ) grouped pages into runs
of 16 but called `mprotect` once per page inside the run: ~30M calls per full
pass there, each a TLB shootdown to every core of a 128-core box in a process
with 500k mappings. Locally (8 GiB, 8 threads writing 16k scattered pages/s)
phase 3 was 2732 of a 2752 ms tick, arming 1.8M pages in 113k runs.
`flushPhase3Run` now checks each page under its lock and arms each contiguous
stretch with one `mprotect`; the run cap is 256 pages (the
`SMASH_PROTECT_CHUNK_PAGES` knob, which nothing had read). Same workload:
2M pages armed in 7708 calls and 26 ms; steady-state phase 3 66-75 ms (the
single pages re-armed after scattered writes — one call each, inherent).

## Phase 2 also protected every page on its own (2026-09-28)

With Phase 3 batched, the arm64 application's ticks were still 80-170 s, now
`phase_ms=1694/611220/16184/150`: phase 2. Per page it made two `mprotect`
calls — escalation to PROT_NONE (read detection before compressing) and,
in `compressPage`'s default deferred path, an unconditional PROT_RW so the
snapshot could read the page. Now:

- escalations are collected per range and armed by `escalateBatch`: every
  page locked and checked, one `mprotect` per contiguous stretch (the idle-bit
  path under root stays per page — it makes no `mprotect`);
- the snapshot reads the page through `/proc/self/mem` (already open for
  `restorePageContents`), which works whatever the page's protection, and
  falls back to the old `mprotect` + `memcpy`;
- the pages left in COMPRESSED_SHADOW that way are made PROT_READ in batches
  (`flushShadowReadable`, one call per contiguous stretch) — shadow pages stay
  readable, as `test_prefetch` requires, and a write now faults and drops the
  blob at once instead of being caught by Phase B's content compare;
- node-group threads take contiguous slices of their queue, not every n-th
  entry, so their pages are adjacent and batch too.

256 MiB idle: phase-2 `mprotect` calls 131072 -> 768. 8 GiB with 16k scattered
writes/s: ~37k calls for ~2.07M pages, all released by tick 32. Shadow-write
stress (writes landing in the shadow window, every value read back): 0 stale
of ~85k checks.

## Hot pages were re-armed every tick (2026-09-29)

With phases 2 and 3 batched, the arm64 application still had 140 s ticks and
per-phase maxima of minutes (`max=184400/304810/18509/20927`). The
`[smash phase time]` split (17 ticks, one worker) showed the compressor was
not computing:

| phase | usr | sys | runq | blocked (s) |
|---|---|---|---|---|
| 1 scan | 2.1 | 42.6 | 13.4 | 66.7 |
| 2 select/compress | 11.0 | 111.4 | 27.6 | 96.0 |
| 3 arm | 2.1 | 49.0 | 22.0 | 147.4 |

Phase 1 makes no system calls, yet spent 109 s in the kernel or blocked
across 39.6k minor faults (~3 ms each): waiting on the `mmap_lock`. The
writers were the application's own threads: `faults monitor=8161544` in 17
ticks, each a SIGSEGV plus an `mprotect(PROT_RW)` of one page (splitting a
mapping), against the compressor's ~1.7M calls. Phase 3 re-armed every ACTIVE
page every tick, so a page the application kept writing cost two `mprotect`
calls and a fault per tick, forever. Raising the worker count
(`SMASH_CPU_PRESSURE_CAP=0`, 4 workers) did not change the maxima.

Now a write fault on a watched page within a tick of its arming
(`cold_count_` <= 1) raises the page's exponent and makes it wait 2^exp ticks
unarmed (`rearm_wait_`, counted down by Phase 3; cap `SMASH_REARM_BACKOFF_MAX`,
default 6 = 64 ticks); a fault after >= 8 quiet ticks clears it. While it waits
Phase 1 holds its cold count at 0: it is unwatched, and the next fault must see
how long it stayed unwritten *after* re-arming. 8 MiB written continuously:
1.00 -> 0.16 write faults per hot page per tick over 19 ticks (and ~1/64 at the
default cap in steady state); idle memory beside it and the hot block once its
writer stops still leave RSS. Counters: `rearm hot= waits=` on the pipeline
line.

First run on the box (tick 17, same workload): write faults 8.16M -> 4.37M,
compressed + shadow 1.55M -> 2.87M, released 684k -> 1.65M; ticks still
97-135 s. Only 46% of faults counted hot: "rewritten within a tick" is a
100 s window when ticks are that long. `/proc/<pid>/maps`: 481k lines, 181k
`---p` and 216k `r--p` anonymous — smash's own protection runs, the process
itself would have a few hundred. Next: `SMASH_RESTORE_GRANULE_PAGES`
(config.md), opt-in until `group nbr_active=` shows the writes cluster.

Second run (2026-09-30, tick 26, 16-page group restore on): compression at
scale at last — 24.4M pages stored, 4.58M compressed and dropped, 7.05M zero
pages, 19.45M still in shadow (released two ticks after compression,
`SMASH_DEFERRED_RECLAIM_DELAY`). But ticks of 724 s: phases 316/386 s, 99% of
tick time in phases (the "75 s outside the phases" earlier was a dump mixing
two ticks). The split had moved: p2 usr/sys/runq/blocked = 236/1228/2527/3307
s, p1 11/508/663/1484 s — waiting for a CPU was now a third of it, with one
worker. Phase 1's 74k minor faults cost ~20 ms each in `blocked`.

The user then pointed out that compression did work at scale, but only
after at least 30 minutes. Every stage counted ticks — cold after 10, one
PROT_NONE read-watch tick, two ticks in shadow: ~14 ticks from arming to
release, 14 s at 1 s ticks and 30 min to hours at 2-12 min ones. Idle time now
advances by the tick's length in nominal seconds (`tick_inc_`,
`nominal_clock_`), stopping at the cold floor; `test_slow_tick` with ~4 s
ticks: idle 64 MiB out of RSS after 21 s instead of still resident after 40.
Under ~700 s ticks the same pipeline takes ~4-5 ticks.

Third run (2026-09-30, `cc8bf50`, `SMASH_CPU_PRESSURE_CAP=0`): compression
from the first minutes (tick 9: 11.8M pages stored, 4.9M released), ticks
166-207 s. Phase 2 thread time 54/273/652/200 s (usr/sys/runq/blocked), and
the new syscall timing named the biggest item: `memread=709400 ms (23584400
calls)` — the snapshot read every page through `/proc/self/mem`, twice with
FixAv (snapshot + verify), ~30 us each under that load. Phase 2's `mprotect`s
were 84 s, phase 3's 90 s, phase 4's 105 s. Now compression candidates are
batched (`makeReadableForSnapshot`): the still-watched ones (PROT_READ or
escalated PROT_NONE — not writable, so nothing can land during the copy)
get one `mprotect(PROT_READ)` per contiguous stretch under their locks and a
plain `memcpy`, no verify; anything else takes the old path. 256 MiB idle:
131072 reads -> 0, phase-2 `mprotect` calls 768 -> 512 (the shadow arming is
no longer needed for them). Writes racing compression (16 threads, compressible
pages, 3 x 40 s): 0 stale of 509952 checks.

Fourth run (`6d96149`, tick 10): 26M pages compressed and released plus 9.5M
zero pages — but one tick of 1448 s, phase 2 1359 s of it, with 2474 s of
*user* CPU for 28.2M compressions (88 us/page; LZ4 is ~5). Nearly every page
took the deep tier (zstd-9): it is eligible at `kVeryColdTicks` (60) cold
ticks, and with idle time in nominal seconds a page reaches that before it is
compressed whenever ticks are long — before, it was compressed a tick or two
after the floor of 10 and got the fast tier. `SMASH_VERY_COLD_TICKS=9999`
removes the deep tier. Also still 16.9M snapshot reads: pages compressed
locally by `flushNodeQueries` (node unknown, own, or its 64K-page queue full
during the backlog) bypassed the readable batches; fixed. Phase 4's releases
took 928 s of syscall time for 26.5M pages (runs capped at 32).

Coarse watching (`SMASH_WATCH_GROUP_PAGES`, 2026-10-09): the other half of
the mapping problem. Pages that go cold seconds apart were escalated,
compressed and released in different ticks, so every tick's protection
changes hit a scattered subset — 64 MiB written in random page order split
into 9445 mappings (one boundary every 1.7 pages) and took 40880 protection
calls. With 16-page groups that become idle together: 678 and 11141. Phase 2
still averages ~10 calls per group (likely node-queue routing and batch
edges splitting groups); not yet looked into.

The CPU-pressure cap (`cpuPressureWorkerCap`) subtracted **every**
thread of the process from `nproc`, busy or not, so a process with >= nproc
threads always gets one worker. Fixed now (load average, floor
`clamp(nproc/16, 2, 8)`; see config.md) — earlier more workers did not help
because everything was lock-bound, but with a third of phase time in the run
queue they now should.

## The slab's cache lines (2026-11-10, issue #49)

A `Slab` was 200 unaligned bytes in a flat array, so slab `i` started
`(i * 8) mod 64` bytes into a cache line (plus 32 for odd arenas): which of its
fields shared a line depended on the size class and the arena. Adding one
24-byte list while fixing the purge moved every benchmark that contends on a
slab, in both directions, by more than the fix itself. `xbench` (64-byte
objects unless said, M objects/s, median of 11-15 runs of 2 s, 8 CPUs; "pre"
is 6cfa4b7):

| Layout | 4 threads on one slab | 4 producer/consumer pairs | 1 producer, 7 consumers |
|---|---|---|---|
| pre: 200 bytes as they fell (`lock_` and `partial_`'s head on one line) | 67.6 | 152.4 | 37.1 |
| the same with one more list, 224 bytes as they fell (`lock_` alone on its line) | 76.4 | 143.8 | 35.7 |
| ... with 80-byte objects (`lock_`, `partial_` and `full_`'s head on one line) | 46.0, pre 63.1 | 152.1, pre 156.1 | 35.8, pre 37.7 |
| aligned; `lock_`, `partial_`, `full_`'s head on line 0 | 63.0 | 145.9 | 34.9 |
| aligned; `lock_` beside the deferred-free fields, lists on their own lines | 54.8 | 142.7 | 34.4 |
| aligned; `lock_`, read-only fields, `partial_`'s head on line 0 | 65.7 | 148.4 | 35.1 |
| **aligned; `lock_` and read-only fields on line 0, lists on 1-2, deferred-free on 3** | **76.1** | **144.1** | **35.7** |

(The rows are from separate interleaved runs; pre measured 67.5-68.0,
151.2-153.7 and 37.1-37.5 across them.)

Waiters read `lock_` in a loop. Whatever the holder writes on that line is
fetched back by every waiter and has to be taken from them again, and whatever
a freeing thread writes there does the same to the holder: with several
threads on a slab the lock's line must hold nothing that is written during a
hold. The cost is the case where only two threads meet (a producer and its
consumer): with `partial_`'s head beside the lock one line changes hands
instead of two, worth 2-4% there. The chosen layout gives the first up for the
second, for every class instead of for one in eight:

| 64-byte objects | pre | now | |
|---|---|---|---|
| 4 threads on one slab | 67.6 | 76.1 | +13% |
| 8 threads on one slab | 48.8 | 60.8 | +25% |
| 8 threads, an arena each | 295.9 | 297.4 | |
| 4 producer/consumer pairs | 152.4 | 144.1 | -5% |
| 1 producer, 7 consumers | 37.1 | 35.7 | -4% |
| `tcbench` random replace, 8 threads (ns/op) | 16.2 | 17.0 | +5% |

256-byte objects: +15%, -4%, -3%. 80-byte objects, where pre already had
`lock_` on its own line: -1%, -4%, -4%. One thread (`tcbench` pair, batch,
random replace, cross-thread free): within 2%.

What the lock change itself costs was measured with the old slab and the new
lock: nothing on the pairs (0.99-1.00) and 3-4% on the fan-out, where seven
threads free to one slab. `unlock()` is now an atomic exchange, because it has
to learn whether a thread sleeps on the word, and that waits for the line when
another thread has touched it since; the plain store it replaces did not. A
variant that kept the plain store and let sleepers wake by timeout was no
faster on the pairs and 18-21% slower with more threads than CPUs.

Not measured: any host with more than 8 CPUs. The longest backoff after
losing the race for a free lock is still the 1024 pauses tuned on the 192-core
host; 64 measured the same here.

## The compressor's worker count (2026-11-10, issue #8)

The count for the next tick is `⌈2 x load⌉`, the load being the CPU time the
default workers spent in the tick's phases per second of wall time
(`worker_scaling.h`; the pipeline line's `busy_ms=` is the last tick's CPU
time, `SMASH_PRESSURE_LOG`'s tick line has `phase_cpu_us=`, `phase_wall_us=`
and `workers=`). What it replaced, and the measurements, are in
[defect-history.md](defect-history.md), "The worker count did not follow the
load".

Two things to know when reading a tick line:

- Under a sustained load the count settles near twice the CPU time per
  second, not near it: the target is a tick no longer than the sleep between
  two ticks. 512 MiB/s of data that compresses by half cost 5.3 s of CPU per
  2.3 s period, a load of 2.3, and ran with 5 workers.
- `phase_wall_us` above `phase_cpu_us` is workers waiting, for the process's
  `mmap_lock` or a page lock, and more workers do not shorten it. The count
  ignores the wait on purpose.

The measurement costs two `clock_gettime(CLOCK_THREAD_CPUTIME_ID)` calls per
worker per phase, a system call each: at most 80 a tick with 8 workers.

## Three costs the per-commit sweep found (2026-12-08)

A sweep of the branch commit by commit (default mode, the microbenchmarks
below) showed three steps up that no single commit explained on reading.
All numbers: the 8-CPU, 4-node dev box, libraries built the same way,
interleaved runs, medians of 11. "Before" is 240f5bd.

**The release walk fought itself for cache ways.** A large `bootstrapArray`
is its own page-aligned mapping, the per-page arrays are indexed by the page
number, and the byte-per-page ones are a whole number of pages long: entry i
of each sits in the same L1 set as entry i of every other. The walk in
`releaseCompressedPages` writes some twenty of them per page, against 8
ways. Each array added since the walk was written made it worse, which is
why no one commit stood out. Each large array now starts a different number
of cache lines into a mapping 4 KiB longer (`bootstrapArray`,
`nextArrayStagger`):

| | before | staggered |
|---|---|---|
| `malloc(2 MiB)` + `free`, one byte written | 38.8 us | 12.1 us |
| one block doubled by `realloc` from 1 KiB to 32 MiB | 0.83 ms | 0.47 ms |
| 100 000 blocks of 16-1024 bytes, freed in random order, per block | 44.8 ns | 39.6 ns |

On the OpenFOAM node's CPU (no AVX, another cache) the pair went 37 -> 11 us.
It does nothing for a program that frees blocks of thousands of pages: there
the walk's misses are real ones (the rotor disk solver, 7-21 k pages per
block, 13.53 s per iteration either way), and what would help is not walking
pages the compressor never touched.

**Every small free tested the double-free switch.** `ThreadCache::deallocate`
began with `doubleFreeChecksEnabled()`, a function-local static: a guard
load, a value load and a branch, and enough code that the push was not
inlined into `free`. The lean free now calls `deallocateLean`, which has
neither, and a policy switches the lean entries off instead
(`leanEntriesAllowed`):

| | before | lean |
|---|---|---|
| `malloc(64)` + `free` | 11.8 ns | 7.2 ns |
| 100 000 blocks of 16-1024 bytes, freed in random order, per block | 39.6 ns | 35.7 ns |
| `malloc(64)` + `free`, `SMASH_DOUBLE_FREE=warn` | 15.7 ns | 16.5 ns |

**Every worker's bucket stats were written twice at process start.** A
`CompressWorker` held `SizeClassStats sc_stats[5632]`, 924 KiB, as a member:
value-initialized when the worker was made, then overwritten with a copy of
worker 0's, bucket by bucket, because no bucket compared equal to zero
(`profile_best_tier` started at 255). The pool's workers and every node
group's are made in `start()`: 16 of them here, 30 MB of memset and 2700
page faults in every process, compressing or not. The table is now memory
of its own that starts as untouched zero pages (`bootstrapArray`, or the
node's `NodeBumpAlloc`), the field is stored biased by one, and the seeding
skips buckets that are zero:

| an empty process (`malloc(100)`, `free`, exit) | before | lazy |
|---|---|---|
| `posix_spawn` to exit | 16.3 ms | 7.9 ms |
| peak RSS | 23.4 MiB | 8.5 MiB |
| minor faults | 4941 | 1481 |
| peak RSS, `SMASH_NUMA_COMPRESSOR=0` | 15.5 MiB | 8.2 MiB |

glibc alone: 1.3 MiB and 69 faults. Still there: the seeding reads worker
0's table once per worker made after it (0.6 ms and 230 faults of the 7.9 ms
here, all of it for nothing when no profile was loaded).

That version kept the memory for eight seconds. Every eighth tick the
coordinator recomputes each bucket's efficiency and budget hint
(`recomputeMarginalEfficiency`) and stored both in every bucket of every
worker, 0 over 0 for all but the few in use, which is enough to make each
page the process's own. Found by measuring the fixed library against the
commits before each regression, not against its parent: the cold-heap floor
had not moved. The recompute now stores a value only where it differs:

| | before | lazy table | + stores only changes |
|---|---|---|---|
| idle process, RSS after 18 s | 23.8 MiB | 23.9 MiB | 9.6 MiB |
| 256 MiB heap gone cold, RSS floor | 64.8 MiB | 64.9 MiB | 50.6 MiB |
| the same, of the peak | 23.2 % | 24.4 % | 19.1 % |

**Against the commits before each step** (same harness, interleaved, medians
of 9 for the first two rows, 11 for the third and 5 for the last two; "before the step" is the parent
of the first commit the sweep named):

| | before the step | at 240f5bd | fixed | upstream 8778440 |
|---|---|---|---|---|
| `malloc(2 MiB)` + `free` | 16.5 us (d5ab56d; fork point 11.9) | 37.9 us | 12.1 us | 7.7 us |
| `malloc(64)` + `free` | 13.9 ns (2722f2f), 11.2 ns (18a5bb6) | 12.3 ns | 7.2 ns | 6.0 ns |
| process start to exit | 9.0 ms (ab457c4) | 16.1 ms | 7.8 ms | 8.7 ms |
| cold-heap RSS floor, of the peak | 19.5 % (ab457c4) | 23.2 % | 19.1 % | |
| process CPU over 30 s idle while that heap is compressed | 1416 ms (304da9f) | 1595 ms | 1585 ms | |

The last row is the one regression of the sweep these changes do not touch:
the step at 9ee2448 (every compressor thread works every pool of a phase),
which belongs to the per-node groups: `SMASH_NUMA_COMPRESSOR=0` took 22 %
off it when the causes were looked for. Not fixed.

**One number that moved without a cause.** 64 KiB and 320 KiB churn
(`LargeBlockCache`, 34 ns per pair) measured 38.5 ns with the third change
built in one directory and 35.3 ns built in another, from the same source,
and the same with `SMASH_NO_COMPRESSOR=1`, where no worker exists. The
instructions per pair are the same in all three libraries (within 1 %); the
cycles per instruction are not. It is where the code landed, and it will
move again with the next unrelated edit: read a difference under 15 % on
that pair with that in mind.

## The lean entries' alignment (2026-12-09)

`malloc(64)` + `free` in a loop (the harness's `small_pair`, one thread, AMD
Zen 3) measured 8.6, 7.5 and 9.6 ns on three consecutive commits. The second
change (the routing memo keyed on the stack depth) added instructions to the
lean `malloc` and was faster; the third (migration hints) touched neither
entry and was 29 % slower. The instructions of `xxmalloc` and `xxfree` in
the last two libraries are identical; `perf stat` shows the same cycles and
3.35 against 2.58 instructions per cycle, with no difference in branch or
cache misses, and the result does not depend on where the stack is.

What differed is where the linker put the entries:

| Build | `xxfree` | `xxmalloc` | pair |
|---|---|---|---|
| depth-keyed memo | line + 0 | line + 16 | 7.4 ns |
| the same, `-falign-functions=64` | + 0 | + 0 | 7.4 |
| the same, `-falign-functions=32` | + 0 | + 32 | 9.6 |
| migration hints | + 0 | + 32 | 9.6 |
| the same, `-falign-functions=64` | + 0 | + 0 | 7.5 |
| the same, `-falign-functions=32` | + 32 | + 32 | 9.6 |
| migration hints, the four entries `aligned(64)` | + 0 | + 0 | 7.4 |

So `xxmalloc` 32 bytes into a cache line costs 2.2 ns per pair, and 0 or 16
bytes in does not. The pair is one dependency chain through memory (`free`
stores the lane's count and slot, `malloc` loads them back), and how fast the
processor forwards those stores depends on where the instructions sit; which
mechanism it is was not established. The mixed-size benchmark does not show
it (35-36 ns in every build).

`xxmalloc`, `xxfree`, `xxcalloc` and `xxrealloc` are now declared
`aligned(64)` in front of `ALLOC8_REDIRECT`, so their placement no longer
depends on what was linked before them (`test_lean_entry_align`).

What it means for measuring: a difference on this path between two builds
says nothing until the entries' instructions (`objdump -d`, addresses
masked) and addresses (`nm`) have been compared. The earlier "12 % faster"
of the depth-keyed memo was the same effect in the other direction: the
commit before it has `xxfree` and `xxmalloc` both 32 bytes in (8.6 ns).
Not measured: other processors, and the alloc8 wrappers (`malloc`, `free`)
in front of the entries, which are not pinned.

### 64 KiB churn moves 5 % with the link layout (2026-12-10)

The commit that added the path wrappers (upstream #127) changes nothing a
64 KiB `malloc`+`free` runs, and the pair went from 34.6 to 36.5 ns (11
interleaved runs, ranges apart). The hot functions (`LargeAlloc::allocate`,
`deallocate`, `PageMap::set`, `mallocSlow`, `freeFull`) have the same
instructions and the same offset in their cache line in both libraries;
branch, L1 and TLB misses are the same, and only the instructions per cycle
differ (3.89 against 3.67). What moved is their distance: twelve PLT entries
went away (libsmash defines `open`, `rename` and the others itself now), so
part of `.text` moved by 0xf40 and the rest by 0x1000. The same sources with
192 bytes of text that nothing calls appended to `smash_heap.cpp` measure
34.6 ns again; with 2 KiB appended where it moves nothing hot, 36.5.

So a difference of this size on this benchmark between two builds is not
evidence about either: compare with a padded build before looking for a
cause. The mechanism (which pair of functions collides, and in what) was not
looked for, and nothing pins the layout.



**`ThreadCache::refill` too (2026-12-16).** The merge step that added the
stdio holds touched no allocator function, and larson read 141 → 137.5 M
ops/s (11 interleaved runs; 133-136 in two rounds of 7 and 9): the relink
had moved `refill` from the start of a cache line to offset 32. Declared
`aligned(64)`: 139.9.

**A second range compare on the large path (2026-12-16).** The merge step
that sends the dynamic linker's allocations to the system allocator asked
two ranges where there was one, at every allocation above the small sizes:
64 KiB churn 33.2 → 33.7 ns and 320 KiB churn 33.3 → 34.3 ns (11
interleaved runs). The step's own gate read it as noise (34.0 / 34.2); the
end-of-merge comparison against the tip before the merge did not, and four
libraries between them put it on that step. One bounding range in front
(`g_system_alloc_hull`): 33.3 and 33.6. For a call site in a library that is
mapped between libc and ld.so it is three compares where there were two.

## A read-only flag beside a written counter, and threadtest's two speeds (2026-12-09)

With the placement policies compiled in (`-DSMASH_PLACEMENT_EXPERIMENTS`) and
none switched on, `bench_alloc_speed --threads 4 --bench threadtest` lost a
third of its throughput. The checks are three loads of `bool`s that are
written once at init. `perf stat`: the same cycles, 1.80 against 1.17
instructions per cycle, fewer cache misses. `nm -n` on the library showed why:

```
196050 b smash::Slab::slab_tick_
196058 b smash::Slab::resident_empty_bytes_    <- written at every empty-span transition
196060 b smash::Slab::age_hot_reuse_           <- read on every free that reaches the slab
196061 b smash::Slab::age_order_
196062 b smash::Slab::density_
```

The flags are now one `alignas(64)` struct (`g_placement`, `span.h`). Twelve
runs each, interleaved, M ops/s, sorted:

| Build | runs |
|---|---|
| commit before the policies | 64 65 65 65 66 66 66 87 88 90 90 92 |
| default build | 65 65 65 65 65 69 87 87 89 89 89 90 |
| default build, flags in the struct | 65 65 68 77 87 89 89 89 90 90 90 91 |
| policies compiled in, flags as separate statics | 56 57 57 57 57 57 57 57 70 70 70 70 |
| policies compiled in, flags in the struct | 64 64 77 78 84 86 86 87 87 88 88 88 |

Two things to take from the table.

**A static that is read on a hot path must not be placed by the linker.** A
`static inline` flag lands wherever its neighbours in `.bss` are, and one of
them may be an atomic that other threads write. Put read-mostly switches that
hot paths test into an aligned struct of their own. (`Slab::resident_empty_bytes_`
still shares its line with `VmRegion::numa_region_` and several function-local
statics; none of those was measured.)

**threadtest at 4 threads has two speeds, about 65 and about 89 M ops/s, for
one and the same library**, chosen per process. The commit before this work
shows it too, so it is not the policies. A median over 5 or 7 runs lands on
either side: the same library read 66, 87 and 88 in three sessions on one
evening, and a "10 % regression" and a "27 % regression" were both this.
Compare the runs themselves, twelve or more per build, never the medians.
What picks the speed was not established (the four threads share one call
site and so one slab per class either way; thread and memory placement on
the four NUMA nodes of the dev box is the first thing to look at).
The page lock in the release path is what picks it: see the next section.

## A free does not lock pages that are still ACTIVE (2026-12-10, upstream #102)

`releaseCompressedPages` took every page's lock, cleared about fifteen
per-page entries and unlocked, for each page of every span or block given
back. A page that is still ACTIVE owns no blob and is now claimed with a CAS
ACTIVE -> EMPTY and no lock; its entries are cleared only where they are set.
What that requires of the compressor and of the restore paths is in
[conventions.md](conventions.md). `SMASH_LOCKED_RELEASE=1` is the old walk.

`bench_alloc_speed --threads 4 --bench threadtest`, 14 runs each, interleaved,
M ops/s, sorted:

| Library | runs |
|---|---|
| commit before | 63 64 64 64 64 65 77 79 84 86 86 87 87 88 |
| this change | 96 98 98 99 99 99 99 100 100 100 100 100 100 100 |
| this change, `SMASH_LOCKED_RELEASE=1` | 64 65 65 65 78 80 85 87 87 88 88 88 88 89 |
| upstream #101 (f9bc562) | 57 58 60 61 65 74 74 75 75 75 84 84 85 85 |
| upstream #102 (b365593) | 83 84 85 86 87 87 87 87 87 87 88 88 88 88 |

So the two speeds of the section above were the locked release: one library
has them with the switch and not without. Upstream explains them by where
ASLR puts things; that was not looked into here. The rest, medians, commit
before -> this change:

| Benchmark | |
|---|---|
| 2 MiB malloc+free | 11.3 -> 9.1 us (11.9 / 12.0 -> 9.5 / 9.6 in a second round, each source in two layouts) |
| larson, 4 threads, 12 runs | 107-132 -> 122-136 M ops/s |
| malloc(64)+free | 7.17 -> 7.25 ns, and 7.17 -> 7.18 with every function aligned to 64 bytes |
| mixed small sizes | 34.1 -> 33.1 ns |
| 320 KiB churn | 37.9 -> 37.4 ns |
| cold restore, write-hot, bench_sqlite | unchanged (7.88 -> 7.87 us/page, 55.5 -> 55.0 M ops/s, 69.7 -> 69.7 % RSS reduction) |

### 64 KiB churn has two speeds too, by code placement

The same comparison read 35.0 -> 37.5 ns for `malloc(64 KiB)` + `free`, in
three rounds of 11 runs. That path (the `LargeBlockCache`) never reaches the
release, and the functions on it are instruction for instruction the same in
both libraries, except `PageMap::set`, where the compiler inlined a cold
allocation it had left out of line (the unit grew). Inert padding in the text
section moves the result both ways:

| Library | ns |
|---|---|
| commit before | 35.6 |
| commit before, 800 / 848 bytes of padding ahead of the entries | 37.1 / 37.3 |
| this change | 38.8 |
| this change, 1 byte / 3248 bytes of padding | 34.6 / 35.6 |
| commit before / this change, `-falign-functions=64` | 33.5 / 36.4 |

So it is about 35 or about 37.5 ns per build, and which one is not decided by
the source. **What decides it was not established.** It is not the alignment of
any function on the path (the table of their addresses in ten builds separates
nothing, and the two 64-aligned builds differ), not the two fields the change
added (padding the old library by the same 8 bytes: 34.5; moving them into
existing padding: 37.6), and not misses: `perf stat` shows the same branch and
L1 misses and 3.89 against 3.59 instructions per cycle. The samples of the
slow build pile up in `LargeAlloc::allocate` at the unlocked load of the
bucket's count, which the previous `free` stored a few hundred instructions
earlier, so a predictor keyed on instruction addresses is the first suspect.
Until that is known, **a 64 KiB churn difference under 10 % between two builds
means nothing without a padded build of each**: add a `used`, `noinline`
function of `.fill N,1,0x90` after the includes of `smash_heap.cpp` and
measure two or three values of N.

## The shadow cap (2026-12-10, upstream #104)

A page compressed in the default deferred mode keeps its frame beside its
blob until Phase B has seen it unwritten, so a heap that goes cold at once
holds every blob in addition to every frame for a tick or two. 384 MiB filled
and left alone, cold timeout 2 s, RSS sampled every 20 ms; peak above the
level after the fill, and when RSS first came within 10 % of its floor:

| `SMASH_SHADOW_CAP_DIV` | reclaim delay | small objects | 2 MiB blocks | floor reached |
|---|---|---|---|---|
| 0 (no cap, as before) | 2 ticks | +23.2 % | +17.6 % | 4.9 s |
| 0 | 1 | +23.2 % | +17.5 % | 3.9 s |
| 4 | 1 | +23.9 % | +17.7 % | 3.9-4.0 s |
| 8 | 2 | +13.8 % | +13.3 % | 7.0 s |
| **8 (default)** | **1 (default)** | +13.4 % | +13.3 % | 4.9-5.0 s |
| 16 | 1 | +7.6 % | +7.8 % | 6-7 s |
| 16 | 2 | +7.3 % | +7.8 % | 9-11 s |
| 32 | 1 | +3.7 % | +4.6 % | 9-11 s |

The cap is what it says: the overshoot is bounded by 1/N of the heap, and the
wave takes about (blob bytes / cap) x delay ticks. Upstream's pair is the one
that halves the overshoot without making the floor later than it was, which
is why the delay changed with it. Upstream reports about 6 % for Redis at
1/8; that is the data (its blobs are a smaller share of the heap), not a
different cap. Steady state at delay 1 against 2 is in
[config.md](config.md): nothing measured got worse.

## Always-inline lock paths: measured, not taken (2026-12-10, upstream #107)

Upstream marks `Spinlock::lock()`'s uncontended attempt, `unlock()`,
`tryLock()` and `VmRegion::pageIndex()` `always_inline`, after an unrelated
change pushed GCC's inliner past a growth limit and every slab lock became a
call (larson -23 %, threadtest -39 % at 8 threads there). This branch's lock
is a different one (it parks), its `lock()` is already a fast attempt plus an
out-of-line `lockSlow()`, and the same attributes measured as follows, dev
box, medians of 9, three text layouts of each build where a range is given:

| | commit before | attributes as upstream | plus `LockGuard` and the lookup's quick test inline |
|---|---|---|---|
| 64 KiB malloc+free | 34.5-35.2 ns | 36.8-37.8 | 34.9-36.9 |
| 320 KiB malloc+free | 34.6-34.9 ns | 37.2-37.6 | 35.6-36.6 |
| malloc(64)+free | 7.11-7.22 ns | 7.22-7.28 | 7.11-7.17 |
| 2 MiB malloc+free | 9.48-9.60 us | 9.54-9.60 | 9.58-9.72 |
| threadtest, 8 threads, 10 runs | 137-165 M ops/s | 149-168 | 142-165 |
| larson, 8 threads, 10 runs | 237-254 M ops/s | 235-257 | 230-251 |

Nothing gained, and the cached large blocks lose 1-9 %: forcing `unlock()`
inline left `LockGuard`'s destructor as the call instead, and forcing
`pageIndex()` inline put `lookupIdx()` out of line, which a direct-mapped
block's address reaches on every malloc and free (the tracking hash exists in
the default mode). An `always_inline` moves the inliner's budget; it does not
add to it. So the attributes are not on this branch. What they insure against
is real (at step #102 an untouched `PageMap::set` was compiled differently
because the unit had grown), and the per-step benchmarks are what watches for
it here: **when larson or threadtest drops after a change that touches no
allocation path, look for `Spinlock::lock`/`unlock` or `pageIndex` in
`nm` or in the profile before anything else.**

## Finer size classes, and how long a span should be (2026-12-10, upstream #106)

Upstream #106 has two parts: 8 size classes per doubling above 1 KiB instead
of 4 (36 -> 52 classes), and span lengths for the capped classes (those whose
objects are too large for 8 pages to hold 64) chosen between 4 and 8 pages for
the least space left over behind the last object. Measured apart here, dev
box, medians of 10 (larson and threadtest from `bench_alloc_speed`, 2 s runs;
SQLite from `bench_sqlite`, 5 runs):

| | threadtest 4 thr | larson 4 thr | larson 8 thr | SQLite peak RSS |
|---|---|---|---|---|
| 36 classes (before) | 98 M ops/s | 133 | 252 | 230 MB |
| 52 classes, capped spans 8 pages | 114 | 129 | 246 | 198 |
| 52 classes, upstream's 4-8 pages | 111 | **111** | **210** | 198 |
| 36 classes, upstream's 4-8 pages | 94 | 101 | | 216 |
| 52 classes, 8-15 pages for every capped class | 145 | 124 | 238 | 195 |
| 52 classes, 8-15 pages above 4096 B only | 144 | 135 | | |
| **52 classes, the rule taken** | **144** | **133** | **257** | **195** |

The classes are the gain upstream describes: SQLite's 4.4 KB pages take the
4608 class instead of 5120 (peak 230 -> 198 MB, RSS while serving 156 -> 143,
throughput 107.1k -> 110.4k ops/s), and threadtest, whose sizes run to 16 KiB,
touches less memory.

The shorter spans are a loss here. With the classes already finer they give
SQLite nothing, and a span with fewer objects is taken from the slab's lists
and given back more often: larson -14 % at 4 threads and -15 % at 8 (upstream
measured it unchanged; its larson was not the build's fastest path there, the
lock-free release of #102 is what made span turnover visible here). What they
save is real where it applies: a block of 5000 B costs 10.2 % over its size
in an 8-page span (6 objects and 2 KiB, on a page the last object shares, so
resident) and 3.5 % in a 5-page one.

Longer spans save the same and hold more: 5120 B in 10 pages is 8 objects and
nothing left. Three findings decided the rule (`kLongestSpanPages` in
`size_classes.h`):

- **Objects per span is what the large classes lack.** 8 to 15 pages for the
  classes above 4096 B took threadtest from 114 to 144 M ops/s (185 -> 272 at
  8 threads): with 2 to 7 objects in a span, every few allocations are a
  span leaving the slab's lists and coming back.
- **Longer spans cost larson where the span already holds enough**: for the
  classes of 4096 B and below, 124 M ops/s against 135, and nothing gained on
  threadtest. Why was not established (a producer and a consumer meet in the
  same span's bitmap more often when the span holds more, perhaps). So a span
  is lengthened only when 8 pages hold fewer than 8 objects or leave more
  than 4 % unused; at 4 KiB pages that is 2560, 2816, 3072, 3328 and 3840 B
  below 4096 B, and every class above but 8192 and 16384 B.
- **On a tie the shorter span.** 8192 B has nothing left over at any length.

Resident cost of 200 MiB of blocks of one size, over the bytes asked for
(compressor off): 2500 B +10.2 % with 8 pages, +3.5 % upstream's, +3.2 % the
rule's; 3300 B +11.3 / +4.6 / +1.6; 5000 B +10.2 / +3.5 / +3.2; 6600 B +9.7 /
+4.6 / +1.6; 15000 B +10.2 / +10.2 / +3.1. `test_class_rounding` holds three
of these.

Two costs of the larger class count that upstream's change carries and this
branch does not:

- **A multiply on the free path.** A thread cache stack's index was
  `lane * kNumClasses + class`: two one-cycle `lea`s for 36, an `imul` by 52
  (3 cycles) after. It is on the way from a freed pointer to its lane's count,
  which the next malloc of that class reads: malloc(64)+free 7.16 -> 7.77 ns.
  A lane has 64 stacks now (`kLaneStride`), the index is a shift and an add,
  and the pair is 7.1-7.2 ns. The stacks of the 12 classes that do not exist
  are never touched (131 KB of address space per thread at 16 arenas instead
  of 104).
- **The slab table was written at start.** A `Slab` per arena and class for
  the 128 arenas the build allows was constructed whole, 1.2 MiB of every
  process's RSS and 1.7 MiB with 52 classes: idle RSS 8.6 -> 9.1 MB. Only the
  slabs of the arenas in use are constructed now (16 on this host, 208 KiB):
  7.7 MB (`test_slab_table_lazy`).

The rest of the set against the commit before, 9 runs: malloc(64)+free 7.12
-> 7.16 ns, mixed small 34.1 -> 33.8, 64 KiB churn 34.9 -> 34.4, 320 KiB 34.7
-> 34.8, 2 MiB 9.59 -> 9.61 us, process spawn 6.25 -> 5.93 ms, threadtest at
8 threads 163 -> 266 M ops/s. SQLite's cold-read median went from 13.3 to
2.6 us, with every variant of the 52 classes (not looked into). Redis: end
RSS 160 -> 159 MB with overwrites on a hot 5 % of keys, 206 -> 175 MB uniform
(3 runs each, 169-204). `rss_reduction_pct` on SQLite reads lower, 69.7 ->
65.5 %: the same floor (69.7 -> 67.3 MB) under a smaller peak.

One of the variant builds (52 classes, 8-page spans: a constant table apart
from the others) ran malloc(64)+free at 8.6-8.7 ns in two separate runs
against 7.1 for its siblings: the fast path's sensitivity to placement again
("The lean entries' alignment"), not looked into since that variant is not
the one taken.

## What a fault restores besides its page (2026-12-11, upstream #149)

Until this step a fault on a compressed page also restored two compressed
pages on each side, inside the block (`SMASH_PREFETCH_WINDOW`), whatever the
access looked like. Upstream #149 adds a policy that restores nothing for a
lone fault and reads ahead of a sequence of faults that looks like a scan
(`SMASH_PREFETCH=adaptive`; the rules are in [config.md](config.md)), and
makes it the default. Whether it should be the default here was a question
for measurement; it is, with one rule added.

All on the 8-CPU development host, soft-dirty tracking, cold timeout 2 s.
"before" is the library of the step before (fixed window, no mark on a
prefetched page); the other columns are this step's library under
`SMASH_PREFETCH=fixed`, the default, and `off`.

**Upstream's benchmark** (`bench_prefetch_scan --cool 10`: 256 MiB is
filled, goes cold, is read once in allocation order, goes cold again, and 5 %
of the objects are then read in random order; medians of 3):

| 512 B objects, full mode | before | fixed | adaptive | off |
|---|---|---|---|---|
| scan, s | 0.75 | 0.75 | 0.68 | 0.97 |
| scan, faults | 16 727 | 16 727 | 6 673 | 66 561 |
| random reads, s | 0.84 | 0.80 | 0.35 | 0.36 |
| random reads, p99 µs | 186 | 178 | 36 | 44 |
| RSS after the random reads, MB | 226 | 226 | 118 | 115 |

| 2 MiB blocks, large-only | before | fixed | adaptive | off |
|---|---|---|---|---|
| scan, s | 0.62 | 0.62 | 0.58 | 0.76 |
| scan, faults | 22 400 | 22 400 | 7 793 | 66 048 |
| RSS after 6 random blocks, MB | 117 | 117 | 36 | 36 |

A scan is a tenth faster and takes 40 % of the faults; random reads take 42 %
of the time and bring back half the memory, because four of the five pages
the fixed window restored for each of them were never read.

**Pairs of faults from two call sites** (since 2026-12-29, from upstream #217;
6-CPU VM, medians, old and new library interleaved, 2 s floor). Redis with
600 000 values of about 100 bytes of JSON, cooled, then 2000 random GETs a
second for 10 s; and a scratch program that reads an entry and its 200-byte
value, 10 000 lookups a second for 8 s:

| | before | after |
|---|---|---|
| Redis, half deleted (5 runs): RSS while serving, MiB | 95.7 | 90.1 |
| prefetched pages / of them seen read | 10 080 / 1 620 | 5 549 / 977 |
| p50, p99, us | 72, 218 | 75, 208 |
| Redis, all values (3): RSS, MiB | 93.1 | 90.8 |
| entry and value (5): RSS, MiB | 120 | 115 |
| p99, us | 74 | 46 |
| mean, us | 9.4 | 9.9 |

The latency of Redis did not move beyond its spread (upstream: p99 4.2 to
1.1 ms and RSS 227 to 193 MiB on a Graviton4). The scratch program's
mean is 5 % worse: its table is small and read all over, so a good half of the
pages the pairs guessed were read later. `bench_sqlite` and
`bench_prefetch_scan`: no change in any figure (3 runs each).

**A heap that is read again and again** is where upstream's policy loses,
and where the fixed window already did (a scratch program: 256 MiB of 512 B
objects, read in allocation order every 6 s, eight times; whole-process CPU):

| eight scans | fixed | adaptive as upstream has it | adaptive | off |
|---|---|---|---|---|
| time in the scans, s | 5.47 | 5.60 | 3.36 | 4.17 |
| faults | 154 000 | 53 000 | 20 000 | 200 000 |
| pages compressed | 317 000 | 467 000 | 200 000 | 200 000 |
| CPU, user + system, s | 6.5 + 17.9 | 7.5 + 13.7 | 4.3 + 2.0 | 4.4 + 2.6 |

With no prefetch every page faults, so every page backs off: after the first
scan the heap stays resident past the next one, and it is compressed in
every second or third interval only. A page that prefetch restores does not
fault. Where the tracker sees writes only (soft-dirty, uffd) nothing says
that it was read, it carries no back-off, and it is compressed again before
the next scan, every time: under upstream's rule nine pages in ten, for good
(6 670 faults in each of the eight scans), and each scan pays for 58 000
decompressions and the compressor for as many compressions. The fixed window
has the same defect for three pages in four. The system time in those
columns is the price of a heap whose pages are in different states page by
page: one `mprotect` per page where a contiguous run takes one.

**The rule added here** (`noteStreamPassed`, `SMASH_PREFETCH_STREAM_SEEN`):
when a fault joins a stream, the pages the stream restored and has now moved
past were read, since the scan got to this fault through them. Each counts as
a page that came back, for itself (`recompress_count_`) and for its bucket,
as a fault would have counted. The pages restored ahead of a stream's last
fault are never confirmed and stay guesses (at most `SMASH_PREFETCH_MAX` per
stream). An eager fill page is excepted for its bucket, as in the fault path,
and whether a page is one is recorded when it is restored
(`test_peak_fill_back` found that: asked later, the scan in between has made
the page ordinary). With the rule the repeated scan costs 20 000 faults, a
tenth of what it costs with no prefetch at all, and no more compressions.

Random reads repeated the same way (5 % of the objects every 6 s, eight
times): fixed 4.15 s in the reads, 188 MB resident on average, 364 000
compressions, 25.5 s of CPU; adaptive 3.01 s, 139 MB, 180 000, 13.4 s, which
is what no prefetch gives (2.76 s, 138 MB, 178 000, 12.9 s).

**The gate** (previous step against this one): cold restore 8.37 → 7.68 µs
per page, `bench_sqlite` cold p99 86.9 → 79.6 µs, everything else within
1-2 %.

What the default does not do that the fixed window did: bring back the pages
around a lone fault. An object of three pages read once costs two faults
where it cost one; a bucket where that is the usual case is found by the
probe (`pf_adj_`) and given the fixed window. The storm tests of the refault
budget run `SMASH_PREFETCH=fixed`: their storm is a read in order, and a
ninth of the faults is under their budget.

## Large-block entries on a line (2026-12-11)

The same thing as the lean entries, one level down. The harness's `mid64k`
(100 blocks of 64 KiB, malloc and free through the block cache, one thread)
read 34.6, 35.7 and 37.6 ns per operation on three consecutive commits: the
step before, the grouped external-page hash, and the holds for upstream
#141's calls. Neither of the last two is on that path except for
`VmRegion::contains`, which the free calls and which was inlined in the
first and third build and not in the second. 15 interleaved runs each, no
overlap between the first and the third.

| Build | `LargeAlloc::allocate` | `::deallocate` | `mid64k` |
|---|---|---|---|
| the step before | line + 0 | + 16 | 34.6 ns |
| + grouped hash | + 32 | + 0 | 35.7 |
| + holds | + 48 | + 48 | 37.6 |
| the step before, `-falign-functions=64` | + 0 | + 0 | 34.7 |
| + holds, `-falign-functions=64` | + 0 | + 0 | 34.5 |
| + holds, the two functions `aligned(64)` | + 0 | + 0 | 34.7 |

With every function on a line the first and the third build measure the
same, so the 9 % was placement and none of it the code. `allocate` and
`deallocate` are declared `aligned(64)` now (`large_alloc.h`), and
`test_large_entry_align` reads the built library's symbol table for it
(they are local symbols; the clones the optimizer makes keep the
alignment). Which of the two matters, and whether `mallocFull`, `freeFull`
and `mallocSlow` have a bad position of their own, was not separated: they
sat 0, 32 and 16 bytes into a line (`mallocFull`), 48 in all three builds
(`freeFull`), and the result followed the two that are pinned now.

**`mallocFull` and `freeFull` do have a bad position of their own
(2026-12-12).** The port of upstream #164 added a load and a branch to
`SmashHeap::malloc` and `mallocSlow`, and `mid64k` went from 36.3 to 43.6 ns
as built (9 interleaved runs, no overlap) while the two builds with
`-falign-functions=64` measured 35.15 and 35.23. `LargeAlloc`'s two entries
were on a line in all of them. What had moved was `mallocFull`, from 48 to
32 bytes into its line, and `freeFull`, from 32 to 16. With those two
declared `aligned(64)` the as-built library measures 35.3 ns; `mallocSlow`
on a line as well changes nothing (35.3). Both are pinned now and
`test_large_entry_align` reads them too. Larson did not follow (130.8,
133.3, 135.5, 134.6 over the four builds, ranges overlapping).

**SQLite's cold p99 moves the same way.** `bench_sqlite`'s p99 of a query
that meets compressed pages read 92.5, 85.5 and 89-92 us in the gates of
three consecutive steps, none of which changed the fault path. Nine
interleaved runs of four builds: the step before 84.9, this step 92.1
(+9 %); the same two with `-falign-functions=64`, 84.6 and 83.9. Which
function it is was not looked for, and nothing is pinned for it. So for a
gate: **a difference on a path the change is not on is checked first by
building both sides with `-falign-functions=64`**, which costs two builds
and one benchmark and has answered the question both times. Making that
flag the build's default would take these out of every later comparison;
it was not done here (it moves every function of the library, and has only
been measured on these two benchmarks).

**The first gate run of this step measured nothing**: the harness takes
library names, it was given paths, the preload did not resolve and both
columns were glibc. What showed it was that nothing was compressed in
either column (`cold_rss_end_pct` 100.2 against 19.1 in the gate before).
A column whose compression numbers read as "no smash" is no smash.

## What counts as coming back (2026-12-12, upstream #154)

A page that faults back from compression waits twice as long for its next
compression (`recompress_count_`), and its bucket counts it as come back.
Upstream #154 calls that thrash only when the page had been compressed for
less than the cold floor and its fault did not join a prefetch stream, makes
the bucket's bias a rate (it was a latch there) and stops a resident page's
quiet ticks from lowering its count. This branch had the last two already
(came back against kept; the count falls only while a page is compressed),
and its rule for streams is the opposite one (a page a stream restored and
passed counts as come back: "What a fault restores besides its page"). So
upstream's rules were built in behind switches and measured.

256 MiB of small objects, read every P seconds, in order or a quarter of
them at random; cold floor 2 s; 8 cycles at P = 6, 6 at P = 14; soft-dirty
tracking (reads of resident pages are not seen). Scan seconds are the sum
over the cycles, RSS the average while idle:

| workload | rule | scans s | compressions | RSS MB |
|---|---|---|---|---|
| in order, P = 6 | every come-back counts (before) | 3.37 | 200 000 | 250 |
| | window = the floor (upstream's) | 3.79 | 266 000 | 224 |
| | and streams exempt (upstream's rule) | 5.57 | 532 000 | 244 |
| | window = 8 ticks (taken) | 3.36 | 200 000 | 250 |
| random, P = 6 | before | 3.76 | 164 000 | 237 |
| | window = the floor | 5.13 | 260 000 | 222 |
| | and streams exempt | 4.92 | 245 000 | 224 |
| | window = 8 ticks | 4.05 | 171 000 | 249 |
| in order, P = 14 | before | 3.25 | 266 000 | 171 |
| | window = the floor, or 8 ticks | 4.12 | 399 000 | 106 |
| random, P = 14 | before | 4.51 | 280 000 | 180 |
| | window = the floor, or 8 ticks | 5.45 | 355 000 | 103 |
| in order, P = 30, floor 10 s (5 cycles) | before | 2.63 | 200 000 | 186 |
| | window = 8 ticks | 3.48 | 333 000 | 131 |

What the rows say:

- **Streams exempt** recompresses the whole heap before every scan at
  P = 6: the result that made this branch count stream-passed pages in the
  first place. Not taken.
- **The window is right at long periods and wrong at short ones when it is
  the floor.** At P = 14 a page is compressed for most of each period;
  counting its fault made it wait twice as long, then four times, and from
  the third cycle on it was compressed in every other one. With the window the heap is
  compressed in every cycle: 65 MB less on average for 0.15 s more per scan.
  At P = 6 and a floor of 2 s a page is compressed for 2 s of 6, and a
  window of one floor takes that for paid.
- **A fixed 8 ticks** separates the two. It is what compressing and
  restoring a page costs that a stay has to pay for, and that does not grow
  with the floor. It is also the stay after which a page already counted as
  kept for its bucket (`kRcDecayColdTicks`), so a page is now kept or come
  back and never both. At the default floor of 10 s it is close to
  upstream's value.
- Scaling the count's decay with the count (upstream's
  `decayCompressedRecompressCount`) changed nothing measurable here beside
  the window (in order, P = 6: 3.77 s and 266 000 against 3.79 and 266 000).
  Not taken.

`bench_sqlite` (cool 25 s, serve 8 s) does not see the rule: every metric
within 1 % with the window at 0, 8 and the floor.

Not covered by a test: the window in `restoreUnit` (THP units need the idle
bitmap) and in the dry run's projected fault back.

The gate against the step before: level, except larson 144 -> 131 M ops/s and
malloc(64)+free 7.09 -> 7.29 ns, with no instruction changed in any function
of either path and no data symbol moved: the functions behind the fault
handler, which grew, are 1088 bytes further on (`xxmalloc`, `xxfree`,
`ThreadCache::refill`), the ones before it are where they were. With every
function of both builds on a cache line: larson 137.6 and 135.6, the pair
7.10 and 7.15 ns (13 interleaved runs). Placement, as in the section below.

**From here on the gate reads larson, 64 KiB churn and the malloc+free pair
in two layouts** (as built, and `-falign-functions=64`), and a difference
counts only if both show it. Which side of its two speeds the build that
ships lands on is not something a change to the compressor decides or a
measurement on this host predicts: a release is built by another compiler
on another machine.

## A window from a price (2026-12-16, upstream #194)

`SMASH_RETENTION=breakeven` replaces the fixed window above with one per
page: its bucket's break-even stay `c / (L * m)`, stamped on the page when
it is compressed. Upstream's study, simulator and live runs are in
[docs/ADAPTIVE_RETENTION.md](../docs/ADAPTIVE_RETENTION.md); they are of
upstream's library, whose fixed window is the cold floor. Upstream's
conclusion holds here too: the mode does not dominate, it moves a run along
the curve a longer fixed window moves it along, and what it adds is a dial
with a unit. What was measured on this branch:

256 MiB of 512-byte objects read in order every 14 s, 6 cycles, cold floor
2 s, soft-dirty tracking; a page is compressed for about 10 s of each
period. Two runs each, both shown where they differ:

| setting | window, ticks | scans s | compressions | RSS idle MB | compressor CPU s |
|---|---|---|---|---|---|
| mode off (8 ticks) | 8 | 4.45, 4.43 | 399 381 | 105 | 8.0, 7.9 |
| price 2 | 8.0 | 4.46, 4.42 | 399 381 | 105 | 8.7, 8.0 |
| price 0.5 (default) | 16.2 | 3.11, 3.05 | 266 355 | 173 | 5.7, 5.9 |
| price 0.1 | 81 | 3.05, 3.08 | 266 355 | 173 | 5.8, 5.6 |
| `SMASH_THRASH_WINDOW_TICKS=20` | 20 | 2.98, 3.05 | 266 200 | 171 | 6.3, 5.8 |

- With the window above the stay, every page backs off after its second
  cycle and is compressed in two cycles of three: 3.6 s less CPU (compressor
  and scans) for 68 MB more over 84 s, which is 5.6 GiB-seconds. The two
  runs cost the same at a price of 0.63 CPU-seconds per GiB-second, and the
  mode put a price of 0.5 on one side and 2 on the other: it chose as its
  own model says.
- **What a way back costs is counted per page restored, not per fault**
  (this branch's). Upstream divides the handler's time by its faults. Here
  a fault in a scan restores about ten pages (26 700 faults for 266 000
  compressions), so a page's way back read as 118 us, and the window at the
  default price was 67 ticks, at a price of 2 still 17: the dial did nothing
  on this workload. Divided by the pages the faults restored, prefetched
  ones included, it is 16 and 8.
- **The stamped window is also the stay after which a page is kept**
  (`keptAfter`; this branch's). A page counted as kept for its bucket, and
  its count decayed, at 8 ticks whatever its window: a page coming back at
  12 ticks of a 20-tick window was kept and come back both, and never waited
  longer than twice the floor (`test_retention_breakeven`, AGAIN).

**With the mode off** the full set against the commit before (7 runs):
every allocator path within 2 %, the cold set, the hot set and SQLite
identical. Two things the set found on the way:

- **Twelve members declared in the middle of `CompressorThread`** moved
  every later member by 96 bytes: larson 140.6 -> 136.4 M ops/s (11 runs)
  with no function of the allocator changed. At the end of the class, 146
  functions that differed from the library before came down to 43.
- **The page lock's slow path, inlined into the free path's page loop.**
  With the members at the end larson was still 137.9 against 141.0 (15
  runs; 139.0 on the tip before the merge). `SmashHeap::releaseHook` had
  two shapes over the merge's steps, one with `PageLockTable::lock` called
  and one with its spin and park inlined; which one the compiler chose
  went by the size of the rest of the library. `lock` is `noinline` now:
  140.6. 2 MiB churn was 9785 ns with it, 9822 without, 9665 on the commit
  before and 9785 on the tip before the merge in that run, and 9607, 9689
  and 9856 in the full set on the final library: no difference that
  survives a second run.

The full set on the final library (7 runs; the tip before the merge, the
commit before this step, this step): malloc(64)+free 7.16 / 7.08 / 7.06 ns,
64 KiB churn 32.9 / 33.3 / 33.2, 320 KiB churn 33.3 / 33.6 / 33.9, larson
141.3 / 139.5 / 139.0, threadtest 143.0 / 144.8 / 143.4, start and exit
4.97 / 4.96 / 5.00 ms, restore 7.74 / 7.67 / 7.61 us a page, the cold set
and SQLite identical.

## The page map's bound and larson (2026-12-12, upstream #155)

Upstream #155 makes `PageMap::get()` return null for an address at or above
2^48 (`addr >> kAddressBits`), three instructions. With nothing else changed
larson ran at 129 M ops/s against 139 (4 threads, 11 interleaved runs), and
at 131 against 139 with every function of both builds on a cache line
(`-falign-functions=64`); threadtest, the scalability run and the rest of
the gate were level. No data symbol had moved, the lean entries were the
same instructions at the same alignment: this is not the statics' case
below.

What had changed, by instruction count per function: `get()` 12 -> 15,
`drainRangeToSlabs` 359 -> 362 (it has the lookup inline), and
**`ThreadCache::refill` 1662 -> 1749 with no line of its source changed**.
`Slab::recommitEmptySpan` (139 instructions) had been inline at some of its
sites in the batch allocation and out of line at others; with `get()` three
instructions larger the compiler stopped keeping an out-of-line copy and
inlined it at all of them.

Variants, medians of 11-15 interleaved runs, several sessions each; the
previous step measured 131-139 in the layout that ships and 137-141 aligned:

| build | ships | aligned |
|---|---|---|
| bound in `get()`, nothing else | 126-129 | 130-131 |
| the same, drain's lookup without the bound | 132-135 | 130 |
| every lookup by smash's own code without the bound | 130-131 | 136 |
| bound everywhere, `recommitEmptySpan` `noinline` | 137-138 | 131-135 |
| the same, drain's lookup without the bound | 135-138 | 132 |
| recommit inline at the batch's first site, out of line at the two rare ones | 134 | 134 |

Taken: the bound in `get()` as upstream has it, `recommitEmptySpan` never
inlined (`refill` is 1420 instructions), and the drain's lookup without the
bound (`getNoBound` behind `getFast`: the last row but one). Gate against
the step before: larson 133.4 -> 137.8, 64 KiB churn 35.8 -> 35.3 ns, the
rest within 2 %.

The bound's own three instructions are not measurable; the drain is left
without them because of what the row above it did to another benchmark.
With the bound everywhere and the recommit out of line, larson was level
and **64 KiB churn ran at 38.3 ns against 35.5-36.2** (13 interleaved runs;
the gate's 7: 38.7 against 35.9). That is placement again: the same source
aligned measures 35.6, and with the drain's lookup unbounded 35.5. In the
slow build `freeFull` is the same instructions as in the fast one, at the
same offset in its cache line, and takes twice the samples, two fifths of
them on the thread-local load behind its prologue; the run executes 8 % fewer
instructions in the same cycles with the same branch misses. Both
`LargeAlloc` entries are on a line in every one of these builds, so their
alignment ("Large-block entries on a line") is not all of that benchmark's
two speeds.

**Not explained:** aligned, the step before runs at 140 and every variant
with the bound at 130-136, whichever functions differ, and no variant is
level in both layouts. The choice was made on the layout that ships: there
the builds whose refill has the recommit inline at every site ran at
126-135 and the ones that keep it out of line at 134-138. larson's 5 % by
code placement stands beside its 7 % by where statics land, and **the
variant taken is the one that landed well on both benchmarks, not one
shown to be faster by construction**: the next change to the library's code
can land either of them on its other speed.

What follows for measuring: **when a benchmark moves and the changed code is
not on its path, compare the instruction count of every function between the
two libraries** (a disassembly with addresses and padding stripped). An
inlining decision that flips in an untouched function shows up there and
nowhere in the diff.

## Where the per-page arrays are mapped, and 2 MiB churn (2026-12-12, upstream #153)

The page lock went from a byte and a `pthread_t` per page, two mappings of
n and 8n bytes, to one 32-bit word, one mapping of 4n. Everything in the
gate stayed level except `malloc(2 MiB)` + first byte + `free`: 9.27 ->
9.55 us as built and 9.26 -> 9.51 with every function on a cache line
(9 interleaved runs each), 9.34 -> 9.48 in the gate's own run.

The walk a 2 MiB free makes (`releaseCompressedPages`) takes no page lock
for a page that is ACTIVE, and the lock's code is not what changed its
time: with the locked path out of line in both libraries the two differ as
before (9.26 and 9.55). What did it is where the arrays mapped after the
lock table land. A library with the new word and, after it, two mappings
of n and 4n bytes that nothing ever touches (the address space the old
arrays took) measures as the old one: 9.32 against 9.34 and 9.63, and
again 9.33 / 9.40 / 9.53 and 9.30 / 9.36 / 9.64 in two more sessions.
Nine other placements, made with one untouched mapping of 1 to 33 333
pages after the lock table (6400, the same total, among them), all
measure as the new library, 9.47 to 9.80.

So the old placement was a fast one and the new one is what most
placements give; the mappings are not laid end to end (later ones fill
holes), so two paddings of the same total are not the same layout. Which
resource it is has not been found: `perf stat` slows this benchmark to
50 us and its counts vary more between runs than between libraries. The
host is a Zen 3, whose L1 predicts the way from a hash of the address's
bits 12-27, which would make the distance between two mappings matter;
that is a guess. Nothing was done about it: a padding that keeps the old
addresses pins one arena size on one CPU. **A difference of 3 % on this
benchmark between two builds whose per-page arrays are not mapped at the
same distances is not evidence about the code.**

The same thing at the next commit (arena spans in the flat table alone):
9.54 -> 9.81 us as built and 9.47 -> 9.70 aligned, for a change that makes
an arena block's `set()` do less. That commit no longer maps the 2 MiB
radix table the arena's first span used to bring; with an untouched
mapping of that size made at the same moment the library measures 9.50
against 9.59 before the commit and 9.74 without the mapping (11 runs).

## The page map's writes outside the arena (2026-12-12, upstream #153)

Upstream d4f9a3e keeps the spans of the contiguous arena in the flat table
alone: `set`, `setRange` and `get` test for the arena first and leave the
radix tree to everything else. Ported as written, 64 KiB churn (direct
mappings through the block cache: one `set` in `malloc`, one in `free`, one
`get`) went from 34.4 to 37.5 ns, in the layout that ships and with every
function on a cache line alike (9 interleaved runs each, no overlap).

By variants: with the writes as before and only `get` testing for the
arena, 35.2; with `set` forced inline, 39.1. What the test in front had
changed is `set`'s tail, `mirrorFlat`, which asks the region whether the
address has a page index outside the arena (a tracked external page) and
writes the flat table there too. That is a probe of the external-page hash,
made for every direct-mapped block and finding nothing unless
`SMASH_TRACK_EXTERNAL` has registered something. It was inline before; now
`set` was a function of its own that called `contains()` and then
`pageIndex()`, and `LargeAlloc::deallocate` called `set`.

The probe is now made only when something is tracked outside the arena
(`VmRegion::tracksOutsideArena`: one load), out of line, and `set` is
inline at its three sites in `LargeAlloc`: **33.3 ns** (34.5 before the
port, 9 runs, no overlap), so the probe had cost about a nanosecond per
operation all along. A getter without the second arena test for the heap's
own lookups, which test first themselves, measured as nothing (35.2
against 34.9) and was not kept.

## The slab's written counters on their own line; larson and where statics land (2026-12-10, upstream #110)

Upstream #110 pads `Slab::resident_empty_bytes_` and `slab_tick_`, which
every thread that retires or reuses an empty span writes, to a cache line
(an unrelated change there had put flags read on every allocation beside
them: larson -29 %, threadtest -39 % at 8 threads). This branch met the same
incident from the reader's side and moved the flags (`g_placement`); the
counters stayed plain statics, on a line with `VmRegion::numa_region_`, two
function-local values and their guards. They are one aligned struct now
(`SlabSharedCounters`, `Slab::shared_`).

Nothing on that line was read on a hot path, so nothing was gained: 10 runs
each, threadtest 144 -> 144 M ops/s at 4 threads and 268 -> 269 at 8,
malloc(64)+free 7.11 -> 7.07 ns, 64 KiB churn 34.5 -> 34.9, 2 MiB 9.62 ->
9.56 us.

**larson moved with it, and not because of it.** The padded build ran larson
at 129 M ops/s against 139 (4 threads; 245 against 263 at 8), with every
function at the same address and of the same size: the struct is 48 bytes
larger than the two counters, so the 25 statics behind it sit 32 or 48 bytes
further on. The same padded build with one unused 16-byte static added,
which the linker put behind the heap object and which moved another 140
statics by 16 bytes, ran at 140 and 262 again. So larson has two speeds by
where the library's statics land, about 7 % apart, as 64 KiB churn has by
where its code lands. Which pair of statics it is was not found: the
counters themselves are at the same address in all three builds, the miss,
store-forwarding and branch counters differ only in proportion to the
throughput, and no moved static is written on larson's path.

What follows for measuring: **a larson difference under 10 % between two
builds whose data layout differs says nothing until a second layout of each
agrees** (an unused `static char[16]` is enough to make one). The step-by-
step comparisons before this one compared larson between builds without
that control; the results that were acted on were larger (upstream's span
lengths: 15-25 %, in every variant).

## Churn of 1-4 MiB blocks from many threads (2026-12-14, upstream #177/#178)

Upstream's issue #177: each thread keeps 8 blocks of 1-4 MiB and, in a
loop, frees one, allocates another of a random size in that range, writes
it whole and reads a byte of every page. Upstream measured its large-only
mode 26-56 times slower than glibc there and fixed two things (#178): its
userfaultfd mode zero-filled a freed block with one failing ioctl per page,
and its cache of freed blocks, which there holds arena blocks up to 8 MiB,
had a fixed cap of 32 MiB that such a program overflows on nearly every
free (the cap now follows the live large bytes, `SMASH_LARGE_CACHE_FRAC`).
After it upstream is 3.4 times slower than glibc at 16 threads.

**Neither cause is here**: there is no userfaultfd zero-fill, and the block
cache holds direct mappings under `SMASH_LARGE_ALLOC_VM_THRESHOLD` only; a
freed arena block takes the release path. So nothing of #178 is taken, and
the workload was measured as it is (8 CPUs, 8 threads, 8 s, two rounds,
interleaved; iterations and peak RSS):

| | iterations | peak RSS | user / sys CPU |
| --- | --- | --- | --- |
| glibc | 72 194, 69 570 | 252, 253 MiB | 42 / 21 s |
| `SMASH_LARGE_ONLY=1` | 27 069, 26 854 | 448, 401 MiB | 7 / 55 s |
| the same, `SMASH_SUBARENAS=1` | 77 910, 75 937 | 337, 321 MiB | 61 / 2 s |
| the same, `SMASH_RUN_CACHE_MIB=64` (other rounds: default 27 195, 26 733; glibc 64 005, 63 574) | 26 757, 26 761 | 595, 567 MiB | 7 / 56 s |

Full mode is the same as large-only (33 932, 33 804 against 33 331, 33 683
in 10 s; these sizes are the arena's in both).

- **The default is 0.38 of glibc here, and nearly all of it is the
  kernel**: every free gives its block's frames back (one `madvise` per
  iteration, by count) and every allocation faults them in again, 640 pages
  for the average block. glibc keeps the memory: its mmap threshold has
  grown past these sizes after the first frees.
- **`SMASH_SUBARENAS=1` is this branch's answer and it is opt-in**: a block
  freed warm goes back to its sub-arena resident and the next allocation
  that fits takes it, whatever its size. 1.08 of glibc, at 1.3 times its
  peak RSS and less than the default's. Whether it should be the default
  is a trade nobody has measured across the benchmark set (resident memory
  up to `SMASH_DIRTY_MAX_MIB` per sub-arena for `SMASH_DIRTY_DECAY_MS`).
- **The run cache does nothing for this workload**: it hands a run back
  only to an allocation of the same page count, and the sizes are random.

**The block cache's cap, where it does apply** (direct mappings: the same
loop with blocks of 128 KiB to 1 MiB, 8 freed and then 8 allocated at a
time, full mode): glibc 216 176 and 214 456 iterations; the 32 MiB cap
550 768 and 507 800 at 61 MiB peak; `SMASH_LARGE_CACHE_MB=512` 496 784 and
507 792 at 84 MiB. At 8 threads a larger cap buys nothing. What 192
threads do to a fixed 32 MiB (upstream's case) cannot be measured on this
host; the cap stays fixed until it has been.

## The thread cache's fixed geometry (2026-12-16)

The comparison with upstream master (2350f09) had the branch behind on the
plain pair: malloc(64)+free 7.1 ns against 6.2, and linux-scalability, which
is that pair on four threads, 830 M ops/s against 1090. Both libraries take
the lean entries, and the instructions differ in one thing. Upstream's cache
is 16 lanes of 16 and the compiler knows it. The branch's cache was laid out
by the arena count, so `xxmalloc` and `xxfree` loaded four values from the
cache's header on every call: the stacks' base, the depth's shift, the lane
mask and the depth. In November that measured 1-5 % (above), on a pair of
11 ns; with the double-free switch and the out-of-line call gone the pair is
7 ns and the same loads are a fifth of it.

**Which of the four.** Scratch builds of e4501a5 with a subset of them
compiled in as constants (16 arenas, where the constants are what the
runtime values are; medians of 5-7 interleaved runs; `hb small_pair` and
`bench_alloc_speed --threads 4 --iterations 20000000 --bench scalability`):

| constants | malloc(64)+free, ns | linux-scalability, M ops/s |
|---|---|---|
| none (e4501a5) | 7.25 | 849 |
| shift | 7.21 | 839 |
| base | 7.04 | 913 |
| mask | 6.64 | 893 |
| mask, depth | 6.67 | 827 |
| shift, base | 6.79 | 1015 |
| mask, base | 6.37 | 1056 |
| mask, shift, base | 6.08 | 1174 |
| all four | 5.97 | 1226 |
| upstream master | 6.35 | 1077 |

No single load is the cost, and the gains do not add. A slot's address is on
the path from one call to the next (free stores the pointer into the slot
that the next malloc loads), and it was made of three loaded values; the
November attempt took one of them away (the base) and measured nothing.

**What the layout is now.** The count area is as long as `kMaxCacheLanes`
lanes need (16 KiB, of which a process touches 128 bytes a lane), so the
stacks start at a fixed offset; every stack has room for 16 pointers
whatever depth is in use; and the arena is the lane, with no mask (an arena
that reaches a thread cache has slabs, so its number is below
`getTotalArenas()`, which is the lane count; a build with `SMASH_CACHE_LANES`
still masks). The depth was still loaded, feeding only a branch, until it
became a constant too (below). Same build
recipe for all three libraries, medians of 5-7 interleaved runs:

| 16 arenas (this host) | e4501a5 | fixed geometry | upstream master |
|---|---|---|---|
| malloc(64)+free, ns | 7.26 | 5.93 | 6.36 |
| linux-scalability, 4 threads, M ops/s | 828 | 1244 | 1088 |
| threadtest, 4 threads | 144 | 146 | 128 |
| larson, 4 pairs | 141 | 144 | 141 |
| 100k small objects, random free order, ns | 37.8 | 37.2 | 33.5 |

**What it costs.** Address space: 16 KiB of counts and 8 KiB a lane, so 144
KiB a thread at 16 arenas (130 before), 528 at 64 (136) and 1040 at 128
(272), from the bootstrap arena (15 GiB at most). Memory: nothing at 16
arenas or fewer, where a stack was 16 pointers already. Where the depth is 8
or 4 a stack uses a half or a quarter of its 128 bytes, and the stacks a
thread uses are spread over up to four times the pages.

**Emulating a host of 128 CPUs.** A preload that answers
`sysconf(_SC_NPROCESSORS_ONLN)` with 128, so that the library takes the
shape it has there: 64 arenas, lanes of depth 4. The threads still run on
this host's 8 CPUs: this measures the layout, not 128 threads running at
once. Memory, with 128 threads that each allocate and free four blocks of S
sizes (16 B to 8 KiB) from N call sites and then wait (RSS per thread, KiB;
most of it is the blocks the caches hold, not the caches):

| call sites x sizes | e4501a5 | fixed geometry | depth 16 | upstream master |
|---|---|---|---|---|
| 8 x 8 | 169 | 244 | 325 | 202 |
| 32 x 21 | 3211 | 3594 | 4285 | 2126 |
| 64 x 21 | 5181 | 5569 | 6678 | 2428 |

So 75 to 390 KiB more a thread, the upper end being every lane in use (64
lanes, 6 KiB more each). Speed (medians of 5):

| emulated 128 CPUs | e4501a5 | fixed geometry | depth 16 | upstream master |
|---|---|---|---|---|
| malloc(64)+free, ns | 7.26 | 5.88 | 5.88 | 6.32 |
| 100k small objects, random free order, ns | 65.3 | 61.4 | 37.0 | 33.7 |
| linux-scalability, 4 threads | 842 | 1239 | 1243 | 1094 |
| linux-scalability, 8 threads | 1619 | 2263 | 2278 | 1955 |
| threadtest, 4 threads | 89 | 91 | 143 | 127 |
| threadtest, 8 threads | 110 | 133 | 169 | 146 |
| larson, 4 pairs | 63.5 | 64.8 | 142 | 139 |
| larson, 8 pairs | 109 | 119 | 263 | 258 |

The pair gains what it gains at 16 arenas. Everything that goes deeper than
four objects is where it was, at half of upstream's speed: that is the
depth, as the table at the top of this file has it, and upstream gets its
speed there from lanes that four arenas share (`test_thread_cache_lanes_64`
fails on its library).

**Depth 16 at every arena count** (measured here; taken on 2026-12-17,
after the comparison below). With room for 16
pointers in every stack, the depth at 64 arenas is one constant
(`-DSMASH_THREAD_CACHE_MAX=1024`; the "depth 16" columns). It is upstream's
speed or better with the lanes apart, `test_thread_cache_lanes_64` passes,
and so does `test_cooling_close` at 64 arenas (128 of 38208 churn
allocations on cooling pages, 122 at depth 4). What it costs is the budget:
up to 1024 pointers a class held by a thread instead of 256, which is the
"depth 16" column of the memory table, a third more than the fixed geometry
alone where a thread uses many call sites.

**The alternative without the memory**: the stacks packed as before, the
base at a fixed offset and no mask ("mask, base" above) reaches upstream's
speed and does not pass it.

### What the depth and the lanes do to compression at 64 arenas (2026-12-17)

Three libraries from one commit, `SMASH_NUM_ARENAS=64`: depth 4 (the
default there), depth 16 (`-DSMASH_THREAD_CACHE_MAX=1024`) and upstream's
shape, 16 lanes of 16 that four arenas share (`-DSMASH_CACHE_LANES=16`).
Three interleaved runs each; depth 4 at 16 arenas beside them.

**Programs** (SQLite, `bench_kv_store`, `bench_json`, `bench_leveldb`,
Redis with 1.5 M keys of 200 B and a hot 5 %): nothing. Peak, RSS after
cooling, RSS while serving, CPU time and fill time are the same to within
the spread of three runs for all three (RSS after cooling 62.0 / 62.2 /
62.1 MiB, 90.9 / 91.2 / 91.2, 130.6 / 130.6 / 130.2; Redis while serving
233 / 231 / 232). Each of them allocates through one function of its own
or from a few call sites and fills from one thread: a class has one or two
arenas, so there is nothing for lanes to mix and nothing for depth to
speed up.

**A workload made for placement**: 48 call sites of four sizes (64 to 512
B), half of them hot (every object written every 0.4 s) and half never
touched after the fill, allocated in turn, a quarter freed and allocated
again three times, 258 MiB in all, cold floor 2 s. RSS while serving, MiB
(peak 273; half the bytes are cold, so 150 is everything compressed):

| threads | depth 4 | depth 16 | shared lanes | depth 4, 16 arenas |
|---|---|---|---|---|
| 1 | 150 | 150 | 185 | 184 |
| 4, three link layouts | 178 / 193 / 194 | 158 / 166 / 165 | 194 / 190 / 167 | 200 / 191 / 172 |
| 16, two layouts | 221 / 222 | 180 / 181 | 200 / 202 | |

On one thread the lanes are the whole story: shared, 64 arenas place no
better than 16 do. With threads the depth decides, and depth 4 is the
worst of the three. The reason is the routing hash, which takes a
per-thread id besides the call site, the stack depth and the class
(`kThreadArenaHash`, on by default, to spread the slab locks): 4 threads
with 12 call sites of a class are 48 routes into 64 arenas, 16 threads
192. So an arena holds hot and cold routes of different threads, and what
keeps them on different pages is that a refill takes consecutive slots: 16
of them are one or two whole pages of 256- and 512-byte objects, 4 are
half a page. Pages holding hot and cold objects both, of 63 000, at 16
threads: 34 000 at depth 4, 12 700 at depth 16, 20 000 to 27 000 with
shared lanes (where one thread's own routes share a stack).

So for a host above 64 CPUs depth 4, the default until then, was the
slowest of the three and, with threads, the one that compressed least;
depth 16 is the fastest or level and compresses most, for the per-thread
memory in the table above. The workload is built so that temperature goes
by call site, which is the premise of call-site arenas and not a
measurement of how common it is; the threads ran on 8 CPUs.

**Taken (2026-12-17)**: a stack takes 16 pointers at every arena count
(`ThreadCache::kLaneDepth`), a compile-time constant, so the lean entries
load nothing from the cache's header to find or fill a stack. The budget
(`kThreadCacheMaxPerClass`) now only sizes the buffers a drain moves
pointers in; `-DSMASH_CACHE_DEPTH_SHIFT=N` builds a shallower stack for
measuring. The library before it (fixed geometry, depth by budget), the
new default and upstream master, medians of 5-7 interleaved runs:

| | before | depth 16 | upstream master |
|---|---|---|---|
| 16 arenas: malloc(64)+free, ns | 5.88 | 5.65 | 6.20 |
| 16 arenas: linux-scalability, 4 threads | 1250 | 1287 | 1100 |
| 16 arenas: threadtest / larson, 4 threads | 147 / 144 | 149 / 147 | 127 / 143 |
| 64 arenas: malloc(64)+free, ns | 5.85 | 5.70 | 6.27 |
| 64 arenas: 100k small objects, random free order, ns | 56.8 | 33.7 | 31.6 |
| 64 arenas: threadtest / larson, 4 threads | 91 / 66 | 149 / 146 | 128 / 140 |
| 64 arenas: the workload above, 16 threads, MiB | 222 | 180 | |
| 64 arenas: RSS a thread, 8 x 8 / 32 x 21 / 64 x 21, KiB | 245 / 3593 / 5568 | 322 / 4285 / 6679 | 202 / 2126 / 2428 |

At 16 arenas or fewer nothing changes but the constant (the depth was 16
there). Hosts of 17 to 64 CPUs (32 arenas) go from depth 8 to 16, and any
host with cold-arena feedback from its doubled arena count's depth to 16;
neither was measured separately. `test_cooling_close` at 64 arenas counts
128 of 38208 churn allocations on cooling pages at depth 16 (122 at depth
4; its limit is 1 %).

## The look at the hand-out (2026-12-20, upstream #201)

Once any page had been compressed, the lean `malloc` called a function
(`noteHeld`) that read the state of each page under the block it handed
out, to mark a block on a compressed page for the fault handler. The latch
(`g_any_page_compressed`) is false in every benchmark that ends before its
first compression, so the per-commit sweeps, which run each allocator
benchmark for about two seconds, never measured the call. Forced on (a
library with the latch set from the start), it cost the branch before the
port of upstream #201 a fifth of its allocator throughput: the second
column below. Every process that compresses anything had been paying it.

The port's first form (commit 9c39d67) added upstream's refill settle and
its scan of the thread caches on top of that call, with an atomic access
for every stack operation: the third and fourth columns. The fix as it is
now does everything at the hand-out, by one bit of the page's hold word
([defect-history.md](defect-history.md), "malloc handed out blocks the
kernel could not write"), and the thread cache is the text it was before
the port. `SMASH_ALLOC_SETTLE=2` switches the look on from the start of a
process; by default it comes on two ticks before the first cold floor.
Medians of 5 interleaved runs, 4 threads where threads are named:

| | before, look off | before, look on | port, look off | port, look on | now, look off | now, look on |
|---|---|---|---|---|---|---|
| malloc(64)+free, ns | 5.71 | 6.78 | 8.45 | 7.89 | 5.78 | 6.39 |
| 100k small objects, random free order, ns | 34.9 | 37.5 | 37.6 | 45.5 | 35.2 | 35.5 |
| threadtest, M ops/s | 145.5 | 120.5 | 140.1 | 87.1 | 145.2 | 122.4 |
| larson, M ops/s | 145.5 | 117.5 | 133.3 | 90.9 | 144.2 | 138.4 |
| linux-scalability, M ops/s | 1248 | 955 | 796 | 836 | 1259 | 1137 |

What made the look cheaper than the one it replaces:

- **A leaf, then inline.** The old `noteHeld` saved six registers for the
  mark it almost never made (some 45 instructions a call; 23 % of the
  profile of malloc(64)+free with the look on). As a leaf with the settle
  in a cold function behind a tail call: 8.11 -> 6.51 ns for the pair,
  linux-scalability 917 -> 1130 M ops/s. The lean `malloc` now loads the
  words of the block's first and last page itself and calls only for a
  block of more than two pages or a page not vouched for. Looking inline
  at blocks of one page only left larson at 120 M ops/s (its blocks, up to
  4 KiB, often lie on two pages); with the last page looked at inline
  as well, 138.
- **One load says everything.** The hold word carries the hold and the
  bit that vouches (`hold::kSettled`), so there is no second look at the
  page's state.

What is left with the look on is a load per page of the block, and
threadtest is the benchmark of that: its sizes are uniform up to 16 KiB, so
half its blocks are above 8 KiB and lie on three to five pages, each with a
word to look at (`noteHeld`'s loop; the old look walked the same pages).
threadtest by its largest size, look off / on: 2 KiB 246 / 240 M ops/s,
4 KiB 233 / 224, 8 KiB 201 / 183, 16 KiB 145 / 122. Cache misses per
operation do not change (0.80 / 0.78), L1 misses go from 2.60 to 2.84. Per
page, a settle (an atomic OR, a store into the page, a compare-and-swap) is
paid once every two ticks while blocks are handed out on the page.

Applications see none of it, in either form: `bench_sqlite`, the cold and
hot benchmarks and the key-value run are within their spread for the
branch before the port, the port and the fix (3 interleaved runs:
`bench_sqlite` RSS after cooling 61.3 / 61.3 / 61.2 MB, 61.5 with the look
on from the start, reduction 68.3 % in all four; the key-value run 109 100
/ 106 600 / 108 400 operations/s, 107 000 with the look on from the
start).

**Measure an allocator change twice: as built, and with
`SMASH_ALLOC_SETTLE=2`.** The second is the state of every process older
than its cold floor.

## smash's own map calls are one out-of-line function (2026-12-22)

`mapSyscall()` (`src/util/raw_syscall.h`) makes smash's own `mmap`, `munmap`,
`madvise`, `mprotect` and `mremap`. As first written (e769d36) it put the system
call instruction into its callers, `LargeAlloc::deallocate` among them, whose
usual path (the block cache) makes no system call. Since 5fc2f95 it is a call.
Medians of 7 to 9 interleaved runs, one build per row, ns per malloc+free:

| | 64 KiB | 320 KiB |
|---|---|---|
| before (`syscall()`, a call) | 35.4 | 35.3 |
| instruction inlined | 36.5 | 37.8 |
| one function, `noinline, cold` | 36.9 | 39.6 |
| one function, `noinline` (kept) | 35.1 | 35.2 |

**That table does not show what the inlined instruction costs.** 5fc2f95's
message takes it so; the sweep over the commits (medians of 3 to 6 runs) says
otherwise:

| build | instruction | 64 KiB | 320 KiB |
|---|---|---|---|
| 20c310e | a call | 34.7 | 35.1 |
| e769d36 | inlined | 41.3 | 37.6 |
| 60094e2 | inlined | 34.9 | 35.3 |
| 50d14fe | inlined | 36.5 | 37.6 |
| fb51802 | inlined | 36.5 | 37.4 |
| 5fc2f95 | a call | 35.0 | 35.3 |

In the four builds with the instruction inlined, the functions such a block
passes through (`xxmalloc`, `xxfree`, `mallocFull`, `freeFull`,
`LargeAlloc::allocate` and `deallocate`) have the same sequence of instructions
and differ in address; each starts on a cache line in every build. The changes
between those builds were reproduced against the parent, nine interleaved runs
each (e769d36 to 60094e2, 64 KiB 41.0 -> 34.8 and 320 KiB 37.2 -> 35.0; 60094e2
to 50d14fe, 320 KiB 34.9 -> 36.8). So up to 6 ns here is where the linker put
the code, and 60094e2, with the instruction inlined, is as fast as the builds
on either side of the ports. What about the addresses matters was not found,
and whether the instruction costs anything besides was not separated. The
function stays out of line: the tip is level with 20c310e that way.

2 MiB churn, `calloc(4 MiB)`, threadtest, larson and linux-scalability were
level throughout.

## Where a large block starts (2026-12-28)

A compressible block is a run of whole pages and its pointer the start of the
run, so every large array of a program has the same low 12 address bits at the
same index. OpenFOAM's rotorDisk (`simpleFoam`, 10 iterations, one process, a
4-CPU VM on a Zen 3 host) lost 6 to 8 % to glibc with huge pages with the
compressor switched off. A sampling profile put about half of that into one
loop, `lduMatrix::residual` (+49 %), most of the rest into two gradient loops
and next to nothing into smash. `SMASH_LARGE_STAGGER=1` starts the blocks at 15
different offsets (`SmashHeap::allocateLarge`,
[allocation-paths.md](allocation-paths.md)). Compressor off, two rounds in
opposite order, time against glibc with `glibc.malloc.hugetlb=1`:

| | wall | against glibc | mean RSS |
|---|---|---|---|
| glibc, huge pages | 45.0 s | | 1647 MiB |
| smash | 48.3 s | +8.0, +6.4 % | 1528 |
| smash, `SMASH_LARGE_STAGGER=1` | 45.5 s | +1.7, +0.5 % | 1533 |

smash with `SMASH_SUBARENAS=1 SMASH_THP=1 SMASH_DIRTY_MAX_MIB=1024`. The
residuals of all six runs are identical.

**Why the offset matters is not established.** The likely reason is a load held
up by an earlier store whose address has the same low 12 bits. But glibc with
every block of 1 MiB or more forced onto a page boundary lost only 1.4 % (one
run), so equal offsets alone do not explain it; what else differs (which
physical pages, the distance between the blocks) was not separated. A first
try with that library showed no effect at all, because it did not cover the
aligned `operator new[]` OpenFOAM's fields come from: count what an interposer
catches before believing its result.

The gain is for loops over several arrays. With the compressor on, the rest of
the cost (faults, compression, memory handed back and taken again) is as it was.

## Large-only mode's small blocks (2026-12-28)

In large-only mode a small block took smash's full path on the way to the
system allocator, both ways. `SMASH_LARGE_ONLY_DIRECT=1` shortens it
([allocation-paths.md](allocation-paths.md)). One thread, 4096 live blocks of 16
to 143 bytes, a random one freed and allocated again, two runs each (Zen 3):

| | ns per `free` + `malloc` |
|---|---|
| glibc | 12.4, 12.1 |
| large-only | 25.8, 26.0 |
| large-only, `SMASH_LARGE_ONLY_DIRECT=1` | 16.4, 16.4 |
| full mode, for comparison (before the change 8.8, 9.0) | 9.0, 9.1 |

OpenFOAM's `snappyHexMesh` on the motorBike case, which allocates many small
lists; compressor off, two rounds in opposite order, on the VM of the section
above:

| | wall | against glibc |
|---|---|---|
| glibc, huge pages | 114.3 s | |
| large-only | 118.3 s | +3.3, +3.7 % |
| large-only, `SMASH_LARGE_ONLY_DIRECT=1` | 115.5 s | +0.5, +1.5 % |

All six runs print the same mesh and quality figures. What is left above glibc
is the way through the preloaded entries and the look at the page map.

## Freed memory back in whole huge pages (2026-12-28)

`SMASH_PURGE_UNIT_KIB=2048` ([design-subarenas.md](design-subarenas.md), "Whole
units") against a purge of every aged page. OpenFOAM as in the sections above,
compressor on (soft-dirty, 10 s), one sub-arena, a decay of 50 ms, staggered
blocks; the mesher in large-only mode with the direct path. Two rounds in
opposite order, against glibc with huge pages; the host was not quiet (glibc's
own two runs are 9 to 11 % apart), so read the pairs:

| | wall against glibc | mean RSS | page faults | in huge pages |
|---|---|---|---|---|
| rotorDisk, every page | +14.2, +21.2 % | -23 % | 2.54 M | 521 MiB |
| rotorDisk, units of 2 MiB | +6.8, +11.9 % | -20 % | 0.54 M | 684 MiB |
| `snappyHexMesh`, every page | +17.4, +28.6 % | -22 % | 6.10 M | 199 MiB |
| `snappyHexMesh`, units of 2 MiB | +5.2, +8.2 % | -18 % | 0.54 M | 368 MiB |

All sixteen runs of the round give glibc's residuals or mesh. About 3 points of
memory pay for 8 to 16 points of time.

**Filling a new block in one call does not help on top of it.** A prototype gave
each new block its memory with one `madvise(MADV_POPULATE_WRITE)`: rotorDisk, six
interleaved pairs, 48.5 -> 49.3 s (slower in all six, +0.7 to +2.3 %), mean RSS
1315 and 1313 MiB, 0.57 and 0.54 M faults. It was not kept.
