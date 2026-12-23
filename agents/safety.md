# Deployment safety: kill switch, watchdog, refault budget

From upstream #120. The interface (API, variables, status fields) is
upstream's; the implementation inside the compressor is this branch's, and
the refault budget's rule is different. "Differences from upstream" below
lists what and why.

Code: `src/compress/safety.h` (request mailbox, signal parsing, latency
histogram, `HealthMonitor`: watchdog and budget controller), the kill switch
block in `src/compress/compressor_thread.h` (`killSwitchTick`, `makeInert`,
`drainCompressedLocked`, `sweepProtectedActive`, `healthTick`), the API in
`src/smash_heap.h` (`killSwitchDisable`, `killSwitchEnable`) and
`src/smash_heap.cpp` (`smash_disable`, `smash_enable`, `smash_safety_status`;
declared in `include/smash/smash.h`).

## Overview (moved from CLAUDE.md, 2026-12-23)

From upstream #120 (interface and `safety.h`); the code in the compressor and the budget's rule are this branch's. Details and the list of differences: [agents/safety.md](safety.md).

- **Triggers** (`smash_disable()`/`smash_enable()`, `SMASH_DISABLE_SIGNAL`/`SMASH_ENABLE_SIGNAL`, `SMASH_CONTROL_FILE`, the watchdog, `SMASH_START_DISABLED=1`) post to one mailbox, `safety::g_request`. **Only the coordinator acts on it, at the top of `tick()`** (`killSwitchTick`), so never while a worker is in a phase; its sleep ends when a request is posted, and a tick in flight ends early (`tickAbortRequested`).
- **Off means inert**: no phase runs, and `makeInert()` leaves no page COMPRESSED, COMPRESSED_SHADOW or ACTIVE_MONITORING and no live page of the arena without read and write permission (`sweepProtectedActive` reads the kernel's map, because a page's state is not proof of its protection). The drain unprotects what it turns ACTIVE itself (a shadow page may be `PROT_READ`: the reclaim phase arms runs ahead of its compare); the sweep sees the arena only, not external pages. The allocator's per-tick housekeeping and the store trim go on. A new path that protects, drops or compresses a page must not run while `ks_disabled_` is set.
- **The drain never waits for a page lock** (`drainLock`); what it could not take it comes back for, 10 ms later. **A restore by the drain is not an access**: no fault count, no back-off, no migration window. It resets every live page's idle count, read-check arm and placement tag, which is why the switch goes on again only from the inert state (`test_kill_switch_*`).
- **Watchdog** (`SMASH_WATCHDOG_FAULT_RATE`, `_P99_US`, `_DECOMP_FAIL`; all off by default) reads the counters the stats line keeps (`pc_.f_compressed`, `FaultTimer`), never a second count. Every restore's decompression goes through `noteDecompressed`; a new restore path must too.
- **Refault budget** (`SMASH_MAX_FAULT_RATE=N`): multiplies the cold floor, at most 254 ticks. **It decides once per page cycle (the floor plus 4 ticks) on the average rate.** Upstream's decides each tick, raises the floor on a burst and lowers it on the quiet ticks before the next, and so holds 342 faults/s whether the budget is 50, 200 or 800, which is the storm's rate with no budget; this branch's holds 46 at 50 and 118–182 at 200 (`test_slo_controller`, `test_safety`).

## Kill switch

**Off and inert.** No phase runs: no idle counting, no arming, no
compression, no reclaim, no deferred-madvise sweep, no tracker scan. Every
page is plain memory: none COMPRESSED, COMPRESSED_SHADOW or
ACTIVE_MONITORING, none of the arena's live pages `PROT_NONE` or `PROT_READ`.
The allocator runs as before, with its per-tick housekeeping (the large-block
cache, the empty-span purge). The fault handler stays installed; with nothing
protected it is never entered. The stores are trimmed, so the memory of the
drained blobs goes back to the OS.

**Triggers.** All post to one mailbox (`safety::g_request`; the last writer
wins):

| Trigger | Off | On |
|---|---|---|
| C API | `smash_disable()`: returns 0 once inert, 1 if the drain is still going after 30 s (it goes on), -1 with no compressor | `smash_enable()` |
| Signal (opt-in) | `SMASH_DISABLE_SIGNAL=SIGUSR1` (name or number; `SIGRTMIN+n` on Linux) | `SMASH_ENABLE_SIGNAL=...` |
| Control file (opt-in) | `SMASH_CONTROL_FILE=path` whose first word is `disable` / `off` / `0` | `enable` / `on` / `1` |
| Watchdog | by itself, see below | never |
| Startup | `SMASH_START_DISABLED=1` | by any trigger above |

No signal is taken unless its variable names one. A signal is `SIGUSR1`,
`SIGUSR2`, `SIGHUP`, `SIGWINCH`, `SIGRTMIN+n`, `SIGRTMAX-n` (with or without
`SIG`) or a number. Refused, with a `[smash WARN]` line saying why: anything
else, SEGV/BUS/ILL/FPE/ABRT/KILL/STOP, the stats signal when that is on, and
the enable signal when it is the disable signal (which then switches off
only). The handlers are claimed again each tick, like the stats signal's. The control file is read once a tick and acts on a
*change* of its first word: a file left saying `enable` does not undo a
watchdog trip.

**How a request is carried out.**

- Only the coordinator acts on a request, at the top of `tick()`
  (`killSwitchTick`), so between ticks: no worker is in a phase. Its sleep
  ends as soon as a request is posted, and a tick in flight ends early
  (`tickAbortRequested`, polled where the phases already poll for a fork).
  Eight `smash_disable()` calls placed at different points of the tick took
  9 to 11 ms at the slowest (`test_kill_switch_api`; the coordinator sleeps
  in 10 ms steps); waiting for the next tick would be up to a second. The
  drain of 8474 compressed pages took 27 to 60 ms.
- `makeInert()` walks the live bitmap, one page at a time under the page's
  lock. COMPRESSED: decompressed in place the way the fault handler does it
  (`drainCompressedLocked`: `restoreNearCap` / `restorePageContents` /
  `restoreWholeVma`), blob released. COMPRESSED_SHADOW: the frame is mapped
  and is the truth (it may have been written since the blob was made), so the
  blob is dropped and nothing is restored; the page is made writable, since
  the reclaim phase arms a run of shadow pages `PROT_READ` ahead of its
  compare and a tick the request cut short leaves the ones it did not reach
  that way. ACTIVE_MONITORING (watched
  `PROT_READ`, or armed `PROT_NONE` by the read check): made writable. A unit
  compressed whole (`SMASH_THP_UNIT`) comes back whole (`restoreUnit`).
- **The drain never waits for a page lock** (`drainLock`: 64 tries). A lock's
  holder is a fault handler or a free, for microseconds, but it may also be
  what a fork is waiting behind. A page that was busy, or that could not be
  made accessible (the VMA cap), is left for the next pass, and passes are
  10 ms apart for the first hundred and a tick apart after that.
- **A restore by the switch is not an access.** It counts no fault, starts no
  back-off (`recompress_count_`), opens no migration window and learns no
  NUMA node for the page.
- Every live page's idle count and read-check arm are reset by the walk.
  While the switch is off nothing counts idle time, so the count would be
  stale when the switch goes on again: left standing, enabling compresses
  everything that was idle before at once, and a page armed before would be
  taken for one that stayed unread. `SMASH_AGE_ORDER=3|4` read a per-page
  cold tag that Phase 1 keeps; the walk clears it, or the placement policies
  would treat pages as cooling for as long as the switch is off.
- Once the walk has left nothing, `sweepProtectedActive()` reads the kernel's
  map of the arena (`/proc/self/maps`; `mach_vm_region` on macOS) and makes
  every ACTIVE page writable that is not. A page's state is not proof of its
  protection: a batched `mprotect` can land on a page a fault has just
  restored. The map is read 256 ranges at a time and again from where the last batch ended,
  for as long as there are more (freed ranges stay `PROT_NONE` until they are
  handed out again, so an arena can have many).
- `smash_enable()` during a drain takes effect when the drain is through:
  the switch goes on from the inert state only, where every page has been
  reset.
- An early wake of the coordinator (a request, a drain with pages left) is
  not a tick: the nominal clock, the samples and the allocator's housekeeping
  keep their one-second pace.

One line per transition goes to stderr (`[smash] kill switch: ...`).

**What stays in the kernel.** Soft-dirty and async userfaultfd write
protection are the kernel's own bookkeeping: the first write to a page whose
bit was cleared takes a minor fault that the kernel resolves by itself, never
a signal and never smash's handler. Nothing is undone for them, and nothing
new is cleared once the phases have stopped. `idle` and `yt` tracking protect
nothing.

**Observe mode** (`SMASH_MODE=observe`) changes no page; there the switch
only stops the phases.

## Watchdog

Evaluated once a tick (`healthTick`), only while the switch is on. A trip
writes one line with the reason and turns the switch off as above.

| Variable | Default | Trips when |
|---|---|---|
| `SMASH_WATCHDOG_FAULT_RATE=N` | off | faults that restored a compressed page, per second, averaged over the last `SMASH_WATCHDOG_WINDOW` ticks, exceed N |
| `SMASH_WATCHDOG_P99_US=N` | off | the fault handler's p99 exceeds N µs on `WINDOW` consecutive ticks that had at least `SMASH_WATCHDOG_MIN_SAMPLES` (20) timed faults; ticks with fewer count neither way |
| `SMASH_WATCHDOG_DECOMP_FAIL=N` | off | N decompressions returned anything but a whole page (data loss) |
| `SMASH_WATCHDOG_WINDOW=N` | 5 | the window, in ticks (1..120) |

The fault count is the one the stats line and the exit report use
(`pc_.f_compressed`), and the time is the one `FaultTimer` already takes on
every fault: with `SMASH_WATCHDOG_P99_US` set it is also recorded into a
histogram with four buckets per power of two, whose p99 is the upper edge of
the bucket (at most 25 % over, so the watchdog errs towards tripping).
Decompressions are checked at every restore: the fault, its prefetch,
`restoreRange`, a unit's restore, and the drain. A fork child's counts start
at 0 and its watchdog with them.

A fault restores more than its page along a scan (eight more ahead of it with
the default prefetch policy; four more on every fault with
`SMASH_PREFETCH=fixed`), so the rate
is faults, not pages. The storm tests run the fixed policy: their storm is a
read in order, and under the default it is a ninth of the faults.

**The read check changes what a storm looks like here.** With it (the
default), a page that is read is not compressed, so reads alone do not make
the fault rate rise: the storm tests switch it off (`SMASH_READ_CHECK=0`).
What still refaults by default is a page written at intervals longer than
the cold timeout, or read at such intervals.

## Refault budget

`SMASH_MAX_FAULT_RATE=N`: faults per second smash may cause by compressing.
The controller scales the cold floor (`coldFloorLive`: the floor after
`SMASH_ADAPTIVE_COLD`, times a multiplier of 1 to 255, at most 254 ticks,
since 255 is the idle count's last value and compresses nothing). It never
turns the switch off; the watchdog is the backstop.

**One decision per period, on the rate averaged over the period**, and a
period is the floor in force plus four ticks: the time a page takes to go
round once (idle for the floor, compressed, reclaimed, restored).

- Over the budget: the multiplier grows by the factor the rate is over, and
  by a quarter at least.
- Under half of it: the multiplier halves. Halving the floor at most doubles
  the rate, so the step down stays within the budget.
- Between: no change.

Upstream decides each tick on that tick's rate: double when over, an eighth
less when under half. Refaults come in bursts with quiet ticks between them,
as many as the floor is long, so that rule raises the floor on the burst and
lowers it on the quiet ticks, and the floor settles where the two cancel
whatever the budget is. Measured with `storm_test` (16 MiB read every
150 ms, 4 KiB pages, large-only mode, `SMASH_RECOMPRESS_BACKOFF=0
SMASH_READ_CHECK=0`), faults per second once the controller has settled:

| Budget | Upstream's rule | This branch |
|---|---|---|
| none | | 318–365 |
| 50 | 342 | 46 (floor 26 ticks) |
| 200 | 341 | 118–182 (floor 4, then 7) |
| 800 | 342 | 319–364 (floor 1: the storm is within the budget) |

Upstream's column is one 4 s window late in the storm; this branch's is
every 30 s window of a 5 minute storm after the first. Upstream's rule gave
the unbudgeted rate at all three budgets: the value was inert, and so was the
variable.

`smash_hint_cold` and `smash_hint_hot` do nothing while the switch is off,
and the drain clears the hints not yet applied: a cold one left standing
would compress its page two ticks after the switch goes on again. A hot
hint restores a page the way the drain does (`drainCompressedLocked`), on
the caller's thread and while the phases run: the page's lock is what it
needs, as a fault does.

## Status

`smash_safety_status()` (`struct SmashSafetyStatus`): disabled, inert,
compressed and reclaimed pages (from the live bitmap), faults served, faults
that restored a compressed page, decompression failures, watchdog trips, the
cold floor in force, the controller's multiplier, the last tick's fault rate
and p99, and the reason for the last disable.

The stats line (`SMASH_STATS_SIGNAL=1`) has a line of its own for them:
`[smash safety] disabled= inert= trips= cold_floor= slo_x256= fault_rate=
fault_p99_us= faults= decomp_fail=`. Upstream appends the fields to the first
line.

## Differences from upstream

| | Upstream | This branch | Why |
|---|---|---|---|
| Budget controller | each tick, on the tick's rate | once per page cycle, on the average | the budget's value had no effect (table above) |
| Floor at the cap | 255 ticks | 254 | at 255 nothing is compressed (`SMASH_COLD_TIMEOUT_SEC`'s clamp) |
| Fault counts and times | counted and timed again for the watchdog | the counters and the timer the stats line has | one count of each event |
| Walks | every committed page | the live bitmap | a tick reads nothing proportional to the high-water mark |
| A page the drain could not take | retried at the next tick | the next pass is 10 ms later (a tick after a hundred passes) | a busy lock is free again within microseconds |
| Idle counts | reset over every committed page when the switch goes on | reset by the drain, with the read-check arms and the placement tags | arms and tags exist only here; the tags are read while the switch is off |
| `smash_enable()` during a drain | on at once | on when the drain is through | the drain is what resets the pages |
| A unit compressed whole (`SMASH_THP_UNIT`, only here) | | restored whole and quietly: no back-off, no migration window, no node hint | the page was not used |
| While off | the phases stop | the allocator's per-tick housekeeping still runs | here it hangs off the tick, and it frees memory whatever the compressor does |
| Protection sweep | first 256 non-RW ranges | all of them | freed ranges are `PROT_NONE`: 256 is a small arena |
| A signal that is refused | ignored silently | a warning on stderr | whoever named it counts on it in an emergency |
| userfaultfd write protect | cleared over the arena | nothing to clear | async mode here: the kernel resolves it without a fault to userspace |
| fork fixes (#61) | in this change | already here in another form | below |

## Fork

Upstream's change also fixes three fork hazards. Each was already closed on
this branch, differently:

- The child's atfork handler drained pending decommits while the forking
  thread still held every allocator lock (alloc8 releases them in its own
  child handler, which runs later). Here the child's handler first
  re-initialises every lock of the fork lock set (`forkChild`:
  `fork_locks_.resetAll()`) and drains after that.
- The compress stores' shard locks were not held across a fork. Here they are
  in the fork lock set (`CompressorThread::forkLocks`).
- A long tick outlived the prepare handler's wait. Here the phases stop at
  chunk boundaries for a fork, and page locks, which a fork never waits for,
  are reset in the child (`PageLockTable::resetForFork`).

`test_fork_stress` came with the change and passes here; see the tests table
for what it does and does not discriminate.

## Tests

See [tests.md](tests.md), "Deployment safety", for each test, the mutants it
was verified against and what is not covered.

## ThreadSanitizer

The direct-linked unit tests can be run under `-fsanitize=thread`; the
preloaded tests cannot (a ThreadSanitizer libsmash cannot be preloaded: its
runtime and an interposed `malloc` do not mix). How, here (gcc 13):

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_C_FLAGS=-fsanitize=thread -DCMAKE_CXX_FLAGS=-fsanitize=thread \
      -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread \
      -DCMAKE_SHARED_LINKER_FLAGS=-fsanitize=thread
cmake --build build-tsan -j
cd build-tsan && TSAN_OPTIONS=second_deadlock_stack=1:log_path=/tmp/tsan \
  setarch -R ctest -FA '.*' -R '^(test_size_classes|test_bootstrap|...)$'
```

- **`-FA '.*'`**: every ctest of this branch requires the
  `test_libsmash_loads` fixture, which fails in this build, and without the
  option `ctest -R` runs nothing.
- **Through ctest, not the bare binaries.** Several of these tests need the
  environment their registration sets (`test_compression`:
  `SMASH_SOFTDIRTY=0` and a cold-ticks override). Run bare they fail with no
  report, their pages never compressed: the first triage here (2026-12-10)
  recorded exactly that as an open question, and it was the harness.
- `setarch -R`, or `vm.mmap_rnd_bits=28` as upstream's CI sets it: the
  sanitizer's shadow layout does not fit the default 32 bits on a 6.8 kernel.
- The set (26 registrations): `test_size_classes`, `test_bootstrap`,
  `test_span`, `test_slab`, `test_vm_region`, `test_spill_store`,
  `test_integration`, `test_compression`, `test_compression_ratio`,
  `test_dictionary`, `test_prefetch`, `test_profile_*` except
  `test_profile_latency_idle` (preloaded), `test_safety`, `test_contention`,
  `test_stop_no_drain`, `test_start_stop_race`, `test_cgroup_monitor`,
  `test_page_run_map`,
  `test_spinlock_park`, `test_worker_scaling`.

**Before the fixes of 2026-12-11: 11 reports in 4 tests** (one run; the other
21 clean). After them: none, in 6 runs of the set. What they were:

| Report (the two sites) | Tests | What it was | Fix |
|---|---|---|---|
| `stableCallsiteHash` against `stableCallsiteHashSlow`, 2 | `test_contention` | The shared call-site hash cache wrote hash, then key, as plain stores. Two threads missing on one slot could leave the key of one call site with the hash of the other, and that call site then allocated from the other's arena for good. A real defect: placement, not memory safety | A sequence word per entry (seqlock), from upstream #131 |
| `armExitWatch` against itself and against `armThreadCacheReclaim`, 3 | `test_contention`, `test_integration` | `s_self_ = this`, a plain static that every starting thread stores. Always the same value in a process with one heap | An atomic, stored only when it differs (this branch's code) |
| `SmashHeap()` against the smash-thread hook it installs, 2 | `test_contention`, `test_integration` | `smash_thread_self_`, a plain static, written by a constructor while a smash thread of an earlier heap reads it | An atomic (this branch's code) |
| `CompressorThread()` against `helperEntry`, 4 | `test_compression`, `test_prefetch` | **Helper threads that outlived their compressor.** A tick created helper threads up to the worker count it wanted (`adaptWorkerCount`), also in a compressor that is only ticked by hand (`compressTick()` without `start()`, as these tests do), where no phase is ever handed to one. `stop()` returns at once for a compressor that was never started, so nothing ended them: each stayed parked on a word inside the object after the test function had returned, and the next `CompressorThread` built at that stack address shared its words with them. In a run that calls `start()` the loop never ran (every helper exists from `start()`), unless `start()` had failed to create some, and then it created threads mid-tick, which is what `start()` creates them all to avoid | `adaptWorkerCount` creates nothing; the count is capped at the threads `start()` made |

Also from upstream #131: the pre-tick callback gets its heap as a context
pointer and `SMASH_DEBUG` is a member (`tick_self_`, `s_debug_enabled_` were
statics, which a second heap in one process rewrote under the first one's
coordinator: 4 reports upstream, none seen here), and `test_stop_no_drain` joins the
coordinator on its failure path before the object is freed.

**Not taken from #131: the dispatch word.** Upstream's helpers read
`active_workers_` and `current_phase_` to decide whether a wake-up was for
them, and one that woke late could run a phase outside any dispatch. Here a
helper parks on its own word (`helper_go_[i]`), `dispatch()` bumps the words
of the active helpers only, and the phase is written before that release
store and read after the helper's acquire load of its word. There is no
shared count for a helper to misread; `test_stop_no_drain`, where upstream
saw the report 3 times in 3, is clean here before and after.

A sanitizer sees only the interleavings the tests produce. Each row above was
seen before its fix and not after, with the same build flags. Three fixes
were also reverted alone, 3 runs of their tests each: the cache's plain
stores, 21 reports; `s_self_` stored by every thread, 9; a tick that creates
helper threads, 14; and none again with all fixes in. `smash_thread_self_`
was not reverted alone.

### Under load: the per-page arrays

One run of the set at a time showed none of what upstream's list starts with.
**Sixteen `test_contention` at once on 8 CPUs did: 347 reports in 48 runs**,
every run failing, after the fixes above. Run it that way (and the set with
`ctest -j8`) before calling a build clean.

| Report | Count | What it was | Fix |
|---|---|---|---|
| `releaseCompressedPages` / `releasePageLocked` (a free, on the application's thread) against `phase1Range`, `decayRecompressCount` and the phases' reads | 307 | The per-page records (`cold_count_`, `recompress_count_`, `settle_ticks_`, `compress_fail_count_` in these runs) are plain bytes that a free clears while a compressor thread counts in them, neither under the page's lock. By design: a lost or stale count hastens or delays one decision, and what is decided rests on the state CAS and the page lock. As plain bytes it is still a data race | `Relaxed<T>` (`src/util/relaxed.h`, from upstream #131): the same storage, every load and store a relaxed atomic one, an increment still a load and a store |
| `recomputeMarginalEfficiency` against itself | 35 | Its scratch buffer was a function-local static, so the test's compressor and the process's own shared it, each coordinator writing its buckets. Not in upstream's list | A member (`eff_aggs_`) |
| `Span::deallocate` against `zeroFreeSlots` | 5 | A span's free bitmap is written under the slab lock and read by the compressor without it (a slot that changes hands meanwhile is zeroed in the blob or not, and either is right for memory nobody has written since). Not in upstream's list | `__atomic` stores in `takeSlot` and `deallocate`, an `__atomic` load in `zeroFreeSlots` |

What is converted: `cold_count_`, `restore_mark_`, `migrate_count_`,
`probed_`, `page_tier_`, `page_node_`, `blob_node_`, `recompress_count_`,
`settle_ticks_`, `page_bucket_`, `compress_fail_count_`, `rearm_exp_`,
`rearm_wait_`, `group_unwatched_`, `own_read_`, `write_clean_streak_`,
`shadow_tick_`, `read_armed_`, and a slab's and a span's `cold_counts`:
upstream's list, plus every array of this branch that the release path
clears. `fill_mark_` and `hint_cold_` already went through the `__atomic`
builtins at every use but one read each, which do now. Arrays that only the coordinator or a
range's one worker touches (`arm_cc_`, `probe_level_`, `probe_skip_`, the idle
tracker's buffers, the observe-mode tables) stay plain.

**A cell is not copyable here** (upstream's is trivial). Passed to a variadic
function, `safe_snprintf("%u", count_[i])`, a trivial cell goes through the
`...` as a struct, and only `printf` itself is checked by the compiler. With
the copies deleted that is a compile error, and so is a `memset` of an
array without a warning; the one there was is `relaxedFill` now
(`Slab::resetColdCounts`, a byte per page of one span).

After these: 0 reports in 48 loaded runs of `test_contention` and in 4 rounds
of the set at `ctest -j8`. Reverted alone, 48 loaded runs each: cells that
load and store plainly, 338 reports; the static buffer, 13. **The bitmap's
report did not come back** with either side reverted alone, 128 runs each:
it was seen only among the 347, where printing a report stalls a thread for
long enough to open the window. That fix stands on reading the code, not on
a reproduction.

### Under load: stop() during start()

The same loaded run with `halt_on_error=1`, as CI runs it, failed 4 times
in 20, in `test_integration` after 0.2 s: not a race report but the
sanitizer's own check in `pthread_join`, a handle it has no thread for.
`stop()`, from `exit()`'s handlers, was joining a coordinator that a
`start()` still under way on another thread had not created yet
([defect-history.md](defect-history.md), "stop() during start()";
`test_start_stop_race`). After the fix: 25 rounds of the set at `ctest -j8`
with `halt_on_error=1` clean, and `test_integration` sixteen at a time, 0
failures in 192 runs (75 before).

### In CI

The `stress` job builds with `-fsanitize=thread` (the runner's gcc) and
runs the set with `halt_on_error=1`, `ctest -j8`, under `setarch -R`.
**Both steps are `continue-on-error` until they have been seen green
there**: the set was verified with gcc 13 on x86-64, kernel 6.8, and
nothing here has run it on arm64 or with clang, which is what upstream's
CI uses and gates on. A new direct-linked test belongs in the step's `-R`
list and in the list above.

Cost, against the commit before (9 interleaved runs): malloc+free pair 7.23 /
7.15 ns, small mix 35.0 / 35.7, 64 KiB churn 36.0 / 35.8, 2 MiB malloc+free
9389 / 9243, threadtest 144 / 146 M ops/s, larson 127 / 138, cold wave and
`bench_sqlite` unchanged. On x86-64 and arm64 a relaxed load or store of a
byte is the instruction a plain one is.

## Not covered

- The kill switch under `idle` / `yt` tracking and with `SMASH_THP_UNIT`
  (root only): the quiet `restoreUnit` path and the reset of idle-bitmap arms
  have not been run.
- macOS: `forEachNonRwRange`'s `mach_vm_region` branch is upstream's code as
  it is, not compiled or run here.
- A request arriving while a tick is in flight ends the tick early; no test
  times that.
- External mappings (`SMASH_TRACK_EXTERNAL=1`, `SMASH_MODE=compress_only`)
  are drained by state (`test_kill_switch_compress_only`); the protection
  sweep covers the arena only. A page of an external mapping left read-only
  by the race the sweep is for (ACTIVE, and a batched `mprotect` landed on
  it) takes one more fault.
- The kill switch is not in the TLA+/Lean models (`model/`), and the models
  have not been brought up to this branch's state machine (the read check's
  arming, the lock-free release).
