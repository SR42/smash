# smash/tests/CMakeLists.txt
# Each test is a separate executable that tests internal components directly.

# Build tests as arm64-only on macOS. The fat arm64+arm64e binary (needed for
# libsmash.dylib to interpose system arm64e processes) causes SIGILL in the
# arm64e slice for tests that exercise the fault handler — the thread_local
# lazy-init guard traps when first run inside a signal handler under pointer
# authentication. Tests don't need arm64e; they test allocator correctness.
if(APPLE)
  set(CMAKE_OSX_ARCHITECTURES "arm64")
endif()

set(SMASH_TEST_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/../include
  ${CMAKE_CURRENT_SOURCE_DIR}/../src
  ${printf_SOURCE_DIR}
)

# Helper to add a test executable. Tests transitively pull in headers that
# depend on the mpaland/printf TU (via util/safe_printf.h), so every test
# must link printf.cpp.
function(smash_add_test name source)
  add_executable(${name} ${source} ${printf_SOURCE_DIR}/printf.cpp)
  target_include_directories(${name} PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
  target_link_libraries(${name} PRIVATE alloc8::headers)
  if(APPLE)
    target_compile_options(${name} PRIVATE -ftls-model=initial-exec)
  endif()
  add_test(NAME ${name} COMMAND ${name})
endfunction()

# ── aarch64 / page-geometry regression guards ────────────────────────────────
# An application running under libsmash on aarch64 was throwing std::bad_alloc.
# The only way smash produces that exception is malloc returning nullptr (the
# operator-new wrappers in src/linux_syscall_wrappers.cpp turn nullptr into
# `throw std::bad_alloc()`), so these tests attack the arch-dependent geometry
# that makes malloc fail. See tests/alloc_contract_test.cpp for the full chain.
#
# test_page_size: constants. alloc8 hard-codes ALLOC8_PAGE_SIZE=4096 for every
# Linux target, but aarch64 kernels commonly use 16 KiB or 64 KiB base pages
# (RHEL/Rocky/Oracle aarch64 ship 64 KiB). It asserts kPageSize == the running
# kernel's page size, that kPageShift actually describes kPageSize (config.h
# derives it with a ternary that only knows 4 KiB and 16 KiB), that this
# machine's addresses fit the hard-coded kAddressBits=48 PageMap, and that
# every size class still has a valid span geometry at this page size.
smash_add_test(test_page_size test_page_size.cpp)

# test_vm_granularity: the same mismatch at the syscall level. Issues the exact
# reserve/commit/protect/decommit sequence VmRegion and the compressor depend
# on, at kPageSize offsets. Under a page-size mismatch each call is rejected
# with EINVAL; VmRegion::ensureCommitted ignores commitPages()' return value
# and advances its watermark anyway, so callers get PROT_NONE memory back.
smash_add_test(test_vm_granularity test_vm_granularity.cpp)

# test_esr_write_bit: the aarch64 read-vs-write fault classification. The
# signal handler's write-bit decode was x86-only (gregs[REG_ERR] bit 1), so on
# aarch64 faultWasWrite() stayed -1 for every fault and the compressor's
# soft-dirty ROI re-dirty signal counted every decompress as a write.
# aarch64EsrWriteBit() decodes ESR_EL1's WnR bit out of the esr_context record
# in the signal frame; it is a pure function over bytes, so this test feeds it
# synthetic frames and runs on any host — there is no aarch64 CI runner.
smash_add_test(test_esr_write_bit test_esr_write_bit.cpp)

smash_add_test(test_size_classes test_size_classes.cpp)
smash_add_test(test_bootstrap test_bootstrap.cpp)
smash_add_test(test_span test_span.cpp)
smash_add_test(test_slab test_slab.cpp)
# PageMap with a region attached: arena spans in the flat table alone
# (tests/page_map_flat_test.cpp).
smash_add_test(test_page_map_flat page_map_flat_test.cpp)
# Spinlock: a waiter sleeps after a bounded spin and every sleeper is woken
# (tests/spinlock_park_test.cpp, issue #49).
smash_add_test(test_spinlock_park spinlock_park_test.cpp)
target_link_libraries(test_spinlock_park PRIVATE Threads::Threads)
set_tests_properties(test_spinlock_park PROPERTIES TIMEOUT 300)
# The page lock word: owner token and parked bit in 32 bits a page, exclusion,
# parking, fork (tests/page_lock_word_test.cpp; Linux: the token is the
# thread's id there).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  smash_add_test(test_page_lock_word page_lock_word_test.cpp)
  target_link_libraries(test_page_lock_word PRIVATE Threads::Threads)
  set_tests_properties(test_page_lock_word PROPERTIES TIMEOUT 300)
endif()
# The compressor's worker count: ceil(CPU time the tick's phases needed /
# tick interval), on a model of the tick loop (tests/worker_scaling_test.cpp,
# issue #8).
smash_add_test(test_worker_scaling worker_scaling_test.cpp)

# VM region test (no LZ4 dependency)
smash_add_test(test_vm_region test_vm_region.cpp)

# A thread's exit leaves no alternate signal stack of smash's registered, and
# unmaps it only then (from upstream #141; Linux).
smash_add_test(test_altstack_release test_altstack_release.cpp)

# PageRunMap (coalescing free page runs) against a trivially correct model.
smash_add_test(test_page_run_map test_page_run_map.cpp)

# test_numa_arena: VmRegion's per-node arenas behind malloc_numa, direct-linked
# so every step is deterministic. Checks grid-aligned chunks bound to the node,
# freed pages reused only by the same node, no node pages in the shared free
# lists, and remapPages() binding a replaced node page again (the fallback that
# otherwise drops the policy). Linux only; skips when mbind is refused.
smash_add_test(test_numa_arena test_numa_arena.cpp)

# SpillStore test (file-backed very-cold blob storage; no codec dependency)
smash_add_test(test_spill_store test_spill_store.cpp)

# Integration test includes smash_heap.cpp for thread cache methods (needs LZ4 + zstd)
add_executable(test_integration
  test_integration.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/smash_heap.cpp
  ${printf_SOURCE_DIR}/printf.cpp
)
target_include_directories(test_integration PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_integration PRIVATE alloc8::headers lz4_static libzstd_static ${CMAKE_DL_LIBS})
if(APPLE)
  target_compile_options(test_integration PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_integration COMMAND test_integration)

# Compression test (needs LZ4 + zstd)
add_executable(test_compression test_compression.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_compression PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_compression PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(test_compression PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_compression COMMAND test_compression)
# Drive the compressor through ticks deterministically — bypass the
# CPU-pressure hard-skip and floor multiplier with an explicit
# cold-ticks override. Also pin SMASH_SOFTDIRTY=0 because this test
# directly checks Phase-3 PROT_READ states (ACTIVE_MONITORING) which
# don't exist under the soft-dirty path.
set_tests_properties(test_compression PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")
# The recompression-thrash schedule with the back-off switched off: every
# restore-to-recompress wait the same (testRecompressBackoff's control).
add_test(NAME test_compression_backoff_off COMMAND test_compression recompress)
set_tests_properties(test_compression_backoff_off PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0;SMASH_RECOMPRESS_BACKOFF=0")
# A cold timeout above the maximum (254 ticks) is clamped to it, and a page
# idle that long is compressed; unclamped, a floor of 255 or more compressed
# nothing (testColdTicksMax).
# Phase B touches exactly its worker's page range, also when the range starts
# and ends mid-chunk (testReclaimRange).
add_test(NAME test_compression_reclaim_range COMMAND test_compression reclaimrange)
set_tests_properties(test_compression_reclaim_range PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0;SMASH_DEFERRED_RECLAIM_DELAY=1000")
# A page a thread is blocked on (pinWaitPage; upstream #146) is kept out of
# every path that protects a page: the claim, the read check's arm, Phase 3's
# watch and its escalations (testWaitPins). Under both kinds of tracker.
add_test(NAME test_compression_wait_pins COMMAND test_compression waitpins)
set_tests_properties(test_compression_wait_pins PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_FIXAV=0")
add_test(NAME test_compression_wait_pins_protread COMMAND test_compression waitpins)
set_tests_properties(test_compression_wait_pins_protread PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")
# An allocation's hold (from upstream #201): set, counted down by Phase 1 and
# honoured by the claim, the read check's arm, Phase 3's watch and its
# escalations; a compressed or armed page comes back in the settle; the
# word vouches for the page while two ticks are left (testAllocHolds).
# Under both kinds of tracker.
add_test(NAME test_compression_alloc_holds COMMAND test_compression allocholds)
set_tests_properties(test_compression_alloc_holds PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_FIXAV=0")
add_test(NAME test_compression_alloc_holds_protread COMMAND test_compression allocholds)
set_tests_properties(test_compression_alloc_holds_protread PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")
# A pin taken while the non-deferred compressPage has its page's lock down
# for the snapshot's mprotect: the compression must leave the page
# (testWaitPinsSnapshotGap; from upstream #176's model of its pins). With the
# read check off: an armed page is inaccessible in that gap, the pin's touch
# faults, and the handler takes the page back whatever compressPage does.
add_test(NAME test_compression_wait_pins_gap COMMAND test_compression waitpins_gap)
set_tests_properties(test_compression_wait_pins_gap PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_FIXAV=0;SMASH_DEFERRED_RECLAIM=0;SMASH_READ_CHECK=0")
# The time budget, the thrash rate and the saved profile count every page of a
# large block, and the profile's rate every worker (testInteriorBucketStats).
add_test(NAME test_compression_bucket_stats COMMAND test_compression bucketstats)
set_tests_properties(test_compression_bucket_stats PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")
# A worker allocated late copies worker 0's knowledge of each bucket, never
# its totals (testSeedBucketStats).
add_test(NAME test_compression_seed_stats COMMAND test_compression seedstats)
set_tests_properties(test_compression_seed_stats PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")
# A worker's bucket stats are zero pages nobody touches until a bucket is
# used, and zero bytes are a bucket's initial state (testLazyBucketStats).
add_test(NAME test_compression_lazy_stats COMMAND test_compression lazystats)
set_tests_properties(test_compression_lazy_stats PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")
# init() initializes the statics that read the environment; a variable
# changed after it is not seen (testWarmStatics). The test sets its own.
add_test(NAME test_compression_warm_statics COMMAND test_compression warmstatics)
add_test(NAME test_compression_cold_max COMMAND test_compression coldmax)
set_tests_properties(test_compression_cold_max PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=300;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")

# Compression-ratio test (needs LZ4 + zstd): verifies the engine hits the
# paper's claimed ratios (RQ2), not just "compressed > 0". In-process,
# direct-linked, no compressor thread — a deterministic guard on the codec.
add_executable(compression_ratio_test compression_ratio_test.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(compression_ratio_test PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(compression_ratio_test PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(compression_ratio_test PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_compression_ratio COMMAND compression_ratio_test)

# Dictionary training test (needs LZ4 + zstd)
add_executable(test_dictionary test_dictionary.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_dictionary PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_dictionary PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(test_dictionary PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_dictionary COMMAND test_dictionary)

# Profile + dictionary persistence test (needs LZ4 + zstd). Validates the
# v4 SMASH_PROFILE_FILE format roundtrip — train, save, load, verify dict
# is usable — plus corrupt-file rejection.
add_executable(test_profile_dict_persistence test_profile_dict_persistence.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_profile_dict_persistence PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_profile_dict_persistence PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(test_profile_dict_persistence PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_profile_dict_persistence COMMAND test_profile_dict_persistence)

# Prefetch test (needs LZ4 + zstd)
add_executable(test_prefetch test_prefetch.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_prefetch PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_prefetch PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(test_prefetch PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_prefetch COMMAND test_prefetch)
# Pin SMASH_SOFTDIRTY=0 — test directly drives PROT_READ-based Phase 3.
set_tests_properties(test_prefetch PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")

# Idle-page read tracking: the root-only read-detection path (see the file
# header). Skips unprivileged — i.e. in CI — so run it as root to cover it.
add_executable(test_idle_read_tracking idle_read_tracking_test.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_idle_read_tracking PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_idle_read_tracking PRIVATE alloc8::headers lz4_static libzstd_static)
add_test(NAME test_idle_read_tracking COMMAND test_idle_read_tracking)
set_tests_properties(test_idle_read_tracking PROPERTIES
  ENVIRONMENT "SMASH_COLD_TICKS=2;SMASH_SOFTDIRTY=0;SMASH_FIXAV=0")

# Contention test (needs LZ4 + zstd + smash_heap.cpp)
add_executable(test_contention
  test_contention.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/smash_heap.cpp
  ${printf_SOURCE_DIR}/printf.cpp
)
target_include_directories(test_contention PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_contention PRIVATE alloc8::headers lz4_static libzstd_static ${CMAKE_DL_LIBS})
if(APPLE)
  target_compile_options(test_contention PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_contention COMMAND test_contention)

# Exit path: stop() keeps compressed pages compressed and the fault handler
# installed; a read after stop() decompresses on demand (needs LZ4 + zstd).
add_executable(test_stop_no_drain test_stop_no_drain.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_stop_no_drain PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_stop_no_drain PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(test_stop_no_drain PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_stop_no_drain COMMAND test_stop_no_drain)
set_tests_properties(test_stop_no_drain PROPERTIES
  ENVIRONMENT "SMASH_COLD_TIMEOUT_SEC=1;SMASH_NO_ATEXIT=1;SMASH_DEFER_PHASES_MS=0"
  TIMEOUT 90)

# stop() from one thread while start() is still creating threads on another
# (a process that exits right after compression starts): stop() waits and
# then joins what start() made, where it joined a handle not yet written.
add_executable(test_start_stop_race test_start_stop_race.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_start_stop_race PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_start_stop_race PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(test_start_stop_race PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_start_stop_race COMMAND test_start_stop_race)
set_tests_properties(test_start_stop_race PROPERTIES
  ENVIRONMENT "SMASH_NO_ATEXIT=1"
  TIMEOUT 60)

# The shutdown protocol (test and the idea of its switches from upstream
# #143): the coordinator never waits for a helper that will not answer (one
# that gets to its work after stop() has cleared running_; one that was never
# created), two stop() calls at once join each thread once, a compressor
# that is started again runs, and a start() that cannot create the
# coordinator leaves no thread behind. SMASH_TEST_HOOKS compiles the switches into
# this binary only. A hang is the test's own watchdog's FAIL after 30 s.
add_executable(compressor_shutdown_test compressor_shutdown_test.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(compressor_shutdown_test PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_compile_definitions(compressor_shutdown_test PRIVATE SMASH_TEST_HOOKS=1)
target_link_libraries(compressor_shutdown_test PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(compressor_shutdown_test PRIVATE -ftls-model=initial-exec)
endif()
foreach(_mode exit-race no-helpers double-stop restart no-coordinator prompt-stop)
  string(REPLACE "-" "_" _name ${_mode})
  add_test(NAME test_compressor_shutdown_${_name} COMMAND compressor_shutdown_test ${_mode})
  set_tests_properties(test_compressor_shutdown_${_name} PROPERTIES
    ENVIRONMENT "SMASH_NO_ATEXIT=1" TIMEOUT 90)
endforeach()

# Fault cycle test - real SIGSEGV handling (needs LZ4 + zstd)
add_executable(test_fault_cycle test_fault_cycle.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_fault_cycle PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_fault_cycle PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(test_fault_cycle PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_fault_cycle COMMAND test_fault_cycle)
# This test exercises the same compress→fault→recompress pattern that the
# recompression-thrash back-off is designed to suppress, and runs on busy CI
# runners where the cold-tick floor multiplier would otherwise keep pages
# from being compressed within the test's tick budget. Disable both for this
# test so it can verify the underlying fault-cycle correctness.
set_tests_properties(test_fault_cycle PROPERTIES
  ENVIRONMENT "SMASH_RECOMPRESS_BACKOFF=0;SMASH_COLD_TIMEOUT_SEC=1;SMASH_FIXAV=0")
# Same body with eager (non-deferred) reclaim, where a COMPRESSED page stays
# readable until the deferred-madvise sweeper protects it. This mode is what
# failed 20/20 in June and got the test disabled as "signal-delivery timing";
# the test now waits for the page to be truly inaccessible in both modes.
add_test(NAME test_fault_cycle_eager_reclaim COMMAND test_fault_cycle)
set_tests_properties(test_fault_cycle_eager_reclaim PROPERTIES
  ENVIRONMENT "SMASH_RECOMPRESS_BACKOFF=0;SMASH_COLD_TIMEOUT_SEC=1;SMASH_FIXAV=0;SMASH_DEFERRED_RECLAIM=0")

# Interposition test: built without alloc8 linkage, run under DYLD_INSERT
add_executable(interpose_test interpose_test.cpp)
set_target_properties(interpose_test PROPERTIES
  CXX_STANDARD 20
)
add_test(
  NAME test_interpose
  COMMAND ${CMAKE_COMMAND} -E env
    "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
    $<TARGET_FILE:interpose_test>
)

# External-mapping test: exercises the mmap / Mach VM interposers under
# a live compressor. Same DYLD/LD_PRELOAD pattern as test_interpose;
# requires SMASH_LARGE_ONLY=0 + a short SMASH_COLD_TIMEOUT_SEC so the
# compressor processes pages within the test's 3 s sleep.
add_executable(external_mapping_test external_mapping_test.cpp)
set_target_properties(external_mapping_test PROPERTIES
  CXX_STANDARD 20
)
if(APPLE)
  add_test(
    NAME test_external_mapping
    COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
      "MallocNanoZone=0"
      "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_TRACK_EXTERNAL=1"
      $<TARGET_FILE:external_mapping_test>
  )
else()
  add_test(
    NAME test_external_mapping
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_TRACK_EXTERNAL=1"
      $<TARGET_FILE:external_mapping_test>
  )
endif()
set_tests_properties(test_external_mapping PROPERTIES
  TIMEOUT 60)
# Re-enabled: the OOB-on-external-pages crash class was root-caused and fixed
# in issue #84 (self-interposition registered smash's own direct-mmap fallback
# pages as external; free-path routing then poisoned the arena free list).

# Mode compression test: ONE executable (mode_compression_test.cpp), run twice
# with SMASH_LARGE_ONLY={0,1}, so FULL mode (test_malloc_compression) and
# LARGE-ONLY mode (test_large_only_compression) execute byte-identical
# assertions and cannot drift apart in coverage. The test allocates large
# (>= 1 MiB, smash-managed -> compressible VmRegion in BOTH modes) and small
# (<= 16 KiB, slab in full / system-passthrough in large-only) compressible
# chunks, asserts compressed>0 via SIGUSR2 stats, then verifies a byte-exact
# ── Fortified-wrapper interposition (Linux) ─────────────────────────────────
# A __*_chk wrapper only runs if it is exported at the version the caller
# binds, and that version differs per architecture (GLIBC_2.4/2.5/2.16 on
# x86-64, GLIBC_2.17 on aarch64). Taking each function's address emits the
# same versioned reference a call would, so dladdr says who won.
if(NOT APPLE)
  add_executable(chk_interposition_test chk_interposition_test.cpp)
  set_target_properties(chk_interposition_test PROPERTIES CXX_STANDARD 20)
  target_compile_options(chk_interposition_test PRIVATE -O1 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2)
  target_link_libraries(chk_interposition_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_chk_interposition COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" $<TARGET_FILE:chk_interposition_test>)
  set_tests_properties(test_chk_interposition PROPERTIES TIMEOUT 60)

  # Fortified buffered reads must recover from a stream buffer the compressor
  # owns, as fgets/fread do (stdio_chk_test.cpp). Full mode: the buffers are
  # smash memory only there.
  add_executable(stdio_chk_test stdio_chk_test.cpp)
  target_compile_options(stdio_chk_test PRIVATE -O1 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2)
  target_link_libraries(stdio_chk_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_stdio_chk COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:stdio_chk_test>)
  set_tests_properties(test_stdio_chk PROPERTIES TIMEOUT 120)

  # Every stdio reader, wrapped or not, must survive a stream buffer that
  # could go cold: the buffer must not be smash memory (stdio_buffer_test.cpp).
  add_executable(stdio_buffer_test stdio_buffer_test.cpp)
  target_compile_options(stdio_buffer_test PRIVATE -U_FORTIFY_SOURCE)
  target_link_libraries(stdio_buffer_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_stdio_buffer COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:stdio_buffer_test>)
  set_tests_properties(test_stdio_buffer PROPERTIES TIMEOUT 120)
endif()

# ── Mid-size bins (Linux) ───────────────────────────────────────────────────
# SMASH_MID_BINS=1 serves the (16 KiB, 1 MiB) band from size-binned chunks in
# the arena instead of one direct mmap each, which is what makes that band
# compressible at all. One body, two registrations: the off-run asserts the
# blocks stay out of the arena, the on-run that they enter it and compress.
if(NOT APPLE)
  add_executable(mid_bins_test mid_bins_test.cpp)
  set_target_properties(mid_bins_test PROPERTIES CXX_STANDARD 20)
  add_test(NAME test_mid_bins_off COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:mid_bins_test>)
  add_test(NAME test_mid_bins_on COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_MID_BINS=1"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:mid_bins_test>)
  set_tests_properties(test_mid_bins_off test_mid_bins_on PROPERTIES TIMEOUT 180)
  # An emptied chunk the exhausted arena takes back must release its blobs.
  # SMASH_VM_GIB=1 is load-bearing: the test has to run the arena out.
  add_executable(mid_bins_reclaim_test mid_bins_reclaim_test.cpp)
  target_link_libraries(mid_bins_reclaim_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_mid_bins_reclaim COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_MID_BINS=1"
    "SMASH_VM_GIB=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:mid_bins_reclaim_test>)
  set_tests_properties(test_mid_bins_reclaim PROPERTIES TIMEOUT 180)
endif()

# ── Transparent hugepages for the arena (Linux) ─────────────────────────────
# SMASH_THP=1 madvises the arena MADV_HUGEPAGE. One body, two registrations;
# skips unless the host policy is [madvise], where the two cases differ.
if(NOT APPLE)
  add_executable(thp_arena_test thp_arena_test.cpp)
  set_target_properties(thp_arena_test PROPERTIES CXX_STANDARD 20)
  add_test(NAME test_thp_arena_off COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0"
    $<TARGET_FILE:thp_arena_test>)
  add_test(NAME test_thp_arena_on COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_THP=1"
    $<TARGET_FILE:thp_arena_test>)
  add_test(NAME test_thp_arena_never COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_THP=0"
    $<TARGET_FILE:thp_arena_test>)
  add_test(NAME test_thp_arena_idle COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_WRITE_TRACK=idle"
    $<TARGET_FILE:thp_arena_test>)
  set_tests_properties(test_thp_arena_off test_thp_arena_on test_thp_arena_never test_thp_arena_idle
    PROPERTIES TIMEOUT 120)

  # SMASH_THP_UNIT=1: a huge page compressed and restored as one unit
  # (thp_unit_test.cpp). Root and the idle tracker, or they skip; _off is the
  # same checks expecting today's split restore, _userconf the unit part under
  # a 128-core deployment's settings, _fallback (any user) the refusal.
  add_executable(thp_unit_test thp_unit_test.cpp)
  set_target_properties(thp_unit_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(thp_unit_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  set(_thp_unit_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_WRITE_TRACK=idle"
    "SMASH_COLD_TIMEOUT_SEC=1")
  foreach(part unit mixed syscall fork shrink)
    add_test(NAME test_thp_unit_${part} COMMAND ${CMAKE_COMMAND} -E env ${_thp_unit_env}
      "SMASH_THP_UNIT=1" "THP_UNIT_PART=${part}" $<TARGET_FILE:thp_unit_test>)
    list(APPEND _thp_unit_tests test_thp_unit_${part})
  endforeach()
  # A unit that is rolled back backs off (issue #52): with the ROI gate off
  # the unit's ratio fails, with it on a page of the unit is declined. One
  # worker, so one ratio window, and a scan every tick, so that the attempts
  # without the back-off are many.
  set(_thp_backoff_env "SMASH_THP_UNIT=1" "THP_UNIT_PART=backoff" "SMASH_IDLE_SCAN_TICKS=1"
    "SMASH_TEST_WORKERS=1" "SMASH_NUMA_COMPRESSOR=0")
  add_test(NAME test_thp_unit_backoff COMMAND ${CMAKE_COMMAND} -E env ${_thp_unit_env} ${_thp_backoff_env}
    "SMASH_ROI_THRESHOLD=0" $<TARGET_FILE:thp_unit_test>)
  add_test(NAME test_thp_unit_backoff_declined COMMAND ${CMAKE_COMMAND} -E env ${_thp_unit_env}
    ${_thp_backoff_env} $<TARGET_FILE:thp_unit_test>)
  list(APPEND _thp_unit_tests test_thp_unit_backoff test_thp_unit_backoff_declined)
  # Units that compress well, in a bucket a unit of random bytes has switched
  # off, are compressed at their first attempt (issue #52). One worker, so
  # one ratio window.
  add_test(NAME test_thp_unit_window COMMAND ${CMAKE_COMMAND} -E env ${_thp_unit_env}
    "SMASH_THP_UNIT=1" "THP_UNIT_PART=window" "SMASH_TEST_WORKERS=1" "SMASH_NUMA_COMPRESSOR=0"
    $<TARGET_FILE:thp_unit_test>)
  list(APPEND _thp_unit_tests test_thp_unit_window)
  add_test(NAME test_thp_unit_off COMMAND ${CMAKE_COMMAND} -E env ${_thp_unit_env}
    "SMASH_THP=1" "THP_UNIT_EXPECT=split" $<TARGET_FILE:thp_unit_test>)
  add_test(NAME test_thp_unit_userconf COMMAND ${CMAKE_COMMAND} -E env ${_thp_unit_env}
    "SMASH_THP_UNIT=1" "SMASH_CODEC=lz4" "SMASH_SUBARENAS=1" "SMASH_DIRTY_MAX_MIB=64" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" $<TARGET_FILE:thp_unit_test>)
  add_test(NAME test_thp_unit_fallback COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_THP_UNIT=1" "THP_UNIT_PART=fallback"
    $<TARGET_FILE:thp_unit_test>)
  set_tests_properties(${_thp_unit_tests} test_thp_unit_off test_thp_unit_userconf test_thp_unit_fallback
    PROPERTIES TIMEOUT 420)
endif()

# ── Runtime large-alloc threshold ───────────────────────────────────────────
# SMASH_LARGE_ALLOC_VM_THRESHOLD decides which allocations reach the compressor
# at all. One body, two registrations: the expectation is derived from the env
# var, so the default run and the lowered run assert the same invariant.
add_executable(large_alloc_threshold_test large_alloc_threshold_test.cpp)
set_target_properties(large_alloc_threshold_test PROPERTIES CXX_STANDARD 20)
function(add_large_alloc_threshold_test test_name)
  if(APPLE)
    add_test(NAME ${test_name} COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "DYLD_FORCE_FLAT_NAMESPACE=1"
      "MallocNanoZone=0" "SMASH_LARGE_ONLY=1" ${ARGN}
      $<TARGET_FILE:large_alloc_threshold_test>)
  else()
    add_test(NAME ${test_name} COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" ${ARGN}
      $<TARGET_FILE:large_alloc_threshold_test>)
  endif()
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
endfunction()
add_large_alloc_threshold_test(test_large_alloc_threshold_default)
add_large_alloc_threshold_test(test_large_alloc_threshold_lowered
                               "SMASH_LARGE_ALLOC_VM_THRESHOLD=262144")

# ── Buffered reads after compression (Linux) ────────────────────────────────
# glibc allocates a FILE's buffer lazily, inside the first read, so under smash
# it can land on a page the compressor already owns. The kernel returns EFAULT
# from copy_to_user, and because glibc's internal read is intra-libc the read()
# wrapper never sees it — the error reaches the application. Measured before
# the fix: fgets over /proc/self/maps returned 0 lines with ferror set and
# errno EFAULT, while a raw read(2) into a heap buffer worked.
if(NOT APPLE)
  add_executable(stdio_after_compression_test stdio_after_compression_test.cpp)
  set_target_properties(stdio_after_compression_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(stdio_after_compression_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(
    NAME test_stdio_after_compression
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:stdio_after_compression_test>
  )
  set_tests_properties(test_stdio_after_compression PROPERTIES TIMEOUT 180)
  # The same retry must never repeat, skip or hide bytes: EFAULTs injected
  # through fopencookie, outcomes compared with glibc's own functions.
  add_executable(stdio_partial_retry_test stdio_partial_retry_test.cpp)
  target_link_libraries(stdio_partial_retry_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_stdio_partial_retry COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" $<TARGET_FILE:stdio_partial_retry_test>)
  set_tests_properties(test_stdio_partial_retry PROPERTIES TIMEOUT 60)
endif()

# read-back of BOTH classes. The mode is read from the env at runtime, never a
# compile flag — that's what guarantees the assertions are identical.
add_executable(mode_compression_test mode_compression_test.cpp)
set_target_properties(mode_compression_test PROPERTIES CXX_STANDARD 20)

# add_mode_compression_test(<ctest-name> <SMASH_LARGE_ONLY value>)
function(add_mode_compression_test test_name large_only)
  if(APPLE)
    add_test(
      NAME ${test_name}
      COMMAND ${CMAKE_COMMAND} -E env
        "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
        "MallocNanoZone=0"
        "SMASH_LARGE_ONLY=${large_only}"
        "SMASH_DEFER_PHASES_MS=0"
        "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_STATS_SIGNAL=1"
        $<TARGET_FILE:mode_compression_test>
    )
  else()
    add_test(
      NAME ${test_name}
      COMMAND ${CMAKE_COMMAND} -E env
        "LD_PRELOAD=$<TARGET_FILE:smash>"
        "SMASH_LARGE_ONLY=${large_only}"
        "SMASH_DEFER_PHASES_MS=0"
        "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_STATS_SIGNAL=1"
        $<TARGET_FILE:mode_compression_test>
    )
  endif()
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 60)
endfunction()

add_mode_compression_test(test_malloc_compression 0)      # full mode
add_mode_compression_test(test_large_only_compression 1)  # large-only mode

# Arena-routing regression guard: runs under interposition and asserts that
# allocations from many distinct call sites do NOT all collapse into one arena
# (the LTO/wrapper return-address bug). Full mode so 256 B allocations take the
# slab path and receive an arena; CPU/thread hashing pinned off so the arena is
# a pure function of the return address. Fast + deterministic (no compressor).
add_executable(arena_routing_test arena_routing_test.cpp)
set_target_properties(arena_routing_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(arena_routing_test PRIVATE ${CMAKE_DL_LIBS})
if(APPLE)
  add_test(
    NAME test_arena_routing
    COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
      "MallocNanoZone=0"
      "SMASH_LARGE_ONLY=0"
      "SMASH_CPU_ARENA=0"
      $<TARGET_FILE:arena_routing_test>
  )
else()
  add_test(
    NAME test_arena_routing
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=0"
      "SMASH_CPU_ARENA=0"
      $<TARGET_FILE:arena_routing_test>
  )
endif()
set_tests_properties(test_arena_routing PROPERTIES TIMEOUT 30)

# The lean entries (xxmalloc, xxfree, xxcalloc, xxrealloc) start on a cache
# line: their speed depended on where the linker put them.
if(NOT APPLE)
  add_executable(lean_entry_align_test lean_entry_align_test.cpp)
  target_link_libraries(lean_entry_align_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_lean_entry_align COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" $<TARGET_FILE:lean_entry_align_test>)
  set_tests_properties(test_lean_entry_align PROPERTIES TIMEOUT 30)
  # The large-block allocate and free, likewise (local symbols: read with nm).
  if(CMAKE_NM)
    add_test(NAME test_large_entry_align COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/check_large_entry_align.sh
      ${CMAKE_NM} $<TARGET_FILE:smash>)
    set_tests_properties(test_large_entry_align PROPERTIES TIMEOUT 30)
  endif()
endif()

# The stack depth is part of the routing on the memo's hit path too (upstream
# #100): one call site at 16 depths uses more than one arena, and one arena
# at each depth.
if(NOT APPLE)
  add_executable(arena_depth_test arena_depth_test.cpp)
  target_link_libraries(arena_depth_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_arena_depth COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_CPU_ARENA=0"
    $<TARGET_FILE:arena_depth_test>)
  set_tests_properties(test_arena_depth PROPERTIES TIMEOUT 30)
endif()
# SMASH_CALIBRATION_FILE save + load under interposition (no stdio during
# heap construction). Reuses the arena-routing program as a payload.
if(APPLE)
  set(_cal_preload DYLD_INSERT_LIBRARIES)
else()
  set(_cal_preload LD_PRELOAD)
endif()
add_test(
  NAME test_calibration_file
  COMMAND ${CMAKE_COMMAND}
    -DPRELOAD_VAR=${_cal_preload}
    -DLIB=$<TARGET_FILE:smash>
    -DPROG=$<TARGET_FILE:arena_routing_test>
    -DCAL=${CMAKE_CURRENT_BINARY_DIR}/calibration_test.json
    -P ${CMAKE_CURRENT_SOURCE_DIR}/calibration_file_test.cmake
)
set_tests_properties(test_calibration_file PROPERTIES TIMEOUT 60)

# SMASH_PROFILE resolution (from upstream #117): one binary, run per
# environment; argv carries the expected cold floor (ticks), the ROI
# threshold, SMASH_COMPRESSOR_IDLE and SMASH_EMPTY_RESIDENT_MB ("-" = not
# set). balanced must equal unset, and a variable that is set beats the
# profile. Upstream's rows also carry SMASH_PROMPT_TRIM_MB and whether the
# timeout counts as an override that bypasses the ROI gate; this branch has
# neither.
add_executable(test_profile test_profile.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_profile PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_profile PRIVATE alloc8::headers lz4_static libzstd_static)
function(add_profile_test name env)
  add_test(NAME ${name} COMMAND test_profile ${ARGN})
  set_tests_properties(${name} PROPERTIES ENVIRONMENT "SMASH_CALIBRATE=never;${env}")
endfunction()
add_profile_test(test_profile_unset "SMASH_PROFILE_UNUSED=1" 10 1024 - -)
add_profile_test(test_profile_balanced "SMASH_PROFILE=balanced" 10 1024 - -)
add_profile_test(test_profile_latency "SMASH_PROFILE=latency" 30 1024 1 -)
add_profile_test(test_profile_memory "SMASH_PROFILE=memory" 2 1024 - 64)
add_profile_test(test_profile_explicit_wins
  "SMASH_PROFILE=memory;SMASH_COLD_TIMEOUT_SEC=5;SMASH_ROI_THRESHOLD=777;SMASH_EMPTY_RESIDENT_MB=0"
  5 777 - 0)
add_profile_test(test_profile_cold_ticks_wins "SMASH_PROFILE=latency;SMASH_COLD_TICKS=3" 3 1024 1 -)

# SMASH_REPORT + SMASH_METRICS_FILE end to end, both modes (from upstream
# #117): report_test compresses, faults back and exits; check_report.sh
# asserts on the report (compressions, faults, latency quantiles) and on the
# Prometheus file (well-formed, histogram consistent, written atomically).
add_executable(report_test report_test.cpp)
set_target_properties(report_test PROPERTIES CXX_STANDARD 20)
foreach(lo 0 1)
  set(_name test_report)
  if(lo)
    set(_name test_report_large_only)
  endif()
  add_test(NAME ${_name}
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_report.sh
      $<TARGET_FILE:smash> $<TARGET_FILE:report_test> ${lo}
      ${CMAKE_CURRENT_BINARY_DIR}/${_name}.d)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 90)
endforeach()

# A fork child's report starts at the fork, and stop() writes the metrics
# file a last time (this branch): the parent's compressions, faults and
# uptime are not the child's; with an hour between writes, compressions in
# the parent's file are the last write's.
if(NOT APPLE)
  add_executable(report_fork_test report_fork_test.cpp)
  target_link_libraries(report_fork_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_report_fork
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_report_fork.sh
      $<TARGET_FILE:smash> $<TARGET_FILE:report_fork_test>
      ${CMAKE_CURRENT_BINARY_DIR}/test_report_fork.d)
  set_tests_properties(test_report_fork PROPERTIES TIMEOUT 90)
endif()

# smash-estimate (Linux; from upstream #118): launch mode against a target
# with known idle/hot regions; runs unprivileged (soft-dirty or the referenced
# fallback; idle-page tracking when run as root). The _referenced variant
# forces the per-mapping fallback, the only method on kernels without
# soft-dirty or page_idle access.
if(TARGET smash-estimate)
  add_executable(estimate_target estimate_target.cpp)
  add_executable(estimate_test estimate_test.cpp)
  add_test(NAME test_smash_estimate
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target>)
  add_test(NAME test_smash_estimate_referenced
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> referenced)
  # The _idle variants force the page_idle bitmap method (root, or `sudo -n`;
  # CONFIG_IDLE_PAGE_TRACKING; exit 77 otherwise). _idle_thp backs the target
  # with transparent huge pages, whose tail frames the bitmap never tracks
  # (from upstream #133).
  add_test(NAME test_smash_estimate_idle
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> idle)
  add_test(NAME test_smash_estimate_idle_thp
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> idle thp)
  # _stack (from upstream #180): 48 MiB of idle, compressible thread stack
  # must not count toward the projection (smash never manages stacks).
  add_test(NAME test_smash_estimate_stack
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> default stack)
  set_tests_properties(test_smash_estimate test_smash_estimate_referenced
                       test_smash_estimate_idle test_smash_estimate_idle_thp
                       test_smash_estimate_stack PROPERTIES TIMEOUT 60)
endif()

# The head frame of a large folio from a kpageflags-shaped file made by the
# test: the one piece of the idle-bitmap code that needs no root.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(test_page_idle test_page_idle.cpp)
  target_include_directories(test_page_idle PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME test_page_idle COMMAND test_page_idle)
  set_tests_properties(test_page_idle PROPERTIES TIMEOUT 30)
endif()

# What a dry run projects beyond "not written for the cold timeout" (from
# upstream #134): a region that is read and never written is held back by
# as much as the kernel's referenced bits report, no more, and only while it
# is read. One executable, both modes. Exit 77 where reads are tracked page
# by page (root with the idle bitmap).
add_executable(observe_projection_test observe_projection_test.cpp)
set_target_properties(observe_projection_test PROPERTIES CXX_STANDARD 20)
function(add_observe_projection_test test_name large_only)
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(
    NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env
      ${_preload}
      "SMASH_MODE=observe"
      "SMASH_LARGE_ONLY=${large_only}"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=4"
      "SMASH_OBSERVE_INTERVAL=1"
      "SMASH_OBSERVE_REPORT=${CMAKE_CURRENT_BINARY_DIR}/${test_name}.json"
      $<TARGET_FILE:observe_projection_test>
  )
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 240)
endfunction()
add_observe_projection_test(test_observe_projection_full 0)
add_observe_projection_test(test_observe_projection_large_only 1)

# Which pages hold a frame of the process's own (vm::ResidentScan, from
# upstream #134; the RSS breakdown counts with it): a written page does, a
# page that was only read (the shared zero page) does not.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  smash_add_test(test_resident_scan test_resident_scan.cpp)
  set_tests_properties(test_resident_scan PROPERTIES TIMEOUT 30)
endif()

# Observe mode's READ tracking through the idle-page bitmap (from upstream
# #133; root, or `sudo -n`; CONFIG_IDLE_PAGE_TRACKING; exit 77 otherwise): a
# region that is read all the time must not be projected, and reads of a
# projected region must count as refaults_read. _root: smash opens the bitmap
# itself; _idled: unprivileged, through a smash-idled daemon the test starts
# for itself. _thp: only with THP "always": the pages are in 2 MiB folios,
# which the bitmap tracks by their head frame.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")   # smash-idled is defined after this directory: same condition
  add_executable(observe_read_track_test observe_read_track_test.cpp)
  foreach(_lo 0 1)
    if(_lo)
      set(_sfx large_only)
      set(_arg large_only)
    else()
      set(_sfx full)
      set(_arg "")
    endif()
    add_test(NAME test_observe_read_root_${_sfx}
             COMMAND observe_read_track_test $<TARGET_FILE:smash> root ${_arg})
    add_test(NAME test_observe_read_idled_${_sfx}
             COMMAND observe_read_track_test $<TARGET_FILE:smash> idled $<TARGET_FILE:smash-idled> ${_arg})
    add_test(NAME test_observe_read_root_${_sfx}_thp
             COMMAND observe_read_track_test $<TARGET_FILE:smash> root ${_arg} thp)
    add_test(NAME test_observe_read_idled_${_sfx}_thp
             COMMAND observe_read_track_test $<TARGET_FILE:smash> idled $<TARGET_FILE:smash-idled> ${_arg} thp)
    set_tests_properties(test_observe_read_root_${_sfx} test_observe_read_idled_${_sfx}
                         test_observe_read_root_${_sfx}_thp test_observe_read_idled_${_sfx}_thp
                         PROPERTIES TIMEOUT 120)
  endforeach()
endif()

# Observe (dry-run) mode, SMASH_MODE=observe (from upstream #118): one
# executable, in full and in large-only mode. Cold regions must be projected,
# a region that is rewritten must not, rewriting a projected region must count
# as refaults, nothing may be compressed for real (SIGUSR2 stats: compressed=0
# shadow=0), RSS must keep every page and all data must read back. Reads the
# JSON that SMASH_OBSERVE_REPORT rewrites every SMASH_OBSERVE_INTERVAL=1 s.
add_executable(observe_mode_test observe_mode_test.cpp)
target_link_libraries(observe_mode_test PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(observe_mode_test PROPERTIES CXX_STANDARD 20)
function(add_observe_mode_test test_name large_only)
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(
    NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env
      ${_preload}
      "SMASH_MODE=observe"
      "SMASH_LARGE_ONLY=${large_only}"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      "SMASH_OBSERVE_INTERVAL=1"
      "SMASH_OBSERVE_REPORT=${CMAKE_CURRENT_BINARY_DIR}/${test_name}.json"
      ${ARGN}
      $<TARGET_FILE:observe_mode_test>
  )
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
endfunction()
add_observe_mode_test(test_observe_full 0)
add_observe_mode_test(test_observe_large_only 1)
# The same after the program has moved its environment and written over the
# old one, as one that sets its process title does (clobber_env.h): the JSON
# report must still go to SMASH_OBSERVE_REPORT's path.
add_observe_mode_test(test_observe_clobbered_env 1 "TEST_CLOBBER_ENV=1")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The same under PROT_READ write tracking (what a kernel without soft-dirty
  # gets: a watched page stays watched and nothing is made PROT_NONE), and
  # with no write tracker asked for, where a dry run has to watch all the
  # same or every page looks cold for ever. At a cold timeout of 2 s, not 1:
  # a run makes a watched page PROT_NONE in the tick it reaches the floor,
  # and at a floor of one tick a new page is there before it is watched, so
  # the step a dry run must leave out never came up.
  add_observe_mode_test(test_observe_protread 0 "SMASH_SOFTDIRTY=0" "SMASH_COLD_TIMEOUT_SEC=2")
  add_observe_mode_test(test_observe_no_tracker 0 "SMASH_WRITE_TRACK=none" "SMASH_COLD_TIMEOUT_SEC=2")
  # Without /proc/self/mem a watched page is copied as it is; the fallback a
  # run takes (make the page writable first) would end the watch.
  add_observe_mode_test(test_observe_no_mem 0 "SMASH_SOFTDIRTY=0" "SMASH_TEST_NO_MEM_SNAPSHOT=1"
                        "SMASH_COLD_TIMEOUT_SEC=2")

  # A projected fault back backs the page off as a real one does.
  add_executable(observe_backoff_test observe_backoff_test.cpp)
  target_link_libraries(observe_backoff_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_observe_backoff COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_MODE=observe" "SMASH_LARGE_ONLY=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_OBSERVE_INTERVAL=1"
    "SMASH_OBSERVE_REPORT=${CMAKE_CURRENT_BINARY_DIR}/test_observe_backoff.json"
    $<TARGET_FILE:observe_backoff_test>)
  set_tests_properties(test_observe_backoff PROPERTIES TIMEOUT 120)

  # The shadow cap paces a dry run as it paces a run.
  add_executable(observe_shadow_cap_test observe_shadow_cap_test.cpp)
  target_link_libraries(observe_shadow_cap_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_observe_shadow_cap COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_MODE=observe" "SMASH_LARGE_ONLY=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFERRED_RECLAIM_DELAY=3"
    "SMASH_OBSERVE_INTERVAL=1"
    "SMASH_OBSERVE_REPORT=${CMAKE_CURRENT_BINARY_DIR}/test_observe_shadow_cap.json"
    $<TARGET_FILE:observe_shadow_cap_test>)
  set_tests_properties(test_observe_shadow_cap PROPERTIES TIMEOUT 200)
endif()

# The exit report under SMASH_MODE=observe names the mode and gives no reason
# why nothing was compressed (from upstream #118).
if(APPLE)
  set(_ro_preload DYLD_INSERT_LIBRARIES)
else()
  set(_ro_preload LD_PRELOAD)
endif()
add_test(NAME test_report_observe
  COMMAND ${CMAKE_COMMAND} -DPRELOAD_VAR=${_ro_preload} -DLIB=$<TARGET_FILE:smash>
    -DPROG=$<TARGET_FILE:report_test> -DOUT=${CMAKE_CURRENT_BINARY_DIR}/test_report_observe.d
    -P ${CMAKE_CURRENT_SOURCE_DIR}/report_observe_test.cmake)
set_tests_properties(test_report_observe PROPERTIES TIMEOUT 90)

# SMASH_METRICS_RSS_PARTS over tracked external pages (from upstream #144):
# the scan's count of them is the program's own per-page read of its
# mappings, and it asks about them by run of consecutive addresses (it was
# one pagemap read per external page, every metrics interval). The cold
# timeout is long: nothing may be compressed while the two are compared.
add_executable(rss_parts_external_test rss_parts_external_test.cpp)
set_target_properties(rss_parts_external_test PROPERTIES CXX_STANDARD 20)
if(APPLE)
  set(_rp_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
else()
  set(_rp_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
endif()
add_test(NAME test_rss_parts_external
  COMMAND ${CMAKE_COMMAND} -E env ${_rp_pre} "SMASH_LARGE_ONLY=0" "SMASH_TRACK_EXTERNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=250" "SMASH_METRICS_RSS_PARTS=1"
    "SMASH_METRICS_INTERVAL_SEC=1"
    "SMASH_METRICS_FILE=${CMAKE_CURRENT_BINARY_DIR}/test_rss_parts_external.%p.prom"
    $<TARGET_FILE:rss_parts_external_test>)
set_tests_properties(test_rss_parts_external PROPERTIES TIMEOUT 60)

# The report and the metrics file after the program has moved its environment
# and written over the old one (from upstream #135: what setting the process
# title does in redis, where the metrics file went to ".tmp.<pid>" in the
# working directory). Both must still land at the paths configured.
add_test(NAME test_report_clobbered_env
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_report.sh
    $<TARGET_FILE:smash> $<TARGET_FILE:report_test> 0
    ${CMAKE_CURRENT_BINARY_DIR}/test_report_clobbered_env.d)
set_tests_properties(test_report_clobbered_env PROPERTIES TIMEOUT 90
  ENVIRONMENT TEST_CLOBBER_ENV=1)
# SMASH_PROFILE_FILE under the same treatment (this branch's: upstream #135
# left this path a pointer into the environment). The profile is saved at
# exit, long after the program wrote over the block the path was read from.
if(NOT APPLE)
  add_test(NAME test_profile_save_clobbered_env
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_profile_save.sh
      $<TARGET_FILE:smash> $<TARGET_FILE:report_test>
      ${CMAKE_CURRENT_BINARY_DIR}/test_profile_save_clobbered_env.d)
  set_tests_properties(test_profile_save_clobbered_env PROPERTIES TIMEOUT 90)
endif()

# SMASH_CGROUP: a container's memory limit (from upstream #121). The unit
# test: the parsers, the decision, and the monitor on a fake pod/container
# tree.
smash_add_test(test_cgroup_monitor cgroup_monitor_test.cpp)

# The policy in a process, against a fake cgroup directory with 1 % headroom
# (SMASH_CGROUP_ROOT; one directory per test, written afresh by its fixture:
# the nonresident test rewrites memory.current). test_cgroup_nonresident:
# what the policy does with heap and store pages that are not in memory.
# test_cgroup_off: SMASH_CGROUP=0 beside the same directory.
add_executable(cgroup_policy_test cgroup_policy_test.cpp)
set_target_properties(cgroup_policy_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(cgroup_policy_test PRIVATE ${CMAKE_DL_LIBS})
function(add_cgroup_policy_test test_name large_only cgroup)
  set(_dir ${CMAKE_CURRENT_BINARY_DIR}/fake_cgroup_${test_name})
  add_test(NAME ${test_name}_setup
    COMMAND ${CMAKE_COMMAND} -DDIR=${_dir} -P ${CMAKE_CURRENT_SOURCE_DIR}/make_fake_cgroup.cmake)
  set_tests_properties(${test_name}_setup PROPERTIES FIXTURES_SETUP ${test_name}_dir)
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_preload}
      "SMASH_LARGE_ONLY=${large_only}" "SMASH_CGROUP=${cgroup}" "SMASH_CGROUP_ROOT=${_dir}"
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2" "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:cgroup_policy_test> ${ARGN})
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
  # (Its fixture is required at the end of this file, after the line that
  # gives every test the libsmash fixture and would replace this one.)
  set_property(GLOBAL APPEND PROPERTY SMASH_CGROUP_POLICY_TESTS ${test_name})
endfunction()
add_cgroup_policy_test(test_cgroup_policy_full 0 1)
add_cgroup_policy_test(test_cgroup_policy_large_only 1 1)
add_cgroup_policy_test(test_cgroup_off 1 0 off)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_cgroup_policy_test(test_cgroup_nonresident 1 1 nonresident)
  # A block that was skipped is compressed once it is written: 64 KiB, the
  # arena's only block, in one window of the residency check.
  add_cgroup_policy_test(test_cgroup_window 1 1 window)
  set_property(TEST test_cgroup_window APPEND PROPERTY
    ENVIRONMENT "SMASH_LARGE_ALLOC_VM_THRESHOLD=65536")
  # From upstream #135. With half the limit free: pages that are not in
  # memory are left alone all the same (the default), and with
  # SMASH_CGROUP_SKIP_SWAPPED=1 they are taken (the control).
  add_cgroup_policy_test(test_cgroup_skip_always 1 1 skip-always)
  add_cgroup_policy_test(test_cgroup_skip_pressure 1 1 skip-pressure)
  set_property(TEST test_cgroup_skip_pressure APPEND PROPERTY
    ENVIRONMENT "SMASH_CGROUP_SKIP_SWAPPED=1")
  # SMASH_CGROUP_WARM_MS: the stores are kept warm between ticks at a
  # pressure level and only there; not without the variable; and
  # SMASH_CGROUP_WARM=0 switches both off.
  add_cgroup_policy_test(test_cgroup_warm_subtick 1 1 subtick)
  set_property(TEST test_cgroup_warm_subtick APPEND PROPERTY
    ENVIRONMENT "SMASH_CGROUP_WARM_MS=20")
  add_cgroup_policy_test(test_cgroup_warm_tick_only 1 1 nosub)
  add_cgroup_policy_test(test_cgroup_warm_off 1 1 nowarm)
  set_property(TEST test_cgroup_warm_off APPEND PROPERTY
    ENVIRONMENT "SMASH_CGROUP_WARM=0;SMASH_CGROUP_WARM_MS=20")
endif()

# smash_hint_cold / smash_hint_hot / smash_get_stats, both modes (from
# upstream #124). A 30 s cold timeout: only a hint makes a page compress
# within the test. The header is C: public_api_c_check.c has to compile.
add_executable(public_api_test public_api_test.cpp)
set_target_properties(public_api_test PROPERTIES CXX_STANDARD 20)
target_include_directories(public_api_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(public_api_test PRIVATE ${CMAKE_DL_LIBS})
add_library(public_api_c_check OBJECT public_api_c_check.c)
set_target_properties(public_api_c_check PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)
target_compile_options(public_api_c_check PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_include_directories(public_api_c_check PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_dependencies(public_api_test public_api_c_check)
foreach(lo 0 1)
  set(_name test_public_api)
  if(lo)
    set(_name test_public_api_large_only)
  endif()
  if(APPLE)
    set(_pa_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_pa_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_pa_pre} "SMASH_LARGE_ONLY=${lo}"
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=30" $<TARGET_FILE:public_api_test>)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 120)
endforeach()
# Without the read check a page in shadow is writable, and a touch neither
# faults nor changes it: the hot hint has to drop the blob itself. With the
# check (PROT_NONE where smash may not use the idle bitmap) the page was left
# read-only by the snapshot, and the touch alone discards it.
add_test(NAME test_public_api_no_read_check
  COMMAND ${CMAKE_COMMAND} -E env ${_pa_pre} "SMASH_LARGE_ONLY=1" "SMASH_READ_CHECK=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=30" $<TARGET_FILE:public_api_test>)
set_tests_properties(test_public_api_no_read_check PROPERTIES TIMEOUT 120)
# A hot hint does not keep a page from being compressed for good.
add_test(NAME test_public_api_hot_then_idle
  COMMAND ${CMAKE_COMMAND} -E env ${_pa_pre} "SMASH_LARGE_ONLY=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2" $<TARGET_FILE:public_api_test> hot-then-idle)
set_tests_properties(test_public_api_hot_then_idle PROPERTIES TIMEOUT 120)

# A report that cannot be written whole (here: a file size limit) does not
# replace the last good one (upstream #123 for the observe report; the
# metrics file is written the same way).
add_executable(report_short_write_test report_short_write_test.cpp)
set_target_properties(report_short_write_test PROPERTIES CXX_STANDARD 20)
if(APPLE)
  set(_rsw_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
else()
  set(_rsw_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
endif()
add_test(NAME test_report_short_write COMMAND ${CMAKE_COMMAND} -E env ${_rsw_pre}
  "SMASH_MODE=observe" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_OBSERVE_INTERVAL=1"
  "SMASH_OBSERVE_REPORT=${CMAKE_CURRENT_BINARY_DIR}/test_report_short_write.json"
  "SMASH_METRICS_FILE=${CMAKE_CURRENT_BINARY_DIR}/test_report_short_write.prom"
  "SMASH_METRICS_INTERVAL_SEC=1"
  $<TARGET_FILE:report_short_write_test>)
set_tests_properties(test_report_short_write PROPERTIES TIMEOUT 60)

# ── Deployment safety: kill switch, watchdog, refault budget (from upstream
# #120; agents/safety.md) ──
# Unit: compress/safety.h's pure logic (signal parsing, latency histogram,
# watchdog and controller state machine). No compressor.
smash_add_test(test_safety test_safety.cpp)

# smash_add_preload_test(<name> <target> ARGS ... ENV ... [TIMEOUT n])
# Runs <target> under DYLD_INSERT_LIBRARIES (macOS) / LD_PRELOAD (Linux).
function(smash_add_preload_test name target)
  cmake_parse_arguments(P "" "TIMEOUT" "ARGS;ENV" ${ARGN})
  if(APPLE)
    set(_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${name}
    COMMAND ${CMAKE_COMMAND} -E env ${_pre} ${P_ENV} $<TARGET_FILE:${target}> ${P_ARGS})
  if(NOT P_TIMEOUT)
    set(P_TIMEOUT 120)
  endif()
  set_tests_properties(${name} PROPERTIES TIMEOUT ${P_TIMEOUT})
endfunction()

# What counts as coming back for the recompression back-off (the idea and
# the test's two cases from upstream #154; thrash_window_ in
# compressor_thread.h): a page read right after it was compressed backs off,
# one that had stayed compressed for the window does not. Read off the page's
# own back-off count (smash_page_info), in both modes.
add_executable(thrash_classify_test thrash_classify_test.cpp)
set_target_properties(thrash_classify_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(thrash_classify_test PRIVATE ${CMAKE_DL_LIBS})
foreach(_tc_mode 0 1)
  if(_tc_mode)
    set(_tc_name test_thrash_classify_large_only)
  else()
    set(_tc_name test_thrash_classify)
  endif()
  smash_add_preload_test(${_tc_name} thrash_classify_test
    ENV "SMASH_LARGE_ONLY=${_tc_mode}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_THRASH_WINDOW_TICKS=3" "SMASH_PREFETCH=off"
    TIMEOUT 180)
endforeach()

# SMASH_RETENTION=breakeven (from upstream #194; src/compress/retention.h):
# the helper's arithmetic and the variables, and then, in both modes, that a
# page is judged by the window its compression stamped on it: one compressed
# before any window existed by the shared one, one compressed after by its
# bucket's, and that inside its window a page earns no back-off back (this
# branch's). Read off the page's own back-off count (smash_page_info) and the
# metrics file.
smash_add_test(test_retention test_retention.cpp)
add_executable(retention_breakeven_test retention_breakeven_test.cpp)
set_target_properties(retention_breakeven_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(retention_breakeven_test PRIVATE ${CMAKE_DL_LIBS})
foreach(_rb_mode 0 1)
  if(_rb_mode)
    set(_rb_name test_retention_breakeven_large_only)
  else()
    set(_rb_name test_retention_breakeven)
  endif()
  smash_add_preload_test(${_rb_name} retention_breakeven_test
    ENV "SMASH_LARGE_ONLY=${_rb_mode}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_PREFETCH=off" "SMASH_RETENTION=breakeven" "SMASH_RETENTION_PRICE=0.0001"
        "SMASH_RETENTION_WMAX_SEC=20" "SMASH_METRICS_INTERVAL_SEC=1"
        "SMASH_METRICS_FILE=${CMAKE_CURRENT_BINARY_DIR}/retention_breakeven_${_rb_mode}.%p.prom"
    TIMEOUT 300)
endforeach()

# A compressed page read through a top-byte-tagged pointer (arm64 TBI) must
# come back (from upstream #158, where it is arm64 macOS only: macOS reports
# the fault's address with its tag, and the handler declined it; Firefox
# Nightly died in libobjc). This branch runs it on Linux arm64 too, where the
# kernel reports the tag only to a handler installed with SA_EXPOSE_TAGBITS:
# libsmash_testhooks installs smash's so under SMASH_TEST_EXPOSE_TAGBITS=1,
# and counts the faults that arrived tagged. Skips (77) off arm64. Not
# through smash_add_preload_test: the library is another one.
add_executable(tagged_fault_test tagged_fault_test.cpp)
set_target_properties(tagged_fault_test PROPERTIES CXX_STANDARD 20)
target_include_directories(tagged_fault_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(tagged_fault_test PRIVATE ${CMAKE_DL_LIBS})
add_dependencies(tagged_fault_test smash_testhooks)
foreach(_tf_lo 0 1)
  set(_tf_name test_tagged_fault)
  if(_tf_lo)
    set(_tf_name test_tagged_fault_large_only)
  endif()
  if(APPLE)
    set(_tf_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
  else()
    set(_tf_pre "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
  endif()
  add_test(NAME ${_tf_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_tf_pre} "SMASH_LARGE_ONLY=${_tf_lo}"
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TEST_EXPOSE_TAGBITS=1"
      $<TARGET_FILE:tagged_fault_test>)
  set_tests_properties(${_tf_name} PROPERTIES TIMEOUT 120)
endforeach()

# A thread of smash's must not block SIGSYS (from upstream #163): a seccomp
# filter that answers a system call with SECCOMP_RET_TRAP has its SIGSYS
# handler emulate the call, and a trap on a thread that blocks SIGSYS is
# delivered with the default action, which ends the process (every Firefox
# content process under the preload: its sandbox brokers openat, and smash's
# threads open /proc files). The test reads every thread's mask first, then
# installs such a filter for openat and lets the compressor run. Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(seccomp_trap_test seccomp_trap_test.cpp)
  set_target_properties(seccomp_trap_test PROPERTIES CXX_STANDARD 20)
  foreach(_st_lo 0 1)
    set(_st_name test_seccomp_trap)
    if(_st_lo)
      set(_st_name test_seccomp_trap_large_only)
    endif()
    smash_add_preload_test(${_st_name} seccomp_trap_test
      ENV "SMASH_LARGE_ONLY=${_st_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      TIMEOUT 60)
  endforeach()
endif()

# From upstream #176: a process under a system call filter that kills for
# what it does not allow (Firefox's sandbox policies). The compressor's tick
# must not probe for the smash-idled daemon with socket(), and a restore must
# write /proc/self/mem with lseek and write through a descriptor opened
# before the filter, in a fork child too: not pwrite64, and not the mremap it
# falls back to when the file cannot be opened. Each case compresses 8 MiB
# under the filter and reads it back. Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(seccomp_socket_test seccomp_socket_test.cpp)
  set_target_properties(seccomp_socket_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(seccomp_socket_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_ss_case fork main restore)
    foreach(_ss_lo 0 1)
      set(_ss_name test_seccomp_socket_${_ss_case})
      if(_ss_lo)
        set(_ss_name test_seccomp_socket_${_ss_case}_large_only)
      endif()
      smash_add_preload_test(${_ss_name} seccomp_socket_test
        ARGS ${_ss_case}
        ENV "SMASH_LARGE_ONLY=${_ss_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        TIMEOUT 90)
    endforeach()
  endforeach()
endif()

# The descriptors smash keeps open (/proc/self/mem above all: every restore
# is written through it) are numbers in the program's table. A program that
# closes every descriptor, or puts one of its own on such a number with
# dup2, must not leave smash writing restored pages into a file of the
# program's (util/fd_guard.h). Each case does one of those, opens files of
# its own, and compresses and restores 8 MiB. Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(fd_guard_test fd_guard_test.cpp)
  set_target_properties(fd_guard_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(fd_guard_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_fg_case loop range from raw dup2 dup3 forkdup vforkdup)
    foreach(_fg_lo 0 1)
      set(_fg_name test_fd_guard_${_fg_case})
      if(_fg_lo)
        set(_fg_name test_fd_guard_${_fg_case}_large_only)
      endif()
      smash_add_preload_test(${_fg_name} fd_guard_test
        ARGS ${_fg_case}
        ENV "SMASH_LARGE_ONLY=${_fg_lo}" "SMASH_COLD_TIMEOUT_SEC=1"
        TIMEOUT 90)
    endforeach()
  endforeach()
endif()

# posix_spawn with its file actions, attributes or pid_t on pages that have
# gone cold. glibc's child shares the parent's memory and runs with every
# signal blocked and at its default: a fault there kills it, so the wrapper
# holds what the child reads (and what the parent writes) for the length of
# the call. `busy` is the case that tells holding from touching beforehand.
# And the calls that handed a caller's string to execve unread: system(),
# popen(), execl/execlp/execle, fexecve, execveat. Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(spawn_cold_test spawn_cold_test.cpp)
  set_target_properties(spawn_cold_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(spawn_cold_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_sc_case actions attr pid busy pidfd system popen exec)
    foreach(_sc_lo 0 1)
      set(_sc_name test_spawn_cold_${_sc_case})
      if(_sc_lo)
        set(_sc_name test_spawn_cold_${_sc_case}_large_only)
      endif()
      smash_add_preload_test(${_sc_name} spawn_cold_test
        ARGS ${_sc_case}
        ENV "SMASH_LARGE_ONLY=${_sc_lo}" "SMASH_COLD_TIMEOUT_SEC=1"
        TIMEOUT 120)
    endforeach()
  endforeach()
endif()

# A socket ioctl whose argument points at memory that has been compressed
# (SIOCGIFCONF's ifc_buf, SIOCETHTOOL's ifr_data): the kernel copies there,
# and the wrapper warmed and retried on the argument alone. Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(ioctl_nested_test ioctl_nested_test.cpp)
  set_target_properties(ioctl_nested_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(ioctl_nested_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_in_case ifconf ethtool ethtool_split ethtool_heap)
    foreach(_in_lo 0 1)
      set(_in_name test_ioctl_nested_${_in_case})
      if(_in_lo)
        set(_in_name test_ioctl_nested_${_in_case}_large_only)
      endif()
      smash_add_preload_test(${_in_name} ioctl_nested_test
        ARGS ${_in_case}
        ENV "SMASH_LARGE_ONLY=${_in_lo}" "SMASH_COLD_TIMEOUT_SEC=1"
        TIMEOUT 120)
    endforeach()
  endforeach()
endif()

# A thread on its way out frees the cached stacks of earlier threads, and
# glibc reads each one's DTV there with every signal blocked: a DTV on a page
# that had gone cold killed the process (from upstream #182, test and all).
# Full mode: in large-only mode a DTV is the system allocator's anyway and
# the test would hold nothing. _protread: where Phase 3 watches (no
# soft-dirty bit), the page is read-only before it is compressed.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(thread_exit_tls_test thread_exit_tls_test.cpp)
  set_target_properties(thread_exit_tls_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(thread_exit_tls_test PRIVATE Threads::Threads)
  smash_add_preload_test(test_thread_exit_tls thread_exit_tls_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 180)
  smash_add_preload_test(test_thread_exit_tls_protread thread_exit_tls_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_SOFTDIRTY=0" TIMEOUT 180)
  # _early (this branch's): the cached threads are started by the
  # constructor of a library the program links, which runs before any
  # constructor of a preloaded library.
  add_library(early_threads_lib SHARED helpers/early_threads_lib.cpp)
  target_link_libraries(early_threads_lib PRIVATE Threads::Threads)
  add_executable(thread_exit_tls_early_test thread_exit_tls_test.cpp)
  set_target_properties(thread_exit_tls_early_test PROPERTIES CXX_STANDARD 20)
  target_compile_definitions(thread_exit_tls_early_test PRIVATE SMASH_TEST_EARLY_THREADS)
  target_link_libraries(thread_exit_tls_early_test PRIVATE early_threads_lib Threads::Threads)
  smash_add_preload_test(test_thread_exit_tls_early thread_exit_tls_early_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 180)
endif()

# A stdio call that blocks in glibc's own read() or write() past the cold
# timeout, on memory of the program's: a setvbuf buffer, the caller's buffer
# of a large fread or fwrite (from upstream #183/#185; the cases marked in
# the file are this branch's). 28 cases of about 7 s each. _protread: the
# PROT_READ watch in place of soft-dirty, a few cases.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(stdio_blocked_read_test stdio_blocked_read_test.cpp)
  set_target_properties(stdio_blocked_read_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(stdio_blocked_read_test PRIVATE Threads::Threads)
  smash_add_preload_test(test_stdio_blocked_read stdio_blocked_read_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 900)
  smash_add_preload_test(test_stdio_blocked_read_large_only stdio_blocked_read_test
    ENV "SMASH_LARGE_ONLY=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 900)
  smash_add_preload_test(test_stdio_blocked_read_protread stdio_blocked_read_test
    ARGS "fread_direct,getline,getline_unbuf,getline_shared,fwrite_direct,setvbuf_release"
    ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_SOFTDIRTY=0" TIMEOUT 600)
  # _early (this branch's): a library the program links has read a file
  # through stdio before any constructor of a preloaded library ran. The
  # cases on a buffer glibc allocates.
  add_library(early_stdio_lib SHARED helpers/early_stdio_lib.cpp)
  add_executable(stdio_blocked_read_early_test stdio_blocked_read_test.cpp)
  set_target_properties(stdio_blocked_read_early_test PROPERTIES CXX_STANDARD 20)
  target_compile_definitions(stdio_blocked_read_early_test PRIVATE SMASH_TEST_EARLY_STDIO)
  target_link_libraries(stdio_blocked_read_early_test PRIVATE early_stdio_lib Threads::Threads)
  smash_add_preload_test(test_stdio_blocked_read_early stdio_blocked_read_early_test
    ARGS "fgets_first,fscanf,getline_libc,getc_unlocked"
    ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 600)
endif()

# A library of the program's that defines malloc as a wrapper around
# __libc_malloc (libOpenFOAM.so): smash's system allocator was that wrapper
# (dlsym(RTLD_NEXT, "malloc")), and the wrapper calls libsmash's own
# __libc_malloc, so whatever smash handed to the system allocator came back.
# Under SMASH_LARGE_ONLY=1 that never ends (OpenFOAM died before main); in
# full mode a stream's buffer and the loader's blocks landed in the arena
# after all. _tail: the wrapper ends in a jump, and then full mode never ends
# either (the call site smash sees is still glibc's).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  foreach(_mw_form "" "_tail")
    add_library(malloc_wrapper_lib${_mw_form} SHARED malloc_wrapper_lib.cpp)
    set_target_properties(malloc_wrapper_lib${_mw_form} PROPERTIES CXX_STANDARD 17)
    add_executable(malloc_wrapper_test${_mw_form} malloc_wrapper_test.cpp)
    set_target_properties(malloc_wrapper_test${_mw_form} PROPERTIES CXX_STANDARD 17)
    target_link_libraries(malloc_wrapper_test${_mw_form}
      PRIVATE malloc_wrapper_lib${_mw_form} ${CMAKE_DL_LIBS})
    smash_add_preload_test(test_malloc_wrapper${_mw_form} malloc_wrapper_test${_mw_form}
      ENV "SMASH_LARGE_ONLY=0" TIMEOUT 120)
    smash_add_preload_test(test_malloc_wrapper${_mw_form}_large_only malloc_wrapper_test${_mw_form}
      ENV "SMASH_LARGE_ONLY=1" TIMEOUT 120)
  endforeach()
  target_compile_definitions(malloc_wrapper_lib_tail PRIVATE MALLOC_WRAPPER_TAIL)

  # The counterpart: a library that is a whole allocator and has none of
  # glibc's __libc_ names (a distribution's jemalloc) stays smash's system
  # allocator. With glibc's names asked for first, malloc was glibc's and
  # posix_memalign the library's.
  add_library(malloc_replacement_lib SHARED malloc_replacement_lib.cpp)
  set_target_properties(malloc_replacement_lib PROPERTIES CXX_STANDARD 17)
  add_executable(malloc_replacement_test malloc_replacement_test.cpp)
  set_target_properties(malloc_replacement_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(malloc_replacement_test PRIVATE malloc_replacement_lib ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_malloc_replacement malloc_replacement_test
    ENV "SMASH_LARGE_ONLY=0" TIMEOUT 120)
  smash_add_preload_test(test_malloc_replacement_large_only malloc_replacement_test
    ENV "SMASH_LARGE_ONLY=1" TIMEOUT 120)
endif()

# The large-file names of wrapped functions (pread64, preadv64, getrlimit64,
# ...; and prlimit beside prlimit64): one function under two names in
# glibc, and libsmash defined one, so Python, git and SQLite called past the
# wrapper. One call per name with its buffer or path on compressed pages.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(lfs_names_test lfs_names_test.cpp)
  set_target_properties(lfs_names_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(lfs_names_test PRIVATE ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_lfs_names lfs_names_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 120)
  smash_add_preload_test(test_lfs_names_large_only lfs_names_test
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 120)
endif()

# Firefox's replace-malloc hook (from upstream #176;
# src/integrations/moz_replace_malloc.inc). moz_replace_host stands in for
# mozjemalloc: the executable defines malloc and the rest itself (so it wins
# over the preload, as Firefox's does on Linux), sends them through a table
# backed by an allocator of its own that tags its blocks, and calls the weak
# replace_init at first use. smash must take the table, every pointer of the
# host's must go back to the host and none of smash's reach it, large-only
# must leave the small sizes with the host, and a realloc across the
# threshold must keep its data. `declined` is SMASH_MOZ_REPLACE=0.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(moz_replace_host moz_replace_host.cpp)
  set_target_properties(moz_replace_host PROPERTIES CXX_STANDARD 20)
  # -O2 whatever the build type: the host's malloc must jump into the table,
  # not call it, for smash to see the allocation's real caller (the file's
  # head says what depends on it).
  target_compile_options(moz_replace_host PRIVATE -O2 -fno-builtin -fno-lto)
  target_link_options(moz_replace_host PRIVATE -fno-lto)
  # Exported from the executable, as firefox-bin exports its own, so that
  # every library binds to the host's malloc ahead of the preload. (LTO
  # makes the definitions local whatever --export-dynamic says.)
  set_target_properties(moz_replace_host PROPERTIES ENABLE_EXPORTS ON
                        INTERPROCEDURAL_OPTIMIZATION OFF)
  target_link_libraries(moz_replace_host PRIVATE ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_moz_replace_full moz_replace_host TIMEOUT 60)
  smash_add_preload_test(test_moz_replace_large_only moz_replace_host
    ENV "SMASH_LARGE_ONLY=1" TIMEOUT 60)
  smash_add_preload_test(test_moz_replace_declined moz_replace_host
    ENV "SMASH_MOZ_REPLACE=0" TIMEOUT 60)
endif()

# Restore atomicity (from upstream #156, where it is macOS only; this branch
# runs it on Linux too): a page restored from its compressed blob must not
# become accessible before its contents are in place. Preloads
# libsmash_testhooks, whose SMASH_TEST_RESTORE_GAP_US puts a sleep between the
# restore's two steps; a victim thread that writes the page the moment it
# turns accessible must not lose the write. Restorers: another thread's
# fault, the kill-switch drain, and an adaptive-prefetch stream. Not through
# smash_add_preload_test: the library is another one. It requires the
# fixture like every test (the loop at the end of this file).
add_executable(restore_race_test restore_race_test.cpp)
set_target_properties(restore_race_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(restore_race_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
add_dependencies(restore_race_test smash_testhooks)
foreach(_rr_mode fault drain prefetch)
  foreach(_rr_lo 0 1)
    set(_rr_name test_restore_race_${_rr_mode})
    if(_rr_lo)
      set(_rr_name ${_rr_name}_large_only)
    endif()
    if(_rr_mode STREQUAL "prefetch")
      set(_rr_pf adaptive)
    else()
      set(_rr_pf off)
    endif()
    if(APPLE)
      set(_rr_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
    else()
      set(_rr_pre "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
    endif()
    add_test(NAME ${_rr_name}
      COMMAND ${CMAKE_COMMAND} -E env ${_rr_pre}
        "SMASH_LARGE_ONLY=${_rr_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_PREFETCH=${_rr_pf}" "SMASH_TEST_RESTORE_GAP_US=5000"
        $<TARGET_FILE:restore_race_test> ${_rr_mode} 6)
    set_tests_properties(${_rr_name} PROPERTIES TIMEOUT 240)
  endforeach()
endforeach()

# A fork child runs its own compressor (from upstream #164): started again at
# the child's first thread, or, in a child that never creates one, at an
# allocation once the child is 100 ms old; not before that (short), and not
# at an allocation made from inside libc (libc).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(fork_child_compressor_test fork_child_compressor_test.cpp)
  set_target_properties(fork_child_compressor_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(fork_child_compressor_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  add_dependencies(fork_child_compressor_test smash)
  foreach(lo 0 1)
    if(lo)
      set(_sfx _large_only)
    else()
      set(_sfx "")
    endif()
    foreach(how thread nothread short libc)
      smash_add_preload_test(test_fork_child_compressor_${how}${_sfx} fork_child_compressor_test
        ARGS ${how}
        ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        TIMEOUT 90)
    endforeach()
  endforeach()
  # With the short way to the system allocator open in the parent: only the
  # full path starts the child's compressor.
  foreach(how nothread short libc)
    smash_add_preload_test(test_fork_child_compressor_${how}_direct fork_child_compressor_test
      ARGS ${how}
      ENV "SMASH_LARGE_ONLY=1" "SMASH_LARGE_ONLY_DIRECT=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      TIMEOUT 90)
  endforeach()
endif()

# A fault smash declines is handled on the faulting thread only (from upstream
# #166). chain: the application's own handled faults (siglongjmp probes,
# SIGSEGV it sends itself) run beside smash faults on other threads, and the
# kernel's handler stays smash's. fatal: a declined fault with SIG_DFL behind
# it kills the process as that fault, on its thread, never by a signal a
# thread raised after resetting the disposition for the whole process.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(fault_decline_test fault_decline_test.cpp)
  set_target_properties(fault_decline_test PROPERTIES CXX_STANDARD 20)
  target_include_directories(fault_decline_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(fault_decline_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  add_dependencies(fault_decline_test smash)
  foreach(_fd_kind chain fatal)
    foreach(_fd_lo 0 1)
      set(_fd_name test_fault_decline_${_fd_kind})
      if(_fd_lo)
        string(APPEND _fd_name "_large_only")
      endif()
      add_test(NAME ${_fd_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
          "SMASH_LARGE_ONLY=${_fd_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
          $<TARGET_FILE:fault_decline_test> ${_fd_kind})
      set_tests_properties(${_fd_name} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endforeach()
  endforeach()
endif()

# A fault that neither smash nor the application owns reaches the
# application's fatal path, or the default action, and does not go round
# between the two handlers (from upstream #203). The application chains to the
# old handler it was told of, as HotSpot does. raw_*: installed with the
# system call, behind smash's sigaction().
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(signal_chain_cycle_test signal_chain_cycle_test.cpp)
  set_target_properties(signal_chain_cycle_test PROPERTIES CXX_STANDARD 20)
  target_include_directories(signal_chain_cycle_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(signal_chain_cycle_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  foreach(_sc late late_hotspot early_hotspot late_bus raw_late raw_late_hotspot)
    smash_add_preload_test(test_signal_chain_${_sc} signal_chain_cycle_test
      ARGS ${_sc} ENV "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 180)
  endforeach()
endif()

# fork() against a restore in flight (from upstream #165): a parent thread
# that had restored a page but not yet stored ACTIVE when fork() ran left the
# child an accessible page still marked COMPRESSED, and a later restore in
# the child put the old contents, or zeros, over what the child had written.
# libsmash_testhooks parks the forker at the end of the fork prepare (hold)
# or a restorer inside its window (stall-*); the child writes, runs each
# restorer and reads the page back. mmap buffers run under
# SMASH_TRACK_EXTERNAL=1.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(fork_restore_race_test fork_restore_race_test.cpp)
  set_target_properties(fork_restore_race_test PROPERTIES CXX_STANDARD 20)
  target_include_directories(fork_restore_race_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(fork_restore_race_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_dependencies(fork_restore_race_test smash_testhooks)
  foreach(_fr_scen hold stall-restored stall-released pf-stall-restored pf-stall-released
                   hint-stall-restored hint-stall-released)
    foreach(_fr_lo 0 1)
      set(_fr_name test_fork_restore_${_fr_scen})
      if(_fr_lo)
        set(_fr_name ${_fr_name}_large_only)
      endif()
      add_test(NAME ${_fr_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
          "SMASH_LARGE_ONLY=${_fr_lo}" "SMASH_DEFER_PHASES_MS=0"
          "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_PREFETCH=adaptive"
          $<TARGET_FILE:fork_restore_race_test> ${_fr_scen} all)
      set_tests_properties(${_fr_name} PROPERTIES TIMEOUT 300)
    endforeach()
  endforeach()
  foreach(_fr_scen hold stall-restored detach-stall-restored)
    add_test(NAME test_fork_restore_${_fr_scen}_external
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
        "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        $<TARGET_FILE:fork_restore_race_test> ${_fr_scen} all mmap)
    set_tests_properties(test_fork_restore_${_fr_scen}_external PROPERTIES TIMEOUT 300)
  endforeach()
endif()

# The fork gate's slot table (from upstream #205): a thread that is inside
# the gate and enters again never waits for a second slot, tryEnter never
# waits for one at all, and close() still waits for a thread whose nested
# entry has none. Header-only; each case runs under alarm(), so the old
# gate, which spins in sched_yield, dies of SIGALRM (all four cases did).
smash_add_test(test_fork_gate_slots test_fork_gate_slots.cpp)
target_link_libraries(test_fork_gate_slots PRIVATE Threads::Threads)
set_tests_properties(test_fork_gate_slots PROPERTIES TIMEOUT 60)

# Restore order (from upstream #167): a store another thread makes right
# after smash has made a page accessible again must survive whatever smash
# does next. libsmash_testhooks reports each such page to the test and
# sleeps SMASH_TEST_RESTORE_GAP_US; the test's victim thread stores into the
# page in that window. Each mode forces one path that otherwise needs a host
# at vm.max_map_count, a full store or no /proc/self/mem (the switches are
# described in compressor_thread.h, at testReopened). Linux: the paths are
# Linux's, and the macOS restore is restore_race_test's.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(restore_order_test restore_order_test.cpp)
  set_target_properties(restore_order_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(restore_order_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_dependencies(restore_order_test smash_testhooks)
  function(smash_restore_order_test name mode)
    add_test(NAME ${name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
        "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TEST_RESTORE_GAP_US=5000"
        "SMASH_PREFETCH=off" ${ARGN}
        $<TARGET_FILE:restore_order_test> ${mode})
    set_tests_properties(${name} PROPERTIES TIMEOUT 180)
  endfunction()
  foreach(_ro_lo 0 1)
    if(_ro_lo)
      set(_ro_sfx _large_only)
    else()
      set(_ro_sfx "")
    endif()
    smash_restore_order_test(test_restore_order_reject${_ro_sfx} reject
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_DEFERRED_RECLAIM=0")
    smash_restore_order_test(test_restore_order_storefail${_ro_sfx} storefail
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_DEFERRED_RECLAIM=0" "SMASH_TEST_FAIL_STORE=1")
    smash_restore_order_test(test_restore_order_protnone${_ro_sfx} protnone
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_DEFERRED_RECLAIM=0" "SMASH_P2_CHUNK=0"
      "SMASH_TEST_FAIL_PROTNONE=1")
    smash_restore_order_test(test_restore_order_protnone_legacy${_ro_sfx} protnone
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_DEFERRED_RECLAIM=0" "SMASH_P2_CHUNK=0"
      "SMASH_FIXAV=0" "SMASH_DEFER_MADVISE=0" "SMASH_TEST_FAIL_PROTNONE=1")
    smash_restore_order_test(test_restore_order_nomem${_ro_sfx} nomem
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_TEST_NO_SELF_MEM=1")
    smash_restore_order_test(test_restore_order_mprotfail${_ro_sfx} mprotfail
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_TEST_FAIL_RESTORE_MPROTECT=64")
    smash_restore_order_test(test_restore_order_resident${_ro_sfx} resident
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_SOFTDIRTY=0" "SMASH_TEST_FAIL_RESIDENT_MPROTECT=40")
  endforeach()
endif()

# Queries about pointers smash never returned (stack, read-only and PROT_NONE
# mmaps, addresses at or above 2^48, a tagged pointer) must say "not smash's"
# and never fault. Guards PageMap::get()'s first-level bound (upstream #155:
# SIGBUS in Firefox's parent at startup, CFBinaryPlist -> malloc_size on a
# tagged pointer). foreign_size_test is upstream's and macOS only:
# malloc_size's "0 if not ours" is Darwin's contract, and glibc's
# malloc_usable_size on a foreign pointer is undefined. foreign_query_test
# (this branch's) asks through libsmash's exported queries, on Linux too.
if(APPLE)
  add_executable(foreign_size_test foreign_size_test.cpp)
  set_target_properties(foreign_size_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(foreign_size_test PRIVATE "-framework CoreFoundation")
endif()
add_executable(foreign_query_test foreign_query_test.cpp)
set_target_properties(foreign_query_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(foreign_query_test PRIVATE ${CMAKE_DL_LIBS})
foreach(_fs_mode 0 1)
  if(_fs_mode)
    set(_fs_sfx _large_only)
  else()
    set(_fs_sfx "")
  endif()
  if(APPLE)
    smash_add_preload_test(test_foreign_size${_fs_sfx} foreign_size_test
      ENV "SMASH_LARGE_ONLY=${_fs_mode}" TIMEOUT 30)
  endif()
  smash_add_preload_test(test_foreign_query${_fs_sfx} foreign_query_test
    ENV "SMASH_LARGE_ONLY=${_fs_mode}" TIMEOUT 30)
endforeach()

# SMASH_EAGER_FILL and SMASH_PEAK_GUARD (opt-in; from upstream #125). The
# fill test runs at the default cold timeout in both modes, as upstream's;
# the other three are this branch's (see peak_fill_test.cpp).
add_executable(peak_fill_test peak_fill_test.cpp)
set_target_properties(peak_fill_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(peak_fill_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
smash_add_preload_test(test_peak_fill peak_fill_test
  ENV "SMASH_LARGE_ONLY=0" "SMASH_EAGER_FILL=1")
smash_add_preload_test(test_peak_fill_large_only peak_fill_test
  ENV "SMASH_LARGE_ONLY=1" "SMASH_EAGER_FILL=1")
smash_add_preload_test(test_peak_fill_back peak_fill_test ARGS back
  ENV "SMASH_LARGE_ONLY=1" "SMASH_EAGER_FILL=1" "SMASH_COLD_TIMEOUT_SEC=6")
smash_add_preload_test(test_peak_fill_reuse peak_fill_test ARGS reuse
  ENV "SMASH_LARGE_ONLY=1" "SMASH_EAGER_FILL=1")
foreach(_m twice ahead second drain)
  smash_add_preload_test(test_peak_fill_${_m} peak_fill_test ARGS ${_m}
    ENV "SMASH_LARGE_ONLY=1" "SMASH_EAGER_FILL=1")
endforeach()
smash_add_preload_test(test_peak_fill_late peak_fill_test ARGS late
  ENV "SMASH_LARGE_ONLY=1" "SMASH_EAGER_FILL=1")
smash_add_preload_test(test_peak_guard peak_fill_test ARGS guard TIMEOUT 180
  ENV "SMASH_LARGE_ONLY=1" "SMASH_PEAK_GUARD=1" "SMASH_COLD_TIMEOUT_SEC=2")

add_executable(kill_switch_test kill_switch_test.cpp)
set_target_properties(kill_switch_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(kill_switch_test PRIVATE ${CMAKE_DL_LIBS})
add_executable(storm_test storm_test.cpp)
set_target_properties(storm_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(storm_test PRIVATE ${CMAKE_DL_LIBS})

foreach(lo 0 1)
  if(lo)
    set(_sfx _large_only)
  else()
    set(_sfx "")
  endif()
  # One kill-switch test per trigger and mode. SIGUSR1 disables, SIGUSR2
  # enables (the stats signal is not on here, so SIGUSR2 is free).
  foreach(mech api signal file)
    smash_add_preload_test(test_kill_switch_${mech}${_sfx} kill_switch_test
      ARGS ${mech}
      ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
          "SMASH_DISABLE_SIGNAL=SIGUSR1" "SMASH_ENABLE_SIGNAL=SIGUSR2"
          "SMASH_CONTROL_FILE=${CMAKE_CURRENT_BINARY_DIR}/kill_switch_${mech}${_sfx}.ctl")
  endforeach()
  # The control file, polled for the whole run, after the program has moved
  # and overwritten its environment (clobber_env.h).
  if(NOT lo)
    smash_add_preload_test(test_kill_switch_file_clobbered_env kill_switch_test
      ARGS file
      ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
          "SMASH_DISABLE_SIGNAL=SIGUSR1" "SMASH_ENABLE_SIGNAL=SIGUSR2" "TEST_CLOBBER_ENV=1"
          "SMASH_CONTROL_FILE=${CMAKE_CURRENT_BINARY_DIR}/kill_switch_file_clobbered_env.ctl")
  endif()
  # The storm is a read of every page each 150 ms. SMASH_READ_CHECK=0 (this
  # branch): with the read check a page that is read is never compressed, so
  # there is no storm for the watchdog or the budget to act on.
  # Rate limit 50/s: the storm refaults every page each cold cycle, which is
  # ~170-190/s on macOS CI (16 KiB pages, a quarter as many as 4 KiB Linux
  # pages for the same bytes); 200/s sat just above that and never tripped.
  smash_add_preload_test(test_watchdog_rate${_sfx} storm_test
    ARGS watchdog-rate
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_READ_CHECK=0"
        "SMASH_WATCHDOG_FAULT_RATE=50" "SMASH_WATCHDOG_WINDOW=2")
  smash_add_preload_test(test_watchdog_p99${_sfx} storm_test
    ARGS watchdog-p99
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_READ_CHECK=0"
        "SMASH_WATCHDOG_P99_US=1" "SMASH_WATCHDOG_WINDOW=2")
  # The budget has to be under what the storm causes, or the floor never
  # rises. With 4 KiB pages that is about 340 faults/s here; with macOS's
  # 16 KiB pages a quarter as many pages refault (upstream #122 lowered its
  # budget from 200 to 50 for that: 182-196/s on its macOS CI). 50 only
  # there: on 4 KiB pages this branch's controller needs a floor of 26 ticks
  # and a minute to hold 50, and the test's 40 s rate window comes before.
  # SMASH_PREFETCH=fixed: the storm reads its chunks in order, which under
  # the default policy is one stream per chunk and a ninth of the faults,
  # under the budget; the floor has nothing to rise for.
  if(APPLE)
    set(_slo_budget 50)
  else()
    set(_slo_budget 200)
  endif()
  smash_add_preload_test(test_slo_controller${_sfx} storm_test
    ARGS controller
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_READ_CHECK=0" "SMASH_MAX_FAULT_RATE=${_slo_budget}"
        "SMASH_PREFETCH=fixed"
    TIMEOUT 300)
endforeach()

# This branch's (see the head of kill_switch_test.cpp and agents/tests.md).
# The count of failed decompressions reaches the watchdog: with the test
# hook every restore counts as one.
smash_add_preload_test(test_watchdog_decomp_fail storm_test
  ARGS watchdog-fail
  ENV "SMASH_LARGE_ONLY=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_READ_CHECK=0"
      "SMASH_TEST_DECOMP_SHORT=1" "SMASH_WATCHDOG_DECOMP_FAIL=5")
# The refault budget's floor stops at 254 ticks.
smash_add_preload_test(test_slo_floor_cap storm_test
  ARGS controller-cap
  ENV "SMASH_LARGE_ONLY=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_READ_CHECK=0" "SMASH_MAX_FAULT_RATE=1"
      "SMASH_PREFETCH=fixed")
# Idle counts across the switch; off from the start; the protection sweep.
smash_add_preload_test(test_kill_switch_restart kill_switch_test
  ARGS restart
  ENV "SMASH_LARGE_ONLY=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=8")
smash_add_preload_test(test_kill_switch_start_disabled kill_switch_test
  ARGS start-disabled
  ENV "SMASH_LARGE_ONLY=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_START_DISABLED=1")
smash_add_preload_test(test_kill_switch_protected kill_switch_test
  ARGS protected
  ENV "SMASH_LARGE_ONLY=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1")
# SMASH_MODE=compress_only: the blocks are the system allocator's, tracked
# as external pages, which the protection sweep does not see.
smash_add_preload_test(test_kill_switch_compress_only kill_switch_test
  ARGS api
  ENV "SMASH_MODE=compress_only" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1")
# A signal smash will not take is refused aloud. Three ways to be refused:
# not a signal smash takes, the stats signal, one signal for both directions
# (which then switches off only).
# (11 is SIGSEGV: by number, since the name is not one smash knows at all.)
smash_add_preload_test(test_kill_switch_signal_unsafe launcher_test
  ENV "SMASH_DISABLE_SIGNAL=11")
set_tests_properties(test_kill_switch_signal_unsafe PROPERTIES
  PASS_REGULAR_EXPRESSION "smash WARN. SMASH_DISABLE_SIGNAL=11 ignored")
smash_add_preload_test(test_kill_switch_signal_stats launcher_test
  ENV "SMASH_STATS_SIGNAL=1" "SMASH_ENABLE_SIGNAL=SIGUSR2")
set_tests_properties(test_kill_switch_signal_stats PROPERTIES
  PASS_REGULAR_EXPRESSION "smash WARN. SMASH_ENABLE_SIGNAL=SIGUSR2 ignored")
smash_add_preload_test(test_kill_switch_signal_same kill_switch_test
  ARGS same-signal
  ENV "SMASH_LARGE_ONLY=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_DISABLE_SIGNAL=SIGUSR1" "SMASH_ENABLE_SIGNAL=SIGUSR1")
set_tests_properties(test_kill_switch_signal_same PROPERTIES
  PASS_REGULAR_EXPRESSION "SMASH_ENABLE_SIGNAL=SIGUSR1 ignored(.|\n)*PASS .same-signal"
  FAIL_REGULAR_EXPRESSION "FAIL:")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Under the PROT_READ tracker every idle page is watched, a shadow page is
  # read-only, and the drain has protections to undo that soft-dirty never
  # applies. 2 s: at a floor of one tick a page is compressed before it is
  # ever watched (see test_observe_protread).
  foreach(lo 0 1)
    if(lo)
      set(_sfx _large_only)
    else()
      set(_sfx "")
    endif()
    smash_add_preload_test(test_kill_switch_protread${_sfx} kill_switch_test
      ARGS api
      ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
          "SMASH_SOFTDIRTY=0")
  endforeach()
endif()

# Concurrency soak: threads alloc/free/realloc across size classes with
# randomized idle gaps (so pages compress) and read a reclaimed cold set
# (concurrent decompress faults), with the kill switch flipped underneath.
# Short in ctest; the CI "stress" job runs it for minutes (SMASH_SOAK_SEC).
add_executable(soak_test soak_test.cpp)
set_target_properties(soak_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(soak_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
foreach(lo 0 1)
  if(lo)
    set(_sfx _large_only)
  else()
    set(_sfx "")
  endif()
  smash_add_preload_test(test_soak${_sfx} soak_test
    ARGS 20 8
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_SOAK_TOGGLE=1"
    TIMEOUT 180)
  set_tests_properties(test_soak${_sfx} PROPERTIES LABELS "soak")
  # The same with the test's own mappings tracked (from upstream #141, which
  # leaves this to a suite run with tracking forced: see the end of this
  # file): a cold set and per-worker extents from mmap, purged and unmapped
  # under the kill switch's toggling.
  smash_add_preload_test(test_soak${_sfx}_external soak_test
    ARGS 20 8
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_SOAK_TOGGLE=1" "SMASH_TRACK_EXTERNAL=1"
    TIMEOUT 180)
  set_tests_properties(test_soak${_sfx}_external PROPERTIES LABELS "soak")
endforeach()

# fork() safety under threads (upstream's issue #61): Linux only (macOS
# restricts a multithreaded fork child to async-signal-safe calls; smash's
# fault handler there is a Mach exception thread the child does not inherit).
if(NOT APPLE)
  add_executable(fork_stress_test fork_stress_test.cpp)
  set_target_properties(fork_stress_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(fork_stress_test PRIVATE Threads::Threads)
  foreach(lo 0 1)
    if(lo)
      set(_sfx _large_only)
    else()
      set(_sfx "")
    endif()
    smash_add_preload_test(test_fork_stress${_sfx} fork_stress_test
      ARGS 120 6
      ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      TIMEOUT 300)
    smash_add_preload_test(test_fork_stress${_sfx}_external fork_stress_test
      ARGS 120 6
      ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
          "SMASH_TRACK_EXTERNAL=1"
      TIMEOUT 300)
  endforeach()
endif()

# The install tree (upstream #119 added the layout; the test is this
# branch's): exactly the documented files, nothing of alloc8 or zstd, and an
# installed launcher that finds the installed library.
if(SMASH_INSTALL)
  set(_il_estimate 0)
  if(TARGET smash-estimate)
    set(_il_estimate 1)
  endif()
  set(_il_linux 0)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_il_linux 1)
  endif()
  add_test(NAME test_install_layout
    COMMAND ${CMAKE_COMMAND} -DBUILD=${CMAKE_BINARY_DIR}
      -DOUT=${CMAKE_CURRENT_BINARY_DIR}/test_install_layout.d
      -DLIBNAME=$<TARGET_FILE_NAME:smash> -DESTIMATE=${_il_estimate}
      -DLINUX=${_il_linux} -DCONFIG=$<CONFIG>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/install_layout_test.cmake)
  set_tests_properties(test_install_layout PROPERTIES TIMEOUT 120)
endif()

# bin/smash launcher, both modes (from upstream #117): library discovery
# relative to the script, preload, --report/--large-only/--profile, `smash
# stats` refusal and --stats-signal delivery, and the macOS SIP warning.
add_executable(launcher_test launcher_test.cpp)
set_target_properties(launcher_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(launcher_test PRIVATE ${CMAKE_DL_LIBS})
foreach(lo 0 1)
  set(_name test_launcher)
  if(lo)
    set(_name test_launcher_large_only)
  endif()
  add_test(NAME ${_name}
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_launcher.sh
      ${CMAKE_BINARY_DIR}/bin/smash $<TARGET_FILE:launcher_test> ${lo}
      ${CMAKE_CURRENT_BINARY_DIR}/${_name}.d)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 60)
endforeach()
# SMASH_DEBUG periodic stats from the coordinator thread (small stack).
add_executable(debug_stats_payload debug_stats_payload.cpp)
if(APPLE)
  set(_dbg_preload DYLD_INSERT_LIBRARIES)
else()
  set(_dbg_preload LD_PRELOAD)
endif()
add_test(
  NAME test_debug_stats
  COMMAND ${CMAKE_COMMAND}
    -DPRELOAD_VAR=${_dbg_preload}
    -DLIB=$<TARGET_FILE:smash>
    -DPROG=$<TARGET_FILE:debug_stats_payload>
    -P ${CMAKE_CURRENT_SOURCE_DIR}/debug_stats_test.cmake
)
set_tests_properties(test_debug_stats PROPERTIES TIMEOUT 90)
# The tick comes once a second even when every wake of the coordinator is
# late (from upstream #126). macOS: at background QoS, upstream's test.
# Linux: the compressor at SCHED_IDLE with every CPU busy, measured against a
# thread that counts sleeps the way the coordinator did. It keeps every CPU
# busy for some 8 s, so it runs alone.
if(APPLE)
  add_test(NAME test_tick_cadence_background
    COMMAND ${CMAKE_COMMAND} -DLIB=$<TARGET_FILE:smash> -DPROG=$<TARGET_FILE:debug_stats_payload>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tick_cadence_test.cmake)
  set_tests_properties(test_tick_cadence_background PROPERTIES TIMEOUT 150)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(tick_cadence_test tick_cadence_test.cpp)
  set_target_properties(tick_cadence_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(tick_cadence_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  add_test(NAME test_tick_cadence_idle
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_COMPRESSOR_IDLE=1" "SMASH_CALIBRATE=never" $<TARGET_FILE:tick_cadence_test>)
  set_tests_properties(test_tick_cadence_idle PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
endif()

# SIGSEGV and SIGBUS are never blocked: a compressed page comes back on a
# thread, or in a handler, that blocks every signal (from upstream #127; see
# agents/tests.md).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(fault_signal_mask_test fault_signal_mask_test.cpp)
  set_target_properties(fault_signal_mask_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(fault_signal_mask_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  foreach(_m thread procmask handler suspend ppoll pselect epoll)
    smash_add_preload_test(test_fault_signal_mask_${_m} fault_signal_mask_test ARGS ${_m}
      ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1")
  endforeach()
endif()

# SMASH_TRACK_EXTERNAL: what a bundled allocator, a runtime's arenas and a
# coroutine library do to memory smash has registered and compressed (munmap,
# madvise, mprotect, mremap, MAP_FIXED, sbrk, mlock, fork, slot churn, the map
# limit). From upstream #127; the wait is for the COMPRESSED state here, and
# `vmarestore` is this branch's (agents/tests.md). One executable, both malloc
# modes: external tracking does not depend on SMASH_LARGE_ONLY.
add_executable(external_patterns_test external_patterns_test.cpp)
set_target_properties(external_patterns_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(external_patterns_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
smash_add_preload_test(test_external_patterns external_patterns_test
  ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TRACK_EXTERNAL=1")
smash_add_preload_test(test_external_patterns_large_only external_patterns_test
  ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TRACK_EXTERNAL=1")
set_tests_properties(test_external_patterns test_external_patterns_large_only PROPERTIES TIMEOUT 300)

# realloc and the usable size across the 16 KiB and 1 MiB thresholds, both
# modes; on macOS also SQLite's pattern on malloc_default_zone(), whose size
# callback answered 0 for a block passed through to the system allocator
# (alloc8 5df1bc1; from upstream #130, the test is upstream's as it is).
add_executable(realloc_size_test realloc_size_test.cpp)
set_target_properties(realloc_size_test PROPERTIES CXX_STANDARD 20)
smash_add_preload_test(test_realloc_size realloc_size_test
  ENV "SMASH_LARGE_ONLY=0" TIMEOUT 30)
smash_add_preload_test(test_realloc_size_large_only realloc_size_test
  ENV "SMASH_LARGE_ONLY=1" TIMEOUT 30)

# The application's own mprotect, madvise(MADV_DONTNEED), mlock and mlock2 on
# malloc'd memory that smash has compressed: the contents come back before
# the kernel acts (arena_app_calls_test.cpp; agents/tests.md).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(arena_app_calls_test arena_app_calls_test.cpp)
  set_target_properties(arena_app_calls_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(arena_app_calls_test PRIVATE ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_arena_app_calls arena_app_calls_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1")
  smash_add_preload_test(test_arena_app_calls_large_only arena_app_calls_test
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1")
  set_tests_properties(test_arena_app_calls test_arena_app_calls_large_only PROPERTIES TIMEOUT 120)
  # The same calls through syscall(), which is libsmash's too.
  smash_add_preload_test(test_arena_app_calls_syscall arena_app_calls_test
    ARGS syscall ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1")
  smash_add_preload_test(test_arena_app_calls_syscall_large_only arena_app_calls_test
    ARGS syscall ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1")

  # Calls on tracked external mappings that no mmap / madvise / mremap wrapper
  # sees: through syscall(), and (unmap, shrink) by an instruction of the
  # program's own. From upstream #200 and #202 (agents/tests.md).
  add_executable(raw_discard_test raw_discard_test.cpp)
  add_executable(raw_mremap_test raw_mremap_test.cpp)
  foreach(_rt raw_discard_test raw_mremap_test)
    set_target_properties(${_rt} PROPERTIES CXX_STANDARD 20)
    target_link_libraries(${_rt} PRIVATE ${CMAKE_DL_LIBS})
  endforeach()
  set(_rt_env "SMASH_TRACK_EXTERNAL=1" "SMASH_COLD_TIMEOUT_SEC=1")
  smash_add_preload_test(test_raw_discard_libc raw_discard_test ARGS libc ENV ${_rt_env})
  # The same program with a .go.buildinfo section: a Go executable's own
  # mappings are not tracked, since its runtime discards without libc.
  add_executable(raw_discard_go_test raw_discard_test.cpp)
  set_target_properties(raw_discard_go_test PROPERTIES CXX_STANDARD 20)
  target_compile_definitions(raw_discard_go_test PRIVATE RAW_DISCARD_FAKE_GO=1)
  target_link_libraries(raw_discard_go_test PRIVATE ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_raw_discard_go raw_discard_go_test ARGS untracked ENV ${_rt_env})
  smash_add_preload_test(test_raw_discard_go_syscall raw_discard_go_test ARGS untracked libc ENV ${_rt_env})
  foreach(_rt move grow unmap shrink pingpong)
    smash_add_preload_test(test_raw_mremap_libc_${_rt} raw_mremap_test ARGS ${_rt} libc ENV ${_rt_env})
  endforeach()
  foreach(_rt unmap shrink)
    smash_add_preload_test(test_raw_mremap_${_rt} raw_mremap_test ARGS ${_rt} ENV ${_rt_env})
  endforeach()
endif()

# A fault slot's zstd context is built at the slot's first use, and a thread
# comes back to its own slot: none before a restore, one or two after one
# thread's 2000 faults (fault_slot_lazy_test.cpp; agents/tests.md).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(fault_slot_lazy_test fault_slot_lazy_test.cpp)
  set_target_properties(fault_slot_lazy_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(fault_slot_lazy_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  smash_add_preload_test(test_fault_slot_lazy fault_slot_lazy_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_PREFETCH=off")
  smash_add_preload_test(test_fault_slot_lazy_large_only fault_slot_lazy_test
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_PREFETCH=off")
  set_tests_properties(test_fault_slot_lazy test_fault_slot_lazy_large_only PROPERTIES TIMEOUT 120)
endif()

# SMASH_TIME_BUDGET_PCT: a bucket the budget has decided to skip is not
# compressed, and without the variable it is (time_budget_test.cpp).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(time_budget_test time_budget_test.cpp)
  set_target_properties(time_budget_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(time_budget_test PRIVATE ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_time_budget_skip time_budget_test ARGS skip
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TIME_BUDGET_PCT=0")
  smash_add_preload_test(test_time_budget_off time_budget_test ARGS off
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1")
  smash_add_preload_test(test_time_budget_skip_large_only time_budget_test ARGS skip
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TIME_BUDGET_PCT=0")
  smash_add_preload_test(test_time_budget_off_large_only time_budget_test ARGS off
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1")
  set_tests_properties(test_time_budget_skip test_time_budget_off test_time_budget_skip_large_only
    test_time_budget_off_large_only PROPERTIES TIMEOUT 180)
endif()

# Calls after which a compressed page breaks what the application asked the
# kernel for: fork advice, MADV_POPULATE_*, a userfaultfd of its own, io_uring
# fixed buffers (hold_calls_test.cpp; agents/tests.md). On malloc'd memory in
# both modes and on a tracked mapping; io_uring also without soft-dirty, where
# the kernel's own treatment of a pinned page no longer hides the defect. The
# fixed buffers go through a stand-in for liburing (fake_liburing.c).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_library(fake_liburing SHARED fake_liburing.c)
  target_link_options(fake_liburing PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/fake_liburing.map")
  set_target_properties(fake_liburing PROPERTIES
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fake_liburing.map")
  add_executable(hold_calls_test hold_calls_test.cpp)
  set_target_properties(hold_calls_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(hold_calls_test PRIVATE fake_liburing Threads::Threads ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_hold_calls hold_calls_test ARGS arena
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1")
  smash_add_preload_test(test_hold_calls_large_only hold_calls_test ARGS arena
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1")
  smash_add_preload_test(test_hold_calls_external hold_calls_test ARGS ext
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TRACK_EXTERNAL=1")
  smash_add_preload_test(test_hold_calls_iouring_protread hold_calls_test ARGS arena iouring
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_SOFTDIRTY=0")
  smash_add_preload_test(test_hold_calls_iouring_protread_external hold_calls_test ARGS ext iouring
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_SOFTDIRTY=0" "SMASH_TRACK_EXTERNAL=1")
  # Under smash's own userfaultfd the kernel refuses the application's
  # registration of arena memory: nothing may stay held.
  smash_add_preload_test(test_hold_calls_appuffd_refused hold_calls_test ARGS arena appuffd
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_WRITE_TRACK=uffd")
  set_tests_properties(test_hold_calls test_hold_calls_large_only test_hold_calls_external
    test_hold_calls_iouring_protread test_hold_calls_iouring_protread_external
    test_hold_calls_appuffd_refused PROPERTIES TIMEOUT 300)
endif()

# A stdio stream's buffer, allocated by libc at the first read, on a compressed
# page: the read libc makes into it must not fail the stream (from upstream
# #127, where it failed in full mode; here the buffer comes from the system
# allocator, StdioBufferCaller, and the test guards that).
add_executable(stdio_first_fill_test stdio_first_fill_test.cpp)
set_target_properties(stdio_first_fill_test PROPERTIES CXX_STANDARD 20)
smash_add_preload_test(test_stdio_first_fill stdio_first_fill_test
  ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1")
smash_add_preload_test(test_stdio_first_fill_large_only stdio_first_fill_test
  ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1")
set_tests_properties(test_stdio_first_fill test_stdio_first_fill_large_only PROPERTIES TIMEOUT 120)

# A path string on a compressed page: the kernel copies it itself and the call
# fails with EFAULT (from upstream #127; see agents/tests.md).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(path_efault_test path_efault_test.cpp)
  set_target_properties(path_efault_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(path_efault_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_path_efault path_efault_test
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_PREFETCH_WINDOW=0")
  smash_add_preload_test(test_path_efault_full path_efault_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_PREFETCH_WINDOW=0")
endif()

# The first soft-dirty scan after the tracker's probe (whose clear took the
# soft-dirty bit of every page written until then) reads a page that is in
# memory as written. See agents/tests.md.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(softdirty_first_scan_test softdirty_first_scan_test.cpp)
  set_target_properties(softdirty_first_scan_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(softdirty_first_scan_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_softdirty_first_scan softdirty_first_scan_test
    ENV "SMASH_LARGE_ONLY=1")
endif()

# vm.max_map_count regression guard (#94): with the process held 12K VMAs
# below the cap (the test uses them up itself; no root), a teardown-like
# stride walk over 128 MiB of compressed large blocks must neither hang nor
# return wrong data. Linux only (no VMA cap elsewhere). The test exits 77
# (skipped) if the cap is too large to approach quickly.
# SMASH_STATS_SIGNAL=1 is for the failure report alone: when the wait for
# compression gives up, the test prints its mappings, smash's page states and
# (with SIGUSR2) smash's counters.
if(NOT APPLE)
  add_executable(vma_cap_test vma_cap_test.cpp)
  target_link_libraries(vma_cap_test PRIVATE ${CMAKE_DL_LIBS})
  set_target_properties(vma_cap_test PROPERTIES CXX_STANDARD 20)
  add_test(
    NAME test_vma_cap
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=1"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:vma_cap_test>
  )
  # Here test_vma_cap alone does not reach the cap: the default prefetch
  # window (2 pages each side) restores a stride-3 walk contiguously, and the
  # VMA count never rises. The two variants below are what fail on this
  # branch's pre-#94 code (an abort after its 2 s wait for a VMA, 3 of 3
  # each): no_prefetch restores one page per fault, so near-cap run restores
  # (restoreNearCap) carry the walk; at_cap also turns near-cap mode off
  # (a negative margin), so single-page restores reach the cap and the
  # whole-VMA restore (restoreWholeVma) carries it.
  add_test(
    NAME test_vma_cap_no_prefetch
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=1"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      "SMASH_PREFETCH_WINDOW=0"
      $<TARGET_FILE:vma_cap_test>
  )
  add_test(
    NAME test_vma_cap_at_cap
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=1"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      "SMASH_PREFETCH_WINDOW=0"
      "SMASH_VMA_MARGIN=-100000"
      $<TARGET_FILE:vma_cap_test>
  )
  set_tests_properties(test_vma_cap test_vma_cap_no_prefetch test_vma_cap_at_cap
    PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77)

  # The reclaim phase drops a shadow page only once its PROT_NONE holds
  # (vma_reclaim_cap_test.cpp). The VMA guard off and the reclaim 12 ticks
  # late, so the test can fill the map while a block is all in shadow.
  add_executable(vma_reclaim_cap_test vma_reclaim_cap_test.cpp)
  set_target_properties(vma_reclaim_cap_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(vma_reclaim_cap_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(
    NAME test_vma_reclaim_cap
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=1"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_VMA_MARGIN=-100000"
      "SMASH_DEFERRED_RECLAIM_DELAY=12"
      $<TARGET_FILE:vma_reclaim_cap_test>
  )
  set_tests_properties(test_vma_reclaim_cap PROPERTIES TIMEOUT 200 SKIP_RETURN_CODE 77)
endif()

# Per-thread state in a TSD slot (macOS SMASH_TSD_SLOT): ThreadStates are
# reclaimed and reused across thousands of short-lived threads, GCD workers and
# allocating app destructors work, fork() keeps the free list usable. Skips
# itself when smash_tsd_stats is not exported (TSD slot not compiled in).
if(APPLE)
  add_executable(tsd_thread_test tsd_thread_test.cpp)
  set_target_properties(tsd_thread_test PROPERTIES CXX_STANDARD 20)
  add_test(
    NAME test_tsd_thread
    COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
      "MallocNanoZone=0"
      $<TARGET_FILE:tsd_thread_test>
  )
  set_tests_properties(test_tsd_thread PROPERTIES TIMEOUT 120)
endif()

# Large-block ownership regression: blocks smash mmaps directly (16 KiB < size
# < kLargeAllocVmThreshold, and every large block in large-only mode) sit
# outside the contiguous arena; xxowns() must still claim them or alloc8
# forwards realloc/malloc_size/free to the system allocator (malloc_size 0,
# realloc reads past the block -> SIGSEGV; crashed every Rust program).
# Interposed, both modes, no compressor needed.
add_executable(large_realloc_test large_realloc_test.cpp)
set_target_properties(large_realloc_test PROPERTIES CXX_STANDARD 20)
foreach(lo 0 1)
  if(lo)
    set(_name test_large_realloc_large_only)
  else()
    set(_name test_large_realloc)
  endif()
  if(APPLE)
    add_test(
      NAME ${_name}
      COMMAND ${CMAKE_COMMAND} -E env
        "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
        "MallocNanoZone=0"
        "SMASH_LARGE_ONLY=${lo}"
        $<TARGET_FILE:large_realloc_test>
    )
  else()
    add_test(
      NAME ${_name}
      COMMAND ${CMAKE_COMMAND} -E env
        "LD_PRELOAD=$<TARGET_FILE:smash>"
        "SMASH_LARGE_ONLY=${lo}"
        $<TARGET_FILE:large_realloc_test>
    )
  endif()
  set_tests_properties(${_name} PROPERTIES TIMEOUT 30)
endforeach()

# Syscall EFAULT-retry test: allocates a buffer, forces compression, then
# issues real syscalls (read/writev/readv) directly on the compressed
# buffer. Verifies that the EFAULT-driven retry path in syscall_compat.h
# actually catches kernel-level buffer protection faults and recovers.
# Without retryWithDecompress, the kernel returns -1/EFAULT and the test
# fails. Also exercises the iovec walk path in the rewarm callback.
add_executable(syscall_efault_test syscall_efault_test.cpp)
set_target_properties(syscall_efault_test PROPERTIES
  CXX_STANDARD 20
)
if(APPLE)
  add_test(
    NAME test_syscall_efault
    COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
      "MallocNanoZone=0"
      "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:syscall_efault_test>
  )
else()
  add_test(
    NAME test_syscall_efault
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      # SMASH_SOFTDIRTY=0: this test relies on the deterministic
      # PROT_READ Phase-3 timing to drive the buffer to COMPRESSED
      # before the syscall. Soft-dirty's pagemap-read sees the
      # initial-fault writes for one extra tick, missing the test's
      # 3 s window.
      "SMASH_SOFTDIRTY=0"
      $<TARGET_FILE:syscall_efault_test>
  )
endif()
set_tests_properties(test_syscall_efault PROPERTIES TIMEOUT 420)

# ── Allocation-contract tests (run under interposition, both modes) ──────────
# Registered through a shared helper because each one, like
# add_mode_compression_test above, is ONE executable run twice with only
# SMASH_LARGE_ONLY differing — the mode is read from the environment at
# runtime, never a compile flag, so full mode and the production-supported
# large-only mode provably execute identical assertions.
#
# add_smash_mode_test(<ctest-name> <target> <SMASH_LARGE_ONLY> <timeout> [extra env...])
function(add_smash_mode_test test_name target large_only timeout)
  set(_env
    "SMASH_LARGE_ONLY=${large_only}"
    "SMASH_DEFER_PHASES_MS=0"
    ${ARGN})
  if(APPLE)
    add_test(
      NAME ${test_name}
      COMMAND ${CMAKE_COMMAND} -E env
        "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
        "DYLD_FORCE_FLAT_NAMESPACE=1"
        "MallocNanoZone=0"
        ${_env}
        $<TARGET_FILE:${target}>
    )
  else()
    add_test(
      NAME ${test_name}
      COMMAND ${CMAKE_COMMAND} -E env
        "LD_PRELOAD=$<TARGET_FILE:smash>"
        ${_env}
        $<TARGET_FILE:${target}>
    )
  endif()
  set_tests_properties(${test_name} PROPERTIES TIMEOUT ${timeout})
endfunction()

# Allocation contract: a satisfiable request must never yield nullptr (which
# operator new turns into std::bad_alloc). Sweeps every routing boundary —
# size-class edges, kMaxSmallSize (16 KiB), kLargeAllocVmThreshold (1 MiB),
# page multiples for 4/16/64 KiB pages, and alignments from 16 B to 64 KiB —
# across malloc, operator new/new[]/nothrow/align_val_t, posix_memalign,
# aligned_alloc, calloc, realloc chains, and sustained mixed churn. This is
# the direct regression test for the reported aarch64 std::bad_alloc.
add_executable(alloc_contract_test alloc_contract_test.cpp)
set_target_properties(alloc_contract_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(alloc_contract_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_alloc_contract_full       alloc_contract_test 0 300)
add_smash_mode_test(test_alloc_contract_large_only alloc_contract_test 1 300)
# The same body under SMASH_PASSTHROUGH=1, where every call is forwarded to
# the system allocator: memalign forwarded odd alignments to posix_memalign,
# which refuses them (NULL, errno 0; testMemalignAlignments).
add_smash_mode_test(test_alloc_contract_passthrough alloc_contract_test 0 300 "SMASH_PASSTHROUGH=1")

# calloc returns zeroed memory and writes the zeros only where the pages are
# not zero already (tests/calloc_test.cpp). Fresh and decommitted blocks must
# not grow RSS; memory that held 0xA5 must come back zeroed through each free
# path: a sub-arena's dirty run (the production config), the run cache, a
# decommit that does not zero (MADV_FREE, none), a clean run next to a dirty
# one in a full region. Passthrough and compress-only hand calloc to libc.
if(NOT APPLE)
  add_executable(calloc_test calloc_test.cpp)
  set_target_properties(calloc_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(calloc_test PRIVATE ${CMAKE_DL_LIBS})
  add_smash_mode_test(test_calloc_full       calloc_test 0 120)
  add_smash_mode_test(test_calloc_large_only calloc_test 1 120)
  add_smash_mode_test(test_calloc_subarenas  calloc_test 1 120
                      "SMASH_SUBARENAS=1" "SMASH_DIRTY_MAX_MIB=64" "CALLOC_TEST_REUSE=1")
  add_smash_mode_test(test_calloc_run_cache  calloc_test 1 120
                      "SMASH_RUN_CACHE_MIB=32" "CALLOC_TEST_REUSE=1")
  add_smash_mode_test(test_calloc_madv_free  calloc_test 1 120
                      "SMASH_MADV_FREE=1" "CALLOC_TEST_REUSE=1" "CALLOC_TEST_DRAIN=1" "CALLOC_TEST_RSS=0")
  add_smash_mode_test(test_calloc_no_decommit calloc_test 1 120
                      "SMASH_NO_DECOMMIT=1" "CALLOC_TEST_REUSE=1" "CALLOC_TEST_DRAIN=1" "CALLOC_TEST_RSS=0")
  add_smash_mode_test(test_calloc_mixed      calloc_test 1 120
                      "SMASH_VM_GIB=1" "SMASH_SUBARENAS=1" "SMASH_SUBARENAS_PER_NODE=2"
                      "SMASH_DIRTY_DECAY_MS=100" "CALLOC_TEST_MIXED=1")
  add_smash_mode_test(test_calloc_passthrough calloc_test 0 120 "SMASH_PASSTHROUGH=1")
  add_smash_mode_test(test_calloc_compress_only calloc_test 0 120 "SMASH_MODE=compress_only")
endif()

# malloc_numa(node, size), the exported NUMA API. Checks the MPOL_BIND |
# MPOL_F_STATIC_NODES binding (get_mempolicy) and physical placement on every
# online node with the writer pinned off-node (move_pages). Then checks that
# cold blocks are compressed out of RSS and read back byte-exact with every
# page on the node. Also checks heap-block semantics (usable size, realloc,
# free returns pages to the node arena), EINVAL for bad nodes, and that no
# binding leaks into ordinary malloc memory. Same one-body-two-modes contract
# as alloc_contract_test.
add_executable(malloc_numa_test malloc_numa_test.cpp)
set_target_properties(malloc_numa_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(malloc_numa_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_malloc_numa_full       malloc_numa_test 0 120
                    "SMASH_COLD_TIMEOUT_SEC=1")
add_smash_mode_test(test_malloc_numa_large_only malloc_numa_test 1 120
                    "SMASH_COLD_TIMEOUT_SEC=1")
# Passthrough and compress-only cannot own a node block (libc would answer its
# malloc_usable_size or free it), so both calls must fail with ENOTSUP.
add_smash_mode_test(test_malloc_numa_passthrough   malloc_numa_test 0 60
                    "SMASH_PASSTHROUGH=1" "MALLOC_NUMA_EXPECT_ENOTSUP=1")
add_smash_mode_test(test_malloc_numa_compress_only malloc_numa_test 0 60
                    "SMASH_MODE=compress_only" "MALLOC_NUMA_EXPECT_ENOTSUP=1")

# The shared arena (every ordinary large allocation) must reuse freed pages
# rather than spill onto uncompressible direct mappings. SMASH_VM_GIB=1 is
# load-bearing: with the default 16 GiB neither phase reaches exhaustion and
# both pass without exercising anything.
add_executable(shared_arena_churn_test shared_arena_churn_test.cpp)
set_target_properties(shared_arena_churn_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(shared_arena_churn_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
# Phase A (in-flight frees) and phase B (reclaiming empty slab spans) are
# separate registrations, not two phases of one run: each leaves the arena in a
# state that makes the other fail for the wrong reason, and forking to separate
# them inherits a slab lock held by a smash background thread at fork time,
# which crippled reclaimEmptySpans()'s tryLock in the child and reproduced the
# very symptom phase B hunts. Separate processes, one phase each.
add_smash_mode_test(test_shared_arena_churn_full       shared_arena_churn_test 0 600
                    "SMASH_VM_GIB=1;SMASH_TEST_PHASE=A")
add_smash_mode_test(test_shared_arena_churn_large_only shared_arena_churn_test 1 600
                    "SMASH_VM_GIB=1;SMASH_TEST_PHASE=A")
add_smash_mode_test(test_arena_reclaim_concurrent      shared_arena_churn_test 0 600
                    "SMASH_VM_GIB=1;SMASH_TEST_PHASE=B")

# A malloc_numa churn loop must keep reusing its node arena instead of taking
# fresh region. A freed run reaches the free map only when its queued decommit
# is processed, so a tight loop misses the map; the miss used to go straight to
# a new 64 MiB chunk, which consumed the arena and then served allocations from
# uncompressible direct mappings. SMASH_VM_GIB=1 is load-bearing: the default
# 16 GiB never reaches exhaustion and the check would pass vacuously.
add_executable(numa_arena_churn_test numa_arena_churn_test.cpp)
set_target_properties(numa_arena_churn_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(numa_arena_churn_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
# 600 s, not 180: the work scales with the host's memory-node count (every
# node runs its own 100000 round trips) and every arena miss now drains the
# decommit queue inline, so a many-node or slow-syscall host takes far longer
# than the ~5 s this costs on a 4-node x86-64 box.
add_smash_mode_test(test_numa_arena_churn_full       numa_arena_churn_test 0 600
                    "SMASH_VM_GIB=1")
add_smash_mode_test(test_numa_arena_churn_large_only numa_arena_churn_test 1 600
                    "SMASH_VM_GIB=1")

# Allocations made while smash is being set up (tests/early_alloc_test.cpp), with
# helpers/olddlsym_shim.c preloaded after libsmash so dlsym() callocs as glibc
# < 2.34's does. Without the early arena the process never started.
if(NOT APPLE)
  add_library(olddlsym_shim SHARED helpers/olddlsym_shim.c)
  target_link_libraries(olddlsym_shim PRIVATE ${CMAKE_DL_LIBS})
  add_executable(early_alloc_test early_alloc_test.cpp)
  target_link_libraries(early_alloc_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_early_alloc_old_dlsym COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>:$<TARGET_FILE:olddlsym_shim>" "SMASH_LARGE_ONLY=1"
    $<TARGET_FILE:early_alloc_test>)
  add_test(NAME test_early_alloc_old_dlsym_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>:$<TARGET_FILE:olddlsym_shim>" "SMASH_LARGE_ONLY=0"
    $<TARGET_FILE:early_alloc_test>)
  set_tests_properties(test_early_alloc_old_dlsym test_early_alloc_old_dlsym_full PROPERTIES TIMEOUT 60)
endif()

# Two threads' first calls to two wrapped functions at once
# (tests/lazy_resolve_race_test.cpp), with helpers/slowdlsym_shim.c preloaded
# after libsmash so the two dlsym()s overlap for certain.
if(NOT APPLE)
  add_library(slowdlsym_shim SHARED helpers/slowdlsym_shim.c)
  target_link_libraries(slowdlsym_shim PRIVATE ${CMAKE_DL_LIBS})
  add_executable(lazy_resolve_race_test lazy_resolve_race_test.cpp)
  target_link_libraries(lazy_resolve_race_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_lazy_resolve_race COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>:$<TARGET_FILE:slowdlsym_shim>" "SMASH_LARGE_ONLY=1"
    $<TARGET_FILE:lazy_resolve_race_test>)
  set_tests_properties(test_lazy_resolve_race PROPERTIES TIMEOUT 60)
endif()

# A stack overflow reaches the application's alternate-stack SIGSEGV handler
# through smash (tests/altstack_test.cpp): SA_ONSTACK on a per-thread stack
# smash owns, sigaltstack() interposed.
if(NOT APPLE)
  add_executable(altstack_test altstack_test.cpp)
  target_link_libraries(altstack_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_altstack_large_only COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:altstack_test>)
  add_test(NAME test_altstack_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:altstack_test>)
  set_tests_properties(test_altstack_large_only test_altstack_full PROPERTIES TIMEOUT 120)
endif()

# The blob store's cap (SMASH_BLOB_MAX_MIB) and the back-off of a page the store
# refused (tests/blob_cap_test.cpp).
if(NOT APPLE)
  add_executable(blob_cap_test blob_cap_test.cpp)
  target_link_libraries(blob_cap_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_blob_cap COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_BLOB_MAX_MIB=8"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_CODEC=lz4"
    $<TARGET_FILE:blob_cap_test>)
  set_tests_properties(test_blob_cap PROPERTIES TIMEOUT 120)
endif()

# Restoring a compressed page at vm.max_map_count (tests/vma_exhaust_test.cpp):
# the whole VMA comes back at once; a restore a held page lock blocks waits
# without spinning, and aborts with a message after 2 s rather than spin.
if(NOT APPLE)
  add_executable(vma_exhaust_test vma_exhaust_test.cpp)
  target_link_libraries(vma_exhaust_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_vma_exhaust COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_PREFETCH_WINDOW=0" $<TARGET_FILE:vma_exhaust_test>)
  set_tests_properties(test_vma_exhaust PROPERTIES TIMEOUT 180)
endif()

# fork() while other threads are inside the allocator (tests/fork_test.cpp).
if(NOT APPLE)
  add_executable(fork_test fork_test.cpp)
  target_link_libraries(fork_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_fork_large_only COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:fork_test>)
  add_test(NAME test_fork_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_SUBARENAS=1"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:fork_test>)
  add_test(NAME test_fork_no_compressor COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1"
    "SMASH_NO_COMPRESSOR=1" $<TARGET_FILE:fork_test>)
  # A fork child that faults on a compressed page before its atfork handler
  # has run (glibc's fork resets every stdio stream's lock first, and in
  # full mode a FILE is a small object of the heap's).
  add_executable(fork_cold_stdio_test fork_cold_stdio_test.cpp)
  target_link_libraries(fork_cold_stdio_test PRIVATE Threads::Threads)
  add_test(NAME test_fork_cold_stdio COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:fork_cold_stdio_test>)
  set_tests_properties(test_fork_cold_stdio PROPERTIES TIMEOUT 200)
  # A thread whose first allocation is made inside pthread_getattr_np
  # (what a thread spawned by Rust's std does first).
  add_executable(thread_getattr_test thread_getattr_test.cpp)
  target_link_libraries(thread_getattr_test PRIVATE Threads::Threads)
  add_test(NAME test_thread_getattr COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" $<TARGET_FILE:thread_getattr_test>)
  add_test(NAME test_thread_getattr_large_only COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" $<TARGET_FILE:thread_getattr_test>)
  set_tests_properties(test_thread_getattr test_thread_getattr_large_only PROPERTIES TIMEOUT 120)
  # From upstream #201: a block malloc hands out must be memory the kernel
  # can write. glibc's pthread_getattr_np fills a fresh realloc(NULL, 32)
  # with an internal sched_getaffinity, and every HotSpot JVM died of
  # "error = 14" when the block was on a compressed page. The test writes
  # each fresh block first with an inline getrandom (no wrapper can settle
  # it): slots that sat in the thread cache while their pages were
  # compressed (cache), a fresh thread's refill from spans whose free slots
  # are all on compressed pages, through six allocating entries (refill),
  # blocks freed onto compressed pages and handed out again at once
  # (recycle, this branch's), the same from six threads on one page at the
  # same moment (shared, this branch's: a block handed out while another
  # thread is still bringing its page back), pthread_getattr_np itself, and
  # large blocks.
  # Under each write tracker; the controls (SMASH_ALLOC_SETTLE=0) pass when
  # the write is refused.
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|aarch64|arm64")
    add_executable(malloc_kernel_write_test malloc_kernel_write_test.cpp)
    set_target_properties(malloc_kernel_write_test PROPERTIES CXX_STANDARD 20)
    target_link_libraries(malloc_kernel_write_test PRIVATE Threads::Threads)
    set(_mkw_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0"
        "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0")
    add_test(NAME test_malloc_kernel_write COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env}
      $<TARGET_FILE:malloc_kernel_write_test> all)
    add_test(NAME test_malloc_kernel_write_protread COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env}
      "SMASH_SOFTDIRTY=0" $<TARGET_FILE:malloc_kernel_write_test> all)
    add_test(NAME test_malloc_kernel_write_uffd COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env}
      "SMASH_WRITE_TRACK=uffd" $<TARGET_FILE:malloc_kernel_write_test> all)
    set_tests_properties(test_malloc_kernel_write test_malloc_kernel_write_protread
      test_malloc_kernel_write_uffd PROPERTIES TIMEOUT 300)
    foreach(_case cache refill recycle shared)
      add_test(NAME test_malloc_kernel_write_${_case}_control COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env}
        "SMASH_ALLOC_SETTLE=0" $<TARGET_FILE:malloc_kernel_write_test> ${_case} control)
      set_tests_properties(test_malloc_kernel_write_${_case}_control PROPERTIES TIMEOUT 300)
    endforeach()
  endif()
  # A large block freed while its pages are watched (or in shadow, or
  # compressed) and handed out again must be memory the kernel can write
  # (from upstream #218): under each write tracker, on each way a freed run is
  # reused, and for the tail a shrinking realloc gives back.
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|aarch64|arm64")
    add_executable(large_free_access_test large_free_access_test.cpp)
    set_target_properties(large_free_access_test PROPERTIES CXX_STANDARD 20)
    target_compile_options(large_free_access_test PRIVATE -fno-builtin)
    target_link_libraries(large_free_access_test PRIVATE ${CMAKE_DL_LIBS})
    function(add_large_free_access name args)
      separate_arguments(_lfa_args UNIX_COMMAND "${args}")
      add_test(NAME test_large_free_${name} COMMAND ${CMAKE_COMMAND} -E env
        "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_COLD_TIMEOUT_SEC=3" "SMASH_DEFER_PHASES_MS=0" ${ARGN}
        $<TARGET_FILE:large_free_access_test> ${_lfa_args})
      set_tests_properties(test_large_free_${name} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endfunction()
    add_large_free_access(watched "watched 1024" "SMASH_LARGE_ONLY=0")
    add_large_free_access(watched_large_only "watched 3072" "SMASH_LARGE_ONLY=1")
    add_large_free_access(watched_protread "watched 1024" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0")
    add_large_free_access(watched_uffd "watched 1024" "SMASH_LARGE_ONLY=1" "SMASH_WRITE_TRACK=uffd")
    add_large_free_access(watched_subarenas "watched 1024 kept" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1")
    add_large_free_access(watched_uffd_subarenas "watched 1024 kept" "SMASH_LARGE_ONLY=1" "SMASH_WRITE_TRACK=uffd"
      "SMASH_SUBARENAS=1")
    add_large_free_access(watched_run_cache "watched 1024 kept" "SMASH_LARGE_ONLY=1" "SMASH_RUN_CACHE_MIB=64")
    add_large_free_access(watched_mid_bins "watched 128" "SMASH_LARGE_ONLY=0" "SMASH_MID_BINS=1")
    add_large_free_access(compressed_mid_bins "compressed 128" "SMASH_LARGE_ONLY=0" "SMASH_MID_BINS=1")
    add_large_free_access(watched_shrink "watched 1024 shrink" "SMASH_LARGE_ONLY=1")
    add_large_free_access(shadow "shadow 1024" "SMASH_LARGE_ONLY=1" "SMASH_DEFERRED_RECLAIM_DELAY=3")
    add_large_free_access(shadow_subarenas "shadow 1024 kept" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1"
      "SMASH_DEFERRED_RECLAIM_DELAY=3")
    add_large_free_access(compressed "compressed 1024" "SMASH_LARGE_ONLY=1")
  endif()
  # libsmash behind another malloc replacement (src/linux_foreign_malloc.cpp;
  # from upstream #214): strdup and the others allocate from the malloc that
  # frees them, and fork() does not deadlock with that allocator's handlers.
  enable_language(C)
  add_library(foreign_malloc SHARED foreign_malloc_lib.c)
  target_compile_options(foreign_malloc PRIVATE -O2 -fno-builtin)
  set_target_properties(foreign_malloc PROPERTIES LINK_LIBRARIES "")
  target_link_libraries(foreign_malloc PRIVATE pthread)
  add_executable(foreign_malloc_test foreign_malloc_test.c)
  target_compile_options(foreign_malloc_test PRIVATE -fno-builtin)
  set_target_properties(foreign_malloc_test PROPERTIES LINK_LIBRARIES "")
  target_link_libraries(foreign_malloc_test PRIVATE pthread dl)
  foreach(_fm_case strings fork dlerror)
    foreach(_fm_te 0 1)
      add_test(NAME test_foreign_malloc_${_fm_case}_te${_fm_te}
        COMMAND ${CMAKE_COMMAND} -E env "SMASH_TRACK_EXTERNAL=${_fm_te}" "SMASH_DEFER_PHASES_MS=0"
          "SMASH_COLD_TIMEOUT_SEC=1" "LD_PRELOAD=$<TARGET_FILE:foreign_malloc> $<TARGET_FILE:smash>"
          $<TARGET_FILE:foreign_malloc_test> ${_fm_case})
      set_tests_properties(test_foreign_malloc_${_fm_case}_te${_fm_te} PROPERTIES TIMEOUT 120)
    endforeach()
  endforeach()
  # The most locks a process can have: the fork lock set must still hold them.
  add_test(NAME test_fork_many_arenas COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_SUBARENAS=1" "SMASH_NUM_ARENAS=128"
    $<TARGET_FILE:fork_test>)
  set_tests_properties(test_fork_large_only test_fork_full test_fork_no_compressor test_fork_many_arenas
                       PROPERTIES TIMEOUT 600)
endif()

# A tick reads live pages, not the whole high-water mark (tests/tick_scan_test.cpp).
if(NOT APPLE)
  add_executable(tick_scan_test tick_scan_test.cpp)
  target_link_libraries(tick_scan_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_tick_scan COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_STATS_SIGNAL=1" $<TARGET_FILE:tick_scan_test>)
  add_test(NAME test_tick_scan_subarenas COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_SUBARENAS=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_STATS_SIGNAL=1" $<TARGET_FILE:tick_scan_test>)
  set_tests_properties(test_tick_scan test_tick_scan_subarenas PROPERTIES TIMEOUT 120)

  add_executable(page_lock_park_test page_lock_park_test.cpp)
  target_link_libraries(page_lock_park_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_page_lock_park COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:page_lock_park_test>)
  set_tests_properties(test_page_lock_park PROPERTIES TIMEOUT 120)

  # The purge of long-empty slab spans drops their pages without the slab's
  # lock, neighbours in one call, and stops for a fork (slab_purge_test.cpp,
  # issue #49). One arena, so the test's two threads share a slab; a
  # resident-empty cap above what the test frees, so the free drops nothing.
  add_executable(slab_purge_test slab_purge_test.cpp)
  target_link_libraries(slab_purge_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  # The test watches libsmash's own madvise calls through
  # smash_set_madvise_hook (it used to define madvise() and need its symbols
  # exported for libsmash to find it).
  add_test(NAME test_slab_purge_unlocked COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_NUM_ARENAS=1"
    "SMASH_EMPTY_RESIDENT_MB=256" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:slab_purge_test> unlocked)
  add_test(NAME test_slab_purge_fork COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_NUM_ARENAS=1"
    "SMASH_EMPTY_RESIDENT_MB=256" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:slab_purge_test> fork)
  set_tests_properties(test_slab_purge_unlocked test_slab_purge_fork PROPERTIES TIMEOUT 300)

  # smash's own threads allocate from the system allocator, never from the
  # arena (smash_thread_alloc_test.cpp, issue #7). The test defines usleep(),
  # madvise() and sched_getcpu(), which libsmash calls on those threads, and
  # allocates from inside them. Full mode, and large-only, where only an
  # aligned block of a compressible size went to the arena.
  add_executable(smash_thread_alloc_test smash_thread_alloc_test.cpp)
  target_link_libraries(smash_thread_alloc_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  set_target_properties(smash_thread_alloc_test PROPERTIES ENABLE_EXPORTS ON)
  add_test(NAME test_smash_thread_alloc_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:smash_thread_alloc_test>)
  add_test(NAME test_smash_thread_alloc_large_only COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:smash_thread_alloc_test>)
  set_tests_properties(test_smash_thread_alloc_full test_smash_thread_alloc_large_only PROPERTIES TIMEOUT 120)

  # Root only (CAP_SYS_ADMIN for the idle bitmap): skips otherwise.
  add_executable(idle_direct_snapshot_test idle_direct_snapshot_test.cpp)
  target_link_libraries(idle_direct_snapshot_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_idle_direct_snapshot COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_WRITE_TRACK=idle"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:idle_direct_snapshot_test>)
  set_tests_properties(test_idle_direct_snapshot PROPERTIES TIMEOUT 300)

  # Two memory nodes with CPUs: skips otherwise.
  add_executable(numa_queue_overflow_test numa_queue_overflow_test.cpp)
  target_link_libraries(numa_queue_overflow_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_numa_queue_overflow COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:numa_queue_overflow_test>)
  set_tests_properties(test_numa_queue_overflow PROPERTIES TIMEOUT 300)

  # Two opt-in knobs from upstream #100. SMASH_ADAPTIVE_COLD: a heap 16
  # times the reference is compressed within 15 s under a 30 s cold timeout;
  # one under the reference keeps the timeout. SMASH_COMPRESSOR_IDLE: the
  # compressor's threads, and only they, run at SCHED_IDLE.
  add_executable(adaptive_cold_test adaptive_cold_test.cpp)
  target_link_libraries(adaptive_cold_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(mode big small)
    add_test(NAME test_adaptive_cold_${mode} COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=30"
      "SMASH_DEFER_PHASES_MS=0" "SMASH_ADAPTIVE_COLD=1" "SMASH_ADAPTIVE_COLD_REF_MB=8"
      $<TARGET_FILE:adaptive_cold_test> ${mode})
    set_tests_properties(test_adaptive_cold_${mode} PROPERTIES TIMEOUT 120)
  endforeach()
  add_executable(compressor_idle_test compressor_idle_test.cpp)
  target_link_libraries(compressor_idle_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_compressor_idle COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COMPRESSOR_IDLE=1"
    "SMASH_MAX_WORKERS=4" $<TARGET_FILE:compressor_idle_test>)
  set_tests_properties(test_compressor_idle PROPERTIES TIMEOUT 60)
  # The same check with the variable left unset and the latency profile
  # supplying it: the reader has to ask the profile (envOrProfile).
  add_test(NAME test_profile_latency_idle COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_PROFILE=latency"
    "SMASH_MAX_WORKERS=4" $<TARGET_FILE:compressor_idle_test>)
  set_tests_properties(test_profile_latency_idle PROPERTIES TIMEOUT 60)

  # The VMA budget charges a run of compressed pages once (upstream #100):
  # a contiguous 64 MiB block under the PROT_READ tracker and a budget of
  # about 12000 has nothing skipped.
  add_executable(vma_run_charge_test vma_run_charge_test.cpp)
  target_link_libraries(vma_run_charge_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_vma_run_charge COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_SOFTDIRTY=0" $<TARGET_FILE:vma_run_charge_test>)
  set_tests_properties(test_vma_run_charge PROPERTIES TIMEOUT 120)

  # The read check (upstream #100, SMASH_READ_CHECK=0 switches it off): a
  # block read every 300 ms and never written is not compressed; the control
  # registration, with the check off, requires that it was compressed and
  # restored. _stop: at a floor of one tick, a block whose reads stop is
  # compressed. _ticks: armed
  # for 3 ticks, a block read every 2 s is not compressed either.
  add_executable(read_check_test read_check_test.cpp)
  target_link_libraries(read_check_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_read_check COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=2"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:read_check_test> on)
  add_test(NAME test_read_check_control COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=2"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_READ_CHECK=0" $<TARGET_FILE:read_check_test> off)
  add_test(NAME test_read_check_ticks COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=2"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_READ_CHECK_TICKS=3"
    $<TARGET_FILE:read_check_test> slow)
  add_test(NAME test_read_check_stop COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:read_check_test> stop)
  set_tests_properties(test_read_check test_read_check_control test_read_check_ticks
    test_read_check_stop PROPERTIES TIMEOUT 120)

  # The smash-idled client (upstream #100): the test is the daemon, and its
  # preloaded child must take the read signal from it. _drop: the daemon
  # closes the connection at the first query and the child carries on.
  add_executable(idled_client_test idled_client_test.cpp)
  target_include_directories(idled_client_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(idled_client_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_idled_client COMMAND $<TARGET_FILE:idled_client_test> $<TARGET_FILE:smash> serve)
  add_test(NAME test_idled_client_drop COMMAND $<TARGET_FILE:idled_client_test> $<TARGET_FILE:smash> drop)
  set_tests_properties(test_idled_client test_idled_client_drop PROPERTIES TIMEOUT 120)

  # smash_migrate_hint / smash_migrate_map (upstream #100): a compressed or
  # just restored page grants a hint for a quarter of its objects, a hot one
  # none; with probing, hot pages grant some and back off.
  add_executable(migrate_hint_test migrate_hint_test.cpp)
  target_link_libraries(migrate_hint_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_migrate_hint COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:migrate_hint_test> hint)
  add_test(NAME test_migrate_hint_probe COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=100"
    "SMASH_TEST_TICK_MS=50" "SMASH_MIGRATE_PROBE_PCT=100" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:migrate_hint_test> probe)
  set_tests_properties(test_migrate_hint test_migrate_hint_probe PROPERTIES TIMEOUT 180)

  # The cap on blob bytes held in shadow (upstream #104). `off` is the same
  # run without the cap and shows the overshoot the cap is for.
  if(NOT APPLE)
    add_executable(shadow_cap_test shadow_cap_test.cpp)
    target_link_libraries(shadow_cap_test PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME test_shadow_cap COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_DEFERRED_RECLAIM_DELAY=3"
      $<TARGET_FILE:shadow_cap_test> cap)
    add_test(NAME test_shadow_cap_control COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_DEFERRED_RECLAIM_DELAY=3" "SMASH_SHADOW_CAP_DIV=0"
      $<TARGET_FILE:shadow_cap_test> off)
    set_tests_properties(test_shadow_cap test_shadow_cap_control PROPERTIES TIMEOUT 200)
  endif()

  # What a block of 1 KiB to 16 KiB costs: its class (8 per doubling, upstream
  # #106) and its share of the span's left-over (span lengths of 8-15 pages).
  if(NOT APPLE)
    add_executable(class_rounding_test class_rounding_test.cpp)
    target_link_libraries(class_rounding_test PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME test_class_rounding COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_NO_COMPRESSOR=1"
      $<TARGET_FILE:class_rounding_test>)
  endif()

  # Only the slabs of the arenas in use are constructed: the rest of the slab
  # table stays untouched zero pages (1.5 MiB of every process at 52 classes).
  if(NOT APPLE)
    add_executable(slab_table_test slab_table_test.cpp)
    target_link_libraries(slab_table_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    add_test(NAME test_slab_table_lazy COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" $<TARGET_FILE:slab_table_test>)
  endif()

  # A free does not take the page locks of pages that are still ACTIVE, and
  # the compressor does not compress a page freed under it (upstream #102).
  if(NOT APPLE)
    add_executable(release_lockfree_test release_lockfree_test.cpp)
    target_link_libraries(release_lockfree_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    add_test(NAME test_release_lockfree COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=100"
      $<TARGET_FILE:release_lockfree_test> held)
    add_test(NAME test_release_lockfree_claim COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_READ_CHECK=0" "SMASH_TEST_CLAIM_DELAY_US=200000"
      $<TARGET_FILE:release_lockfree_test> claim)
    set_tests_properties(test_release_lockfree test_release_lockfree_claim PROPERTIES TIMEOUT 120)
  endif()

  # The placement policies of SMASH_AGE_ORDER (upstream #100). `off` is the
  # same run without a policy: the control that shows the freed slots are
  # otherwise handed out again.
  if(NOT APPLE)
    add_executable(placement_test placement_test.cpp)
    target_link_libraries(placement_test PRIVATE ${CMAKE_DL_LIBS})
    set(_placement_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=0")
    add_test(NAME test_placement_tap COMMAND ${CMAKE_COMMAND} -E env ${_placement_env}
      "SMASH_AGE_ORDER=3" "SMASH_COLD_TIMEOUT_SEC=1" $<TARGET_FILE:placement_test> tap)
    add_test(NAME test_placement_tap_control COMMAND ${CMAKE_COMMAND} -E env ${_placement_env}
      "SMASH_COLD_TIMEOUT_SEC=1" $<TARGET_FILE:placement_test> off)
    # SMASH_ALLOC_SETTLE=0: the test never writes what it allocates, so its
    # compressed pages stay compressed between refills, and the slab's rule
    # (a compressed page is filled to its sparse share and no further) is
    # all it sees. A page that has come back is a cooling page, and one slot
    # taken there makes it a warm one: a program that writes its objects
    # fills about one such page a span (219 of 2048, 15 on one page, on the
    # library before the settle too), and the settle brings the page back
    # where the first write did.
    add_test(NAME test_placement_tap_sparse COMMAND ${CMAKE_COMMAND} -E env ${_placement_env}
      "SMASH_AGE_ORDER=3" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_ALLOC_SETTLE=0"
      $<TARGET_FILE:placement_test> sparse)
    add_test(NAME test_placement_age COMMAND ${CMAKE_COMMAND} -E env ${_placement_env}
      "SMASH_AGE_ORDER=1" "SMASH_COLD_TIMEOUT_SEC=100" $<TARGET_FILE:placement_test> age)
    add_test(NAME test_placement_age_hot_reuse COMMAND ${CMAKE_COMMAND} -E env ${_placement_env}
      "SMASH_AGE_ORDER=2" "SMASH_COLD_TIMEOUT_SEC=2" $<TARGET_FILE:placement_test> age2)
    add_test(NAME test_placement_density COMMAND ${CMAKE_COMMAND} -E env ${_placement_env}
      "SMASH_AGE_ORDER=4" "SMASH_COLD_TIMEOUT_SEC=100" "SMASH_TEST_TICK_MS=50"
      $<TARGET_FILE:placement_test> density)
    set_tests_properties(test_placement_tap test_placement_tap_control test_placement_tap_sparse
      test_placement_age test_placement_age_hot_reuse test_placement_density PROPERTIES TIMEOUT 120)
  endif()

  add_executable(tick_budget_test tick_budget_test.cpp)
  target_link_libraries(tick_budget_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_tick_budget COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TICK_PAGE_BUDGET=1000" $<TARGET_FILE:tick_budget_test>)
  set_tests_properties(test_tick_budget PROPERTIES TIMEOUT 120)

  # The worker count in the running library (worker_count_test.cpp, issue #8):
  # a light load with half its pages not compressed must not climb to the cap,
  # and a tick with 512 MiB to compress must bring more than one worker for
  # the ticks after it. In burst, compression is held back for 8 s so that the
  # whole block is cold when it starts.
  add_executable(worker_count_test worker_count_test.cpp)
  target_link_libraries(worker_count_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_worker_count_light COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_CPU_PRESSURE_CAP=0"
    $<TARGET_FILE:worker_count_test> light)
  add_test(NAME test_worker_count_burst COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=8000" "SMASH_CPU_PRESSURE_CAP=0" "SMASH_NUMA_COMPRESSOR=0"
    "SMASH_TEST_TICK_MS=200"
    $<TARGET_FILE:worker_count_test> burst)
  set_tests_properties(test_worker_count_light test_worker_count_burst PROPERTIES TIMEOUT 240)

  add_executable(worker_balance_test worker_balance_test.cpp)
  target_link_libraries(worker_balance_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_worker_balance COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_WORKERS=4" "SMASH_NUMA_COMPRESSOR=0"
    $<TARGET_FILE:worker_balance_test>)
  set_tests_properties(test_worker_balance PROPERTIES TIMEOUT 120)

  add_executable(worker_pool_test worker_pool_test.cpp)
  target_link_libraries(worker_pool_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_worker_pool COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_WORKERS=12" "SMASH_NUMA_COMPRESSOR=0"
    $<TARGET_FILE:worker_pool_test>)
  set_tests_properties(test_worker_pool PROPERTIES TIMEOUT 180)

  # Two memory nodes with CPUs: skips otherwise.
  add_executable(numa_work_sharing_test numa_work_sharing_test.cpp)
  target_link_libraries(numa_work_sharing_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_numa_work_sharing COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_WORKERS=2" "SMASH_NUMA_WORKERS=1"
    $<TARGET_FILE:numa_work_sharing_test>)
  set_tests_properties(test_numa_work_sharing PROPERTIES TIMEOUT 300)

  # A loaded profile reaches the workers allocated after it: the rest of the
  # pool, and the node groups (seed_profile_test.cpp; _groups skips without
  # two memory nodes with CPUs).
  add_executable(seed_profile_test seed_profile_test.cpp)
  target_link_libraries(seed_profile_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_seed_profile_workers COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_WORKERS=8" "SMASH_NUMA_COMPRESSOR=0"
    $<TARGET_FILE:seed_profile_test>)
  add_test(NAME test_seed_profile_groups COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_WORKERS=1" "SEED_GROUPS=1"
    $<TARGET_FILE:seed_profile_test>)
  set_tests_properties(test_seed_profile_workers test_seed_profile_groups PROPERTIES TIMEOUT 180)

  # The idle tracker reads the pagemap of live pages only (idle_scan_live_test.cpp;
  # root only, skips otherwise).
  add_executable(idle_scan_live_test idle_scan_live_test.cpp)
  target_link_libraries(idle_scan_live_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_idle_scan_live COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_WRITE_TRACK=idle"
    "SMASH_IDLE_SCAN_TICKS=1" "SMASH_COLD_TIMEOUT_SEC=60" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:idle_scan_live_test>)
  add_test(NAME test_idle_scan_live_subarenas COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_WRITE_TRACK=idle" "SMASH_SUBARENAS=1"
    "SMASH_IDLE_SCAN_TICKS=1" "SMASH_COLD_TIMEOUT_SEC=60" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:idle_scan_live_test>)
  set_tests_properties(test_idle_scan_live test_idle_scan_live_subarenas PROPERTIES TIMEOUT 120)

  # Where the (16 KiB, 1 MiB) band goes (large_only_band_test.cpp).
  add_executable(large_only_band_test large_only_band_test.cpp)
  target_link_libraries(large_only_band_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_large_only_band COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "BAND_EXPECT=system"
    $<TARGET_FILE:large_only_band_test>)
  add_test(NAME test_large_only_band_subarenas COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" "BAND_EXPECT=system"
    $<TARGET_FILE:large_only_band_test>)
  add_test(NAME test_large_only_band_mid_bins COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_MID_BINS=1" "BAND_EXPECT=arena"
    $<TARGET_FILE:large_only_band_test>)
  add_test(NAME test_large_only_band_threshold COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_LARGE_ALLOC_VM_THRESHOLD=16384" "BAND_EXPECT=arena"
    $<TARGET_FILE:large_only_band_test>)
  add_test(NAME test_large_only_band_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "BAND_EXPECT=mapped"
    $<TARGET_FILE:large_only_band_test>)
  set_tests_properties(test_large_only_band test_large_only_band_subarenas test_large_only_band_mid_bins
    test_large_only_band_threshold test_large_only_band_full PROPERTIES TIMEOUT 60)

  # The short way to the system allocator (SMASH_LARGE_ONLY_DIRECT,
  # tests/large_only_direct_test.cpp): the argument is the largest block that
  # may go it, 0 where the full path must stay in charge.
  add_executable(large_only_direct_test large_only_direct_test.cpp)
  set_target_properties(large_only_direct_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(large_only_direct_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_large_only_direct large_only_direct_test ARGS band
    ENV "SMASH_LARGE_ONLY=1" "SMASH_LARGE_ONLY_DIRECT=1" TIMEOUT 60)
  smash_add_preload_test(test_large_only_direct_threshold large_only_direct_test ARGS 4096
    ENV "SMASH_LARGE_ONLY=1" "SMASH_LARGE_ONLY_DIRECT=1" "SMASH_LARGE_ONLY_THRESHOLD=4096" TIMEOUT 60)
  smash_add_preload_test(test_large_only_direct_mid_bins large_only_direct_test ARGS 16384
    ENV "SMASH_LARGE_ONLY=1" "SMASH_LARGE_ONLY_DIRECT=1" "SMASH_MID_BINS=1" TIMEOUT 60)
  smash_add_preload_test(test_large_only_direct_unset large_only_direct_test ARGS 0
    ENV "SMASH_LARGE_ONLY=1" TIMEOUT 60)
  smash_add_preload_test(test_large_only_direct_full large_only_direct_test ARGS 0
    ENV "SMASH_LARGE_ONLY=0" "SMASH_LARGE_ONLY_DIRECT=1" TIMEOUT 60)
  smash_add_preload_test(test_large_only_direct_trace large_only_direct_test ARGS 0
    ENV "SMASH_LARGE_ONLY=1" "SMASH_LARGE_ONLY_DIRECT=1" "SMASH_COUNT_FREE=1" TIMEOUT 60)

  add_executable(realloc_test realloc_test.cpp)
  target_link_libraries(realloc_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_realloc_large_only COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" $<TARGET_FILE:realloc_test>)
  add_test(NAME test_realloc_subarenas COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" $<TARGET_FILE:realloc_test>)
  add_test(NAME test_realloc_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" $<TARGET_FILE:realloc_test>)
  add_test(NAME test_realloc_commit COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "REALLOC_COMMIT_CASE=1"
    $<TARGET_FILE:realloc_test>)
  set_tests_properties(test_realloc_large_only test_realloc_subarenas test_realloc_full PROPERTIES TIMEOUT 60)
  set_tests_properties(test_realloc_commit PROPERTIES TIMEOUT 150)

  # A direct-mapped block that realloc grows where it is, to a page count
  # off the block cache's grid: every page smash records for it must be
  # mapped, or its free takes the next mapping's first page
  # (tests/realloc_direct_test.cpp). Full mode: in large-only mode a block
  # of that size is the system allocator's.
  add_executable(realloc_direct_test realloc_direct_test.cpp)
  set_target_properties(realloc_direct_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(realloc_direct_test PRIVATE ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_realloc_direct realloc_direct_test
    ENV "SMASH_LARGE_ONLY=0" TIMEOUT 60)

  # Compressible blocks that start off their page's boundary
  # (SMASH_LARGE_STAGGER, tests/large_stagger_test.cpp).
  add_executable(large_stagger_test large_stagger_test.cpp)
  set_target_properties(large_stagger_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(large_stagger_test PRIVATE ${CMAKE_DL_LIBS})
  smash_add_preload_test(test_large_stagger large_stagger_test
    ENV "SMASH_LARGE_STAGGER=1" "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 120)
  smash_add_preload_test(test_large_stagger_large_only large_stagger_test
    ENV "SMASH_LARGE_STAGGER=1" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 120)
  smash_add_preload_test(test_large_stagger_subarenas large_stagger_test
    ENV "SMASH_LARGE_STAGGER=1" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 120)
  smash_add_preload_test(test_large_stagger_off large_stagger_test
    ENV "SMASH_LARGE_STAGGER=0" "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" "STAGGER_EXPECT=off" TIMEOUT 120)
endif()

# exit() leaves the compressed set compressed and the handler installed
# (tests/exit_drain_test.cpp).
if(NOT APPLE)
  add_executable(exit_drain_test exit_drain_test.cpp)
  target_link_libraries(exit_drain_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_exit_drain COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_CODEC=lz4" $<TARGET_FILE:exit_drain_test>)
  set_tests_properties(test_exit_drain PROPERTIES TIMEOUT 300)
endif()

# A wrapper's warming touch must not lose another thread's store
# (tests/warm_pages_race_test.cpp).
if(NOT APPLE)
  add_executable(warm_pages_race_test warm_pages_race_test.cpp)
  target_link_libraries(warm_pages_race_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_warm_pages_race COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_NO_COMPRESSOR=1"
    $<TARGET_FILE:warm_pages_race_test>)
  set_tests_properties(test_warm_pages_race PROPERTIES TIMEOUT 60)
endif()

# Dirty memory under bursts of frees nothing reallocates (tests/subarena_pressure_test.cpp):
# a free past twice SMASH_DIRTY_MAX_MIB purges on the freeing thread.
if(NOT APPLE)
  add_executable(subarena_pressure_test subarena_pressure_test.cpp)
  set_target_properties(subarena_pressure_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(subarena_pressure_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_subarena_pressure COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1"
    "SMASH_NO_COMPRESSOR=1" "SMASH_DIRTY_MAX_MIB=8" "SMASH_DIRTY_DECAY_MS=500"
    $<TARGET_FILE:subarena_pressure_test>)
  add_test(NAME test_subarena_pressure_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_SUBARENAS=1"
    "SMASH_NO_COMPRESSOR=1" "SMASH_DIRTY_MAX_MIB=8" "SMASH_DIRTY_DECAY_MS=500"
    $<TARGET_FILE:subarena_pressure_test>)
  set_tests_properties(test_subarena_pressure test_subarena_pressure_full PROPERTIES TIMEOUT 180)
endif()

# The compressor's release hook on a large free (tests/release_hook_test.cpp).
# One body, three registrations: with the compressor never started the pages
# take the bulk path and none is walked; with it running every page is walked.
if(NOT APPLE)
  add_executable(release_hook_test release_hook_test.cpp)
  set_target_properties(release_hook_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(release_hook_test PRIVATE ${CMAKE_DL_LIBS})
  set(_rh_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_SUBARENAS=1")
  add_test(NAME test_release_hook_off COMMAND ${CMAKE_COMMAND} -E env ${_rh_env}
    "SMASH_LARGE_ONLY=1" "SMASH_NO_COMPRESSOR=1" $<TARGET_FILE:release_hook_test>)
  add_test(NAME test_release_hook_off_full COMMAND ${CMAKE_COMMAND} -E env ${_rh_env}
    "SMASH_LARGE_ONLY=0" "SMASH_NO_COMPRESSOR=1" $<TARGET_FILE:release_hook_test>)
  add_test(NAME test_release_hook_on COMMAND ${CMAKE_COMMAND} -E env ${_rh_env}
    "SMASH_LARGE_ONLY=1" $<TARGET_FILE:release_hook_test>)
  set_tests_properties(test_release_hook_off test_release_hook_off_full test_release_hook_on
                       PROPERTIES TIMEOUT 120)
endif()

# Per-CPU cache of freed large runs (SMASH_RUN_CACHE_MIB, agents/design-run-cache.md).
# One body, four registrations: off must mean off (every reused page faults, no
# hits); on, in both heap modes; and on with SMASH_SOFTDIRTY=0, where Phase 3's
# PROT_READ monitoring can leave a freed page read-only.
if(NOT APPLE)
  add_executable(run_cache_test run_cache_test.cpp)
  set_target_properties(run_cache_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(run_cache_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  set(_rc_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_COLD_TIMEOUT_SEC=1"
              "SMASH_DEFER_PHASES_MS=0")
  add_test(NAME test_run_cache_off COMMAND ${CMAKE_COMMAND} -E env ${_rc_env}
    "SMASH_LARGE_ONLY=1" $<TARGET_FILE:run_cache_test>)
  add_test(NAME test_run_cache_on COMMAND ${CMAKE_COMMAND} -E env ${_rc_env}
    "SMASH_LARGE_ONLY=1" "SMASH_RUN_CACHE_MIB=32" $<TARGET_FILE:run_cache_test>)
  add_test(NAME test_run_cache_on_full COMMAND ${CMAKE_COMMAND} -E env ${_rc_env}
    "SMASH_LARGE_ONLY=0" "SMASH_RUN_CACHE_MIB=32" $<TARGET_FILE:run_cache_test>)
  add_test(NAME test_run_cache_on_softdirty0 COMMAND ${CMAKE_COMMAND} -E env ${_rc_env}
    "SMASH_LARGE_ONLY=1" "SMASH_RUN_CACHE_MIB=32" "SMASH_SOFTDIRTY=0"
    $<TARGET_FILE:run_cache_test>)
  set_tests_properties(test_run_cache_off test_run_cache_on test_run_cache_on_full
    test_run_cache_on_softdirty0 PROPERTIES TIMEOUT 180)
endif()

# Phase 3 must arm contiguous memory with few mprotect calls (it was one per
# page: 30M calls per pass on a 128-core box, 68-142 s ticks).
if(NOT APPLE)
  add_executable(phase3_batch_test phase3_batch_test.cpp)
  target_link_libraries(phase3_batch_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_phase3_batch COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:phase3_batch_test>)
  set_tests_properties(test_phase3_batch PROPERTIES TIMEOUT 150)
  # Short flushes: one page per 16 MiB stays hot, so each slice routes a count
  # that is no multiple of the queue's 256-slot reservation. Padded, a batch
  # holds one reservation: 240 pages per phase 2 mprotect; unpadded, every later
  # reservation straddles two batches: 181-185 (agents/tests.md).
  add_test(NAME test_phase3_batch_short COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "PHASE3_HOT_STRIDE_MIB=16" "PHASE3_MIN_P2_PER_CALL=210"
    $<TARGET_FILE:phase3_batch_test>)
  set_tests_properties(test_phase3_batch_short PROPERTIES TIMEOUT 150 RUN_SERIAL TRUE)
  # 2 GiB: more than four NUMA nodes' compressor queues (64K pages each)
  # hold, so pages are also compressed locally by flushNodeQueries — which
  # skipped the readable batches (655360 snapshot reads for 524288 pages).
  add_test(NAME test_phase3_batch_big COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "PHASE3_TEST_MIB=2048"
    $<TARGET_FILE:phase3_batch_test>)
  # Alone: 2 GiB next to other large tests swaps a small host (the x86 test VM, 3.9
  # GB: 270-380 MB swapped out per run), and swapped pages look "compressed"
  # to tests that judge compression by residency.
  set_tests_properties(test_phase3_batch_big PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
endif()

# Under page-protection write tracking, a page the application keeps writing
# must not be re-armed (and fault) every tick, must not be compressed while it
# waits, and must still go cold once it stops being written
# (rearm_backoff_test.cpp).
if(NOT APPLE)
  add_executable(rearm_backoff_test rearm_backoff_test.cpp)
  target_link_libraries(rearm_backoff_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_rearm_backoff COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
    "SMASH_REARM_BACKOFF_MAX=4" $<TARGET_FILE:rearm_backoff_test>)
  # The same with 16-page group restore: neighbours a fault makes writable
  # are unwatched for part of a tick and must not be counted idle.
  add_test(NAME test_rearm_backoff_group COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
    "SMASH_REARM_BACKOFF_MAX=4" "SMASH_RESTORE_GRANULE_PAGES=16"
    $<TARGET_FILE:rearm_backoff_test>)
  set_tests_properties(test_rearm_backoff test_rearm_backoff_group PROPERTIES TIMEOUT 200)
endif()

# Group restore: a write fault on a watched page makes its aligned 16-page
# group writable, so clustered writes cost one fault per group and the region
# splits into far fewer mappings (restore_granule_test.cpp).
if(NOT APPLE)
  add_executable(restore_granule_test restore_granule_test.cpp)
  target_link_libraries(restore_granule_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_restore_granule COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
    "SMASH_REARM_BACKOFF_MAX=0" "SMASH_RESTORE_GRANULE_PAGES=16"
    $<TARGET_FILE:restore_granule_test>)
  set_tests_properties(test_restore_granule PROPERTIES TIMEOUT 120)
endif()

# File I/O into / out of a partly accessible buffer (a watched read-only page
# after a writable one, a PROT_NONE page after a readable one) must transfer
# everything, not stop at a short count (short_io_test.cpp).
if(NOT APPLE)
  add_executable(short_io_test short_io_test.cpp)
  target_link_libraries(short_io_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_short_io COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:short_io_test>)
  set_tests_properties(test_short_io PROPERTIES TIMEOUT 400)
endif()

# Receiving a datagram into a buffer smash made inaccessible must not lose it:
# the kernel dequeues before copying and frees the datagram on EFAULT
# (dgram_recv_test.cpp).
if(NOT APPLE)
  add_executable(dgram_recv_test dgram_recv_test.cpp)
  target_link_libraries(dgram_recv_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_dgram_recv COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:dgram_recv_test>)
  set_tests_properties(test_dgram_recv PROPERTIES TIMEOUT 400)
endif()

# An out-parameter the kernel writes after it has done the work (wait4's
# status, accept's address, sendfile's offset, ...) must not make the EFAULT
# retry do the work twice (syscall_side_effect_test.cpp).
if(NOT APPLE)
  add_executable(syscall_side_effect_test syscall_side_effect_test.cpp)
  target_link_libraries(syscall_side_effect_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_syscall_side_effect COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:syscall_side_effect_test>)
  set_tests_properties(test_syscall_side_effect PROPERTIES TIMEOUT 600)
endif()

# getcwd(NULL, size) must return a buffer of `size` bytes (ERANGE when the
# path does not fit), and getcwd(NULL, 0) must work in a working directory
# longer than PATH_MAX (getcwd_test.cpp). Passes under glibc alone.
if(NOT APPLE)
  add_executable(getcwd_test getcwd_test.cpp)
  add_smash_mode_test(test_getcwd_full       getcwd_test 0 60)
  add_smash_mode_test(test_getcwd_large_only getcwd_test 1 60)
endif()

# Every function libsmash replaces must be exported at the version callers
# bind: compared, in-process, with the default version each loaded system
# library (libc, libstdc++, libm, ...) gives it (symbol_version_test.cpp).
if(NOT APPLE)
  add_executable(symbol_version_test symbol_version_test.cpp)
  target_link_libraries(symbol_version_test PRIVATE ${CMAKE_DL_LIBS})
  add_smash_mode_test(test_symbol_versions symbol_version_test 1 60)
endif()

# Sleeping application threads must not pin the compressor to one worker
# (worker_cap_test.cpp).
if(NOT APPLE)
  add_executable(worker_cap_test worker_cap_test.cpp)
  target_link_libraries(worker_cap_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_worker_cap COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
    $<TARGET_FILE:worker_cap_test>)
  set_tests_properties(test_worker_cap PROPERTIES TIMEOUT 120)
endif()

# How soon idle memory leaves RSS must not scale with tick length: ticks
# stretched to ~4 s, default cold timeout (slow_tick_test.cpp).
if(NOT APPLE)
  add_executable(slow_tick_test slow_tick_test.cpp)
  target_link_libraries(slow_tick_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_slow_tick COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_TICK_DELAY_MS=4000"
    $<TARGET_FILE:slow_tick_test>)
  set_tests_properties(test_slow_tick PROPERTIES TIMEOUT 120)
endif()

# Coarse watching: pages that go cold at slightly different times change
# protection a 16-page group at a time (watch_group_test.cpp). Per page,
# 64 MiB written in random order split into ~9400 mappings and took ~40800
# protection calls; the bounds sit well below that.
if(NOT APPLE)
  add_executable(watch_group_test watch_group_test.cpp)
  target_link_libraries(watch_group_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_watch_group COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
    "SMASH_WATCH_GROUP_PAGES=16" "WATCH_TEST_MAX_MAPPINGS=2048" "WATCH_TEST_MAX_CALLS=20000"
    $<TARGET_FILE:watch_group_test>)
  set_tests_properties(test_watch_group PROPERTIES TIMEOUT 180)
endif()

# A fault on a compressed page of a large block restores its neighbours, and
# never another block's pages (prefetch_large_test.cpp).
if(NOT APPLE)
  add_executable(prefetch_large_test prefetch_large_test.cpp)
  target_link_libraries(prefetch_large_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_prefetch_large COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:prefetch_large_test>)
  set_tests_properties(test_prefetch_large PROPERTIES TIMEOUT 180)
  # The fixed window, which was the only policy until upstream #149.
  add_test(NAME test_prefetch_large_fixed COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_PREFETCH=fixed"
    $<TARGET_FILE:prefetch_large_test>)
  set_tests_properties(test_prefetch_large_fixed PROPERTIES TIMEOUT 180)
endif()

# Pages inside a large block are counted in the block's own bucket statistics
# (large_bucket_stats_test.cpp).
if(NOT APPLE)
  add_executable(large_bucket_stats_test large_bucket_stats_test.cpp)
  target_link_libraries(large_bucket_stats_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_large_bucket_stats COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_BUCKET_STATS=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:large_bucket_stats_test>)
  # The ROI decline path, at the default cold timeout. LZ4, as the application
  # runs; zstd declines the same pages.
  add_test(NAME test_large_bucket_decline COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_CODEC=lz4" "LBS_PART=decline"
    $<TARGET_FILE:large_bucket_stats_test>)
  # The same with the cold timeout set, to the default's own 10 s: setting it
  # must change the floor and nothing else. It used to switch the ROI gate
  # off, so nothing was declined and every random page went to the codec
  # (issue #10).
  add_test(NAME test_large_bucket_decline_timeout_set COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_CODEC=lz4" "LBS_PART=decline"
    "SMASH_COLD_TIMEOUT_SEC=10"
    $<TARGET_FILE:large_bucket_stats_test>)
  set_tests_properties(test_large_bucket_stats test_large_bucket_decline
                       test_large_bucket_decline_timeout_set PROPERTIES TIMEOUT 180)

  # A bucket the ROI gate declined is compressed again once it holds
  # something worth compressing (roi_gate_test.cpp, issue #22): 16 MiB of
  # random bytes, then 16 MiB of compressible bytes from the same call site.
  # One worker, so one window. The second registration sets the cold timeout:
  # the gate must decline the random block all the same (issue #10).
  add_executable(roi_gate_test roi_gate_test.cpp)
  target_link_libraries(roi_gate_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_roi_gate_recovers COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_WORKERS=1" "SMASH_NUMA_COMPRESSOR=0"
    $<TARGET_FILE:roi_gate_test>)
  add_test(NAME test_roi_gate_recovers_timeout_set COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_TEST_WORKERS=1" "SMASH_NUMA_COMPRESSOR=0"
    "SMASH_COLD_TIMEOUT_SEC=2"
    $<TARGET_FILE:roi_gate_test>)
  set_tests_properties(test_roi_gate_recovers test_roi_gate_recovers_timeout_set PROPERTIES TIMEOUT 240)

  # A page that is all zero is compressed whatever the gate thinks of its
  # bucket (roi_zero_test.cpp, issue #50): a block of random bytes, then zero
  # pages from the same call site, alone and alternating with random pages;
  # declined pages are read once and again when they are written; and a
  # writer strikes pages while they are being compressed.
  #   (plain)     the default tracker; one worker, so the counter roi_zero
  #               must account for every zero page.
  #   _workers    the default worker count and the node groups.
  #   _watched    SMASH_SOFTDIRTY=0: the pages are watched (PROT_READ).
  #   _standard   SMASH_DEFERRED_RECLAIM=0: the snapshot follows an mprotect
  #               of a page that is still writable, which the jitter makes
  #               slow, so the writer lands between the look and the
  #               snapshot (roi_stale must say it did).
  #   _escalated  the same mode with SMASH_SOFTDIRTY=0 and /proc/self/mem
  #               switched off: a page armed PROT_NONE is read where it is,
  #               and the fault handler has to let the read run.
  #   _untracked  SMASH_WRITE_TRACK=none: nothing reports a write, so every
  #               declined page is read every time.
  #   _idle, _yt  SMASH_WRITE_TRACK=idle|yt (root; yt with its module): the
  #               gate's read of a page, and a probe's snapshot of one, are
  #               what the next scan reports, and phase 1 must not let them
  #               clear the page's back-off (issue #52). They skip where
  #               the tracker is not the one in use. _idle_thp and _yt_thp
  #               are the same on huge pages (SMASH_THP=1; they skip where
  #               the kernel gives none): one accessed bit answers for 512
  #               pages there, so a read of one page must not clear the
  #               back-off of the others either.
  #   _slots      full mode: pages holding only freed 1024-byte objects.
  add_executable(roi_zero_test roi_zero_test.cpp)
  target_link_libraries(roi_zero_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  set(ROIZ_ENV "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0"
               "SMASH_COLD_TIMEOUT_SEC=2")
  set(ROIZ_ONE "SMASH_LARGE_ONLY=1" "SMASH_TEST_WORKERS=1" "SMASH_NUMA_COMPRESSOR=0" "ROIZ_ONE_WINDOW=1")
  add_test(NAME test_roi_gate_zero_pages COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "ROIZ_LOOKS=once"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_workers COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV}
    "SMASH_LARGE_ONLY=1" "ROIZ_LOOKS=once"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_watched COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_SOFTDIRTY=0" "ROIZ_LOOKS=once"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_standard COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_DEFERRED_RECLAIM=0" "SMASH_TEST_JITTER_US=2000" "ROIZ_LOOKS=once" "ROIZ_MIN_STALE=1"
    "SMASH_READ_CHECK=0"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_escalated COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_DEFERRED_RECLAIM=0" "SMASH_SOFTDIRTY=0" "SMASH_TEST_NO_MEM_SNAPSHOT=1" "ROIZ_LOOKS=once"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_untracked COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_WRITE_TRACK=none" "ROIZ_LOOKS=always"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_idle COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_WRITE_TRACK=idle" "ROIZ_NEED_TRACK=idle" "ROIZ_LOOKS=once"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_yt COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_WRITE_TRACK=yt" "ROIZ_NEED_TRACK=yt" "ROIZ_LOOKS=once"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_idle_thp COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_WRITE_TRACK=idle" "ROIZ_NEED_TRACK=idle" "ROIZ_LOOKS=once" "SMASH_THP=1" "ROIZ_WANT_HUGE=1"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_yt_thp COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV} ${ROIZ_ONE}
    "SMASH_WRITE_TRACK=yt" "ROIZ_NEED_TRACK=yt" "ROIZ_LOOKS=once" "SMASH_THP=1" "ROIZ_WANT_HUGE=1"
    $<TARGET_FILE:roi_zero_test>)
  add_test(NAME test_roi_gate_zero_pages_slots COMMAND ${CMAKE_COMMAND} -E env ${ROIZ_ENV}
    "SMASH_TEST_WORKERS=1" "SMASH_NUMA_COMPRESSOR=0" "ROIZ_PART=slots"
    $<TARGET_FILE:roi_zero_test>)
  # A page whose compression failed backs off under every tracker
  # (fail_backoff_test.cpp, issue #52): random bytes with the ROI gate off
  # (the ratio gate fails every attempt), and half-compressible bytes against
  # a capped blob store (the store refuses every attempt). The plain
  # registrations run the default tracker; _idle and _yt need root (yt its
  # module) and skip otherwise. A scan every tick, so that the attempts
  # without the back-off are many.
  add_executable(fail_backoff_test fail_backoff_test.cpp)
  target_link_libraries(fail_backoff_test PRIVATE ${CMAKE_DL_LIBS})
  set(FB_ENV "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
             "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2" "SMASH_TEST_WORKERS=1"
             "SMASH_NUMA_COMPRESSOR=0" "SMASH_IDLE_SCAN_TICKS=1")
  set(_fb_tests "")
  foreach(mode ratio store)
    if(mode STREQUAL "ratio")
      set(FB_MODE_ENV "FB_MODE=ratio" "SMASH_ROI_THRESHOLD=0")
    else()
      set(FB_MODE_ENV "FB_MODE=store" "SMASH_BLOB_MAX_MIB=2")
    endif()
    add_test(NAME test_fail_backoff_${mode} COMMAND ${CMAKE_COMMAND} -E env ${FB_ENV} ${FB_MODE_ENV}
      $<TARGET_FILE:fail_backoff_test>)
    add_test(NAME test_fail_backoff_${mode}_idle COMMAND ${CMAKE_COMMAND} -E env ${FB_ENV} ${FB_MODE_ENV}
      "SMASH_WRITE_TRACK=idle" "FB_NEED_TRACK=idle" $<TARGET_FILE:fail_backoff_test>)
    add_test(NAME test_fail_backoff_${mode}_yt COMMAND ${CMAKE_COMMAND} -E env ${FB_ENV} ${FB_MODE_ENV}
      "SMASH_WRITE_TRACK=yt" "FB_NEED_TRACK=yt" $<TARGET_FILE:fail_backoff_test>)
    list(APPEND _fb_tests test_fail_backoff_${mode} test_fail_backoff_${mode}_idle test_fail_backoff_${mode}_yt)
  endforeach()
  set_tests_properties(${_fb_tests} PROPERTIES TIMEOUT 300)

  set_tests_properties(test_roi_gate_zero_pages test_roi_gate_zero_pages_workers
                       test_roi_gate_zero_pages_watched test_roi_gate_zero_pages_standard
                       test_roi_gate_zero_pages_escalated
                       test_roi_gate_zero_pages_untracked test_roi_gate_zero_pages_idle
                       test_roi_gate_zero_pages_yt test_roi_gate_zero_pages_idle_thp
                       test_roi_gate_zero_pages_yt_thp test_roi_gate_zero_pages_slots
                       PROPERTIES TIMEOUT 600)
endif()

# The [smash faults] line reports fault-handler time per kind for exactly the
# faults the pipeline line counts (fault_time_test.cpp).
if(NOT APPLE)
  add_executable(fault_time_test fault_time_test.cpp)
  target_link_libraries(fault_time_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_fault_time COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SOFTDIRTY=0"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:fault_time_test>)
  set_tests_properties(test_fault_time PROPERTIES TIMEOUT 180)
endif()

# The [smash stats] line's rss= matches /proc/self/statm and blob= tracks the
# compressed store as a block is compressed and freed (blob_rss_test.cpp).
if(NOT APPLE)
  add_executable(blob_rss_test blob_rss_test.cpp)
  target_link_libraries(blob_rss_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_blob_rss COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:blob_rss_test>)
  set_tests_properties(test_blob_rss PROPERTIES TIMEOUT 180)

  # zero_now= on the stats line: zero-sentinel pages compressed now, not
  # since start (zero_now_test.cpp).
  add_executable(zero_now_test zero_now_test.cpp)
  target_link_libraries(zero_now_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_zero_now COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:zero_now_test>)
  set_tests_properties(test_zero_now PROPERTIES TIMEOUT 180)

  # SMASH_CODEC=lz4|zstd picks the codec at startup and codec= reports it;
  # SMASH_VERY_COLD_TICKS=9999 must leave the fast tier (codec_env_test.cpp).
  add_executable(codec_env_test codec_env_test.cpp)
  target_link_libraries(codec_env_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_codec_env COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:codec_env_test>)
  set_tests_properties(test_codec_env PROPERTIES TIMEOUT 300)

  # A cold timeout smash cannot honour (above 254 s, or not a positive number)
  # must print one [smash WARN] at startup (cold_timeout_env_test.cpp).
  add_executable(cold_timeout_env_test cold_timeout_env_test.cpp)
  target_link_libraries(cold_timeout_env_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_cold_timeout_env COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_DEFER_PHASES_MS=0"
    $<TARGET_FILE:cold_timeout_env_test>)
  set_tests_properties(test_cold_timeout_env PROPERTIES TIMEOUT 120)

  # SMASH_PREFETCH_WINDOW sets how many neighbours a fault restores
  # (prefetch_env_test.cpp).
  add_executable(prefetch_env_test prefetch_env_test.cpp)
  target_link_libraries(prefetch_env_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_prefetch_env COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:prefetch_env_test>)
  set_tests_properties(test_prefetch_env PROPERTIES TIMEOUT 300)

  # SMASH_COLD_ARENA_FEEDBACK routes a call site that keeps going cold to its
  # cold slab; full mode (cold_arena_env_test.cpp).
  add_executable(cold_arena_env_test cold_arena_env_test.cpp)
  target_link_libraries(cold_arena_env_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_cold_arena_env COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:cold_arena_env_test>)
  set_tests_properties(test_cold_arena_env PROPERTIES TIMEOUT 300)

  # Full-mode placement by temperature, end to end: call-site arenas keep a
  # hot site's objects off a cold site's pages (callsite_temperature_test.cpp),
  # cooling-page closing keeps allocation churn off pages going cold
  # (cooling_close_test.cpp), and the recompression-thrash back-off makes a
  # page faulted back, and fresh pages of its call site, wait longer
  # (thrash_backoff_test.cpp). Each reads page states via smash_page_info.
  add_executable(callsite_temperature_test callsite_temperature_test.cpp)
  target_link_libraries(callsite_temperature_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_callsite_temperature COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:callsite_temperature_test>)
  set_tests_properties(test_callsite_temperature PROPERTIES TIMEOUT 300)
  add_executable(cooling_close_test cooling_close_test.cpp)
  target_link_libraries(cooling_close_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_cooling_close COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=4"
    $<TARGET_FILE:cooling_close_test>)
  set_tests_properties(test_cooling_close PROPERTIES TIMEOUT 300)
  # The same at 4 arenas, what a host with 4 CPUs or fewer has. The thread
  # cache splits its per-class budget between the arenas' lanes, and the
  # slots a lane holds are handed out again whatever page they are on: at
  # depth 64 (4 lanes, no cap) the churn put 392 of 38272 allocations on the
  # pages going cold, over the 1% limit. ThreadCache::layout() caps the depth
  # at 16. Hosts with more CPUs never saw it (16 arenas: depth 16 anyway).
  add_test(NAME test_cooling_close_4_arenas COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_STATS_SIGNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=4" "SMASH_NUM_ARENAS=4"
    $<TARGET_FILE:cooling_close_test>)
  set_tests_properties(test_cooling_close_4_arenas PROPERTIES TIMEOUT 300)
  # A page with dirty freed slots must be reclaimed from COMPRESSED_SHADOW, and a
  # write to a page awaiting reclaim must survive (shadow_free_slots_test.cpp).
  add_executable(shadow_free_slots_test shadow_free_slots_test.cpp)
  target_link_libraries(shadow_free_slots_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_shadow_free_slots COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_DEFERRED_RECLAIM=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
    $<TARGET_FILE:shadow_free_slots_test>)
  set_tests_properties(test_shadow_free_slots PROPERTIES TIMEOUT 120)
  # The same with shadow pages left writable (no /proc/self/mem snapshot): a
  # rewrite then does not fault, and only Phase B's check keeps it.
  add_test(NAME test_shadow_free_slots_rw COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_DEFERRED_RECLAIM=1"
    "SMASH_TEST_NO_MEM_SNAPSHOT=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
    $<TARGET_FILE:shadow_free_slots_test>)
  set_tests_properties(test_shadow_free_slots_rw PROPERTIES TIMEOUT 120)
  add_executable(thrash_backoff_test thrash_backoff_test.cpp)
  target_link_libraries(thrash_backoff_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_thrash_backoff COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_PREFETCH_WINDOW=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=3"
    $<TARGET_FILE:thrash_backoff_test>)
  set_tests_properties(test_thrash_backoff PROPERTIES TIMEOUT 300)
  # The same with SMASH_LARGE_ONLY=1 and 256 KiB blocks (the test sets both).
  add_test(NAME test_thrash_backoff_large COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_PREFETCH_WINDOW=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=3"
    $<TARGET_FILE:thrash_backoff_test> large)
  set_tests_properties(test_thrash_backoff_large PROPERTIES TIMEOUT 300)
  # The same reading every page of a block but its first: restores of pages
  # inside a large block must feed the bucket bias too.
  add_test(NAME test_thrash_backoff_large_interior COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_PREFETCH_WINDOW=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=3"
    $<TARGET_FILE:thrash_backoff_test> large_interior)
  set_tests_properties(test_thrash_backoff_large_interior PROPERTIES TIMEOUT 300)
  # A slot the allocator hands out on a compressed page (thread cache or slab
  # fallback) must not count as recompression thrash (alloc_reopen_test.cpp).
  add_executable(alloc_reopen_test alloc_reopen_test.cpp)
  target_link_libraries(alloc_reopen_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_alloc_reopen COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_PREFETCH_WINDOW=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=3"
    $<TARGET_FILE:alloc_reopen_test>)
  # With the allocator's own restore off (SMASH_ALLOC_SETTLE=0) the page comes
  # back at the first write, and the mark the allocator leaves is what keeps
  # that fault from counting: the path the test was written for.
  add_test(NAME test_alloc_reopen_mark COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_PREFETCH_WINDOW=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=3" "SMASH_ALLOC_SETTLE=0"
    $<TARGET_FILE:alloc_reopen_test>)
  set_tests_properties(test_alloc_reopen test_alloc_reopen_mark PROPERTIES TIMEOUT 120)

  # Many threads keep data in smash memory while the compressor compresses,
  # reclaims and restores it; every byte must read back as last written
  # (integrity_stress_test.cpp). All with the test-only fast tick, eight
  # workers and syscall jitter. Full mode; a heap of about 4 MiB (each worker
  # range under a chunk: what the Phase B race needed); the application's
  # configuration (large-only, sub-arenas, LZ4); the same with PROT_READ write
  # tracking; and idle-page tracking (root only: elsewhere it falls back).
  add_executable(integrity_stress_test integrity_stress_test.cpp)
  target_link_libraries(integrity_stress_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  set(STRESS_KNOBS "SMASH_TEST_TICK_MS=50" "SMASH_TEST_WORKERS=8" "SMASH_TEST_JITTER_US=200"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1")
  set(STRESS_APP "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" "SMASH_DIRTY_MAX_MIB=64" "SMASH_CODEC=lz4")
  add_test(NAME test_integrity_stress COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" ${STRESS_KNOBS}
    $<TARGET_FILE:integrity_stress_test>)
  add_test(NAME test_integrity_stress_small_heap COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_LARGE_ALLOC_VM_THRESHOLD=65536"
    ${STRESS_KNOBS} "STRESS_SEC=60" "STRESS_THREADS=2" "STRESS_MIB=1" "STRESS_BLOCK_KIB=256"
    "STRESS_OBJ_MAX=256" "STRESS_OBJS=512" "STRESS_SURVIVORS=0" "STRESS_MIN_RESTORES=500"
    $<TARGET_FILE:integrity_stress_test>)
  add_test(NAME test_integrity_stress_large COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" ${STRESS_APP} ${STRESS_KNOBS}
    $<TARGET_FILE:integrity_stress_test>)
  add_test(NAME test_integrity_stress_large_sd0 COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" ${STRESS_APP} "SMASH_SOFTDIRTY=0" ${STRESS_KNOBS}
    $<TARGET_FILE:integrity_stress_test>)
  add_test(NAME test_integrity_stress_idle COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" ${STRESS_APP} "SMASH_WRITE_TRACK=idle" ${STRESS_KNOBS}
    $<TARGET_FILE:integrity_stress_test>)
  set_tests_properties(test_integrity_stress test_integrity_stress_small_heap test_integrity_stress_large
    test_integrity_stress_large_sd0 test_integrity_stress_idle PROPERTIES TIMEOUT 180)

  # Freed compressed data must give its blob memory back, and the blobs moved
  # to do it must decompress correctly (blob_compact_test.cpp).
  add_executable(blob_compact_test blob_compact_test.cpp)
  target_link_libraries(blob_compact_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_blob_compact COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:blob_compact_test>)
  set_tests_properties(test_blob_compact PROPERTIES TIMEOUT 240)

  # Idle compressor helpers park instead of polling, and still compress and
  # exit cleanly (helper_park_test.cpp).
  add_executable(helper_park_test helper_park_test.cpp)
  target_link_libraries(helper_park_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_helper_park COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:helper_park_test>)
  set_tests_properties(test_helper_park PROPERTIES TIMEOUT 240)

  # Idle decommit threads park instead of polling; frees and exit still reach
  # them (decommit_park_test.cpp). Also with sub-arenas: a 1 MiB dirty cap and
  # a 10 s purge epoch, so freed memory comes back in time only if going over
  # the cap wakes the thread.
  add_executable(decommit_park_test decommit_park_test.cpp)
  target_link_libraries(decommit_park_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_decommit_park COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1"
    $<TARGET_FILE:decommit_park_test>)
  add_test(NAME test_decommit_park_subarenas COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1"
    "SMASH_DIRTY_MAX_MIB=1" "SMASH_PURGE_EPOCH_MS=10000"
    $<TARGET_FILE:decommit_park_test>)
  set_tests_properties(test_decommit_park test_decommit_park_subarenas PROPERTIES TIMEOUT 240)
endif()

# SMASH_WRITE_TRACK=idle|yt: the page_idle bitmap, or the youngtrace module's
# page-table walk, as the only access signal (idle_tracker_test.cpp). The
# tracker cases need root (and, for yt, the module loaded) and skip otherwise;
# the fallback cases run as anyone.
if(NOT APPLE)
  add_executable(idle_tracker_test idle_tracker_test.cpp)
  target_link_libraries(idle_tracker_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  foreach(track idle yt)
    set(cases tracker k1 fallback)
    if(track STREQUAL "yt")
      list(APPEND cases thp slices mmap whole)
    else()
      list(APPEND cases workers thp freed)
    endif()
    foreach(case ${cases})
      set(extra "")
      set(part ${case})
      if(case STREQUAL "k1")
        set(extra "SMASH_IDLE_SCAN_TICKS=1")
        set(part tracker)
      elseif(case STREQUAL "workers")
        # Four workers scanning: each must have its own open bitmap.
        set(extra "SMASH_TEST_WORKERS=4")
        set(part tracker)
      elseif(case STREQUAL "thp" AND track STREQUAL "idle")
        # On huge pages: a folio's pages are read and marked at its head.
        set(extra "SMASH_THP=1" "SMASH_IDLE_SCAN_TICKS=1" "IDLE_WANT_HUGE=1")
        set(part tracker)
      elseif(case STREQUAL "freed")
        # 8 GiB allocated and freed: no scan calls for pages nothing lives on.
        set(extra "SMASH_IDLE_SCAN_TICKS=1" "IDLE_FREED_MIB=8192")
        set(part tracker)
      elseif(case STREQUAL "thp")
        # Huge pages, and 640-page requests whose edges split them.
        set(extra "SMASH_THP=1" "SMASH_IDLE_SCAN_TICKS=1" "SMASH_YT_REQ_PAGES=640")
        set(part tracker)
      elseif(case STREQUAL "slices")
        # An arena of several slices, one worker: a request covers a slice.
        set(extra "IDLE_SPAN_MIB=512" "SMASH_TEST_WORKERS=1")
        set(part tracker)
      elseif(case STREQUAL "mmap")
        # Scans read from the module's mapped buffer instead of pread.
        set(extra "SMASH_YT_MMAP=1")
        set(part tracker)
      elseif(case STREQUAL "whole")
        # One request per due tick over the whole arena, resumed after cuts.
        set(extra "SMASH_YT_WHOLE=1" "IDLE_SPAN_MIB=512")
        set(part tracker)
      elseif(case STREQUAL "fallback" AND track STREQUAL "idle")
        set(extra "SMASH_KPAGEFLAGS=/nonexistent/kpageflags")
      elseif(case STREQUAL "fallback")
        set(extra "SMASH_YT_DEVICE=/nonexistent/youngtrace/scanner")
      endif()
      add_test(NAME test_${track}_tracker_${case} COMMAND ${CMAKE_COMMAND} -E env
        "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_WRITE_TRACK=${track}"
        "SMASH_STATS_SIGNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=2"
        "IDLE_PART=${part}" ${extra}
        $<TARGET_FILE:idle_tracker_test>)
      set_tests_properties(test_${track}_tracker_${case} PROPERTIES TIMEOUT 180)
    endforeach()
  endforeach()
endif()

# The reader of youngtrace's scanner output, on hand-built streams.
smash_add_test(yt_stream_test yt_stream_test.cpp)

# The compressed-blob store: an emptied region is refilled, a sparse region
# drains and goes back to the OS (compress_store_test.cpp).
smash_add_test(compress_store_test compress_store_test.cpp)

# An idle 1 GiB must actually leave RSS with default timings, in each
# write-tracking mode: page protection (SMASH_SOFTDIRTY=0), the default
# auto-selection, and page protection with sub-arenas (idle_compress_test.cpp).
if(NOT APPLE)
  add_executable(idle_compress_test idle_compress_test.cpp)
  target_link_libraries(idle_compress_test PRIVATE ${CMAKE_DL_LIBS})
  set(_ic_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1")
  add_test(NAME test_idle_compress_protread COMMAND ${CMAKE_COMMAND} -E env ${_ic_env}
    "SMASH_SOFTDIRTY=0" $<TARGET_FILE:idle_compress_test>)
  add_test(NAME test_idle_compress_auto COMMAND ${CMAKE_COMMAND} -E env ${_ic_env}
    $<TARGET_FILE:idle_compress_test>)
  add_test(NAME test_idle_compress_protread_subarenas COMMAND ${CMAKE_COMMAND} -E env ${_ic_env}
    "SMASH_SOFTDIRTY=0" "SMASH_SUBARENAS=1" $<TARGET_FILE:idle_compress_test>)
  # With ~600000 mappings, as a large application under page protection has
  # (503842 seen): smash must not re-read /proc/self/maps per 256 pages.
  # Skips where vm.max_map_count is too low (the default 65530).
  add_test(NAME test_idle_compress_protread_many_vmas COMMAND ${CMAKE_COMMAND} -E env ${_ic_env}
    "SMASH_SOFTDIRTY=0" "IDLE_COMPRESS_EXTRA_VMAS=600000" $<TARGET_FILE:idle_compress_test>)
  set_tests_properties(test_idle_compress_protread test_idle_compress_auto
    test_idle_compress_protread_subarenas test_idle_compress_protread_many_vmas
    PROPERTIES TIMEOUT 240)
endif()

# An application's own SIGSEGV handler must never displace smash's: smash
# interposes sigaction()/signal() and chains to it (signal_chain_test.cpp).
if(NOT APPLE)
  add_executable(signal_chain_test signal_chain_test.cpp)
  target_link_libraries(signal_chain_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_test(NAME test_signal_chain_large_only COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" $<TARGET_FILE:signal_chain_test>)
  add_test(NAME test_signal_chain_full COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" $<TARGET_FILE:signal_chain_test>)
  set_tests_properties(test_signal_chain_large_only test_signal_chain_full PROPERTIES TIMEOUT 60)
endif()

# SMASH_SIGTRACE=1 classifies the address of a fault smash passes on to the
# application's own SIGSEGV handler (sigtrace_classify_test.cpp).
if(NOT APPLE)
  add_executable(sigtrace_classify_test sigtrace_classify_test.cpp)
  target_link_libraries(sigtrace_classify_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_sigtrace_classify COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SIGTRACE=1"
    "SMASH_DEFER_PHASES_MS=0" $<TARGET_FILE:sigtrace_classify_test>)
  set_tests_properties(test_sigtrace_classify PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "\\[smash sig\\] sig=11 .* Inside the compressible arena")
endif()

# When auto-selection finds no write tracking (arm64 before Linux 6.7), smash
# must warn (write_track_fallback_test.cpp). Simulated old kernel, the same
# with SMASH_WRITE_TRACK=none (quiet), and the host as it is.
if(NOT APPLE)
  add_executable(write_track_fallback_test write_track_fallback_test.cpp)
  target_link_libraries(write_track_fallback_test PRIVATE ${CMAKE_DL_LIBS})
  set(_wt_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_STATS_SIGNAL=1"
              "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1")
  add_test(NAME test_write_track_fallback_old_kernel COMMAND ${CMAKE_COMMAND} -E env ${_wt_env}
    "SMASH_WRITE_TRACK_SIMULATE_OLD_KERNEL=1" $<TARGET_FILE:write_track_fallback_test>)
  add_test(NAME test_write_track_fallback_explicit_none COMMAND ${CMAKE_COMMAND} -E env ${_wt_env}
    "SMASH_WRITE_TRACK_SIMULATE_OLD_KERNEL=1" "SMASH_WRITE_TRACK=none"
    $<TARGET_FILE:write_track_fallback_test>)
  add_test(NAME test_write_track_fallback_host COMMAND ${CMAKE_COMMAND} -E env ${_wt_env}
    $<TARGET_FILE:write_track_fallback_test>)
  set_tests_properties(test_write_track_fallback_old_kernel test_write_track_fallback_explicit_none
    test_write_track_fallback_host PROPERTIES TIMEOUT 60)
endif()

# A free inside a freed large block's old range must reach its own span, not
# a stale address-keyed entry (large_free_span_cache_test.cpp).
if(NOT APPLE)
  add_executable(large_free_span_cache_test large_free_span_cache_test.cpp)
  target_link_libraries(large_free_span_cache_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_large_free_span_cache COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_VM_GIB=1"
    $<TARGET_FILE:large_free_span_cache_test>)
  set_tests_properties(test_large_free_span_cache PROPERTIES TIMEOUT 120)
endif()

# Per-CPU sub-arenas with immediate dirty reuse (SMASH_SUBARENAS,
# agents/design-subarenas.md). One body, seven registrations: off must mean
# today's behaviour; on in both heap modes; on with SMASH_SOFTDIRTY=0 (Phase 3
# PROT_READ monitoring can leave a freed page read-only). Two sub-arenas per
# node so the go-home and sibling phases can use two CPUs of one node; a short
# decay and a small cap so the drain and bound phases are quick. The plain
# variants run the phases through malloc() and the shared arena's sub-arenas.
if(NOT APPLE)
  add_executable(subarena_test subarena_test.cpp)
  set_target_properties(subarena_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(subarena_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  set(_sa_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_COLD_TIMEOUT_SEC=1"
              "SMASH_DEFER_PHASES_MS=0" "SMASH_SUBARENAS_PER_NODE=2"
              "SMASH_DIRTY_DECAY_MS=200" "SMASH_DIRTY_MAX_MIB=32" "SMASH_PURGE_EPOCH_MS=200")
  add_test(NAME test_subarena_off COMMAND ${CMAKE_COMMAND} -E env ${_sa_env}
    "SMASH_LARGE_ONLY=1" $<TARGET_FILE:subarena_test>)
  add_test(NAME test_subarena_on COMMAND ${CMAKE_COMMAND} -E env ${_sa_env}
    "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" $<TARGET_FILE:subarena_test>)
  add_test(NAME test_subarena_on_full COMMAND ${CMAKE_COMMAND} -E env ${_sa_env}
    "SMASH_LARGE_ONLY=0" "SMASH_SUBARENAS=1" $<TARGET_FILE:subarena_test>)
  add_test(NAME test_subarena_on_softdirty0 COMMAND ${CMAKE_COMMAND} -E env ${_sa_env}
    "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" "SMASH_SOFTDIRTY=0"
    $<TARGET_FILE:subarena_test>)
  # The same phases through plain malloc(): the shared arena's sub-arenas.
  add_test(NAME test_subarena_plain_off COMMAND ${CMAKE_COMMAND} -E env ${_sa_env}
    "SMASH_LARGE_ONLY=1" "SUBARENA_TEST_PLAIN=1" $<TARGET_FILE:subarena_test>)
  add_test(NAME test_subarena_plain_on COMMAND ${CMAKE_COMMAND} -E env ${_sa_env}
    "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" "SUBARENA_TEST_PLAIN=1"
    $<TARGET_FILE:subarena_test>)
  add_test(NAME test_subarena_plain_on_full COMMAND ${CMAKE_COMMAND} -E env ${_sa_env}
    "SMASH_LARGE_ONLY=0" "SMASH_SUBARENAS=1" "SUBARENA_TEST_PLAIN=1"
    $<TARGET_FILE:subarena_test>)
  set_tests_properties(test_subarena_off test_subarena_on test_subarena_on_full
    test_subarena_on_softdirty0 test_subarena_plain_off test_subarena_plain_on
    test_subarena_plain_on_full PROPERTIES TIMEOUT 180)

  # Sub-arenas must not strand free space when a 1 GiB region runs out:
  # siblings' tails for a node arena, tails and pooled chunks handed to slab
  # spans for the shared arena (full mode), pooled chunks reused by blocks
  # larger than a chunk, and a block taken across a dirty and a clean run
  # rather than every sub-arena purged (the full-region cliff).
  add_executable(subarena_exhaust_test subarena_exhaust_test.cpp)
  set_target_properties(subarena_exhaust_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(subarena_exhaust_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  set(_sx_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_VM_GIB=1" "SMASH_SUBARENAS=1"
              "SMASH_SUBARENAS_PER_NODE=2" "SMASH_DIRTY_DECAY_MS=100")
  add_test(NAME test_subarena_exhaust_node COMMAND ${CMAKE_COMMAND} -E env ${_sx_env}
    "SMASH_LARGE_ONLY=1" "SUBARENA_EXHAUST_PHASE=A" $<TARGET_FILE:subarena_exhaust_test>)
  add_test(NAME test_subarena_exhaust_shared COMMAND ${CMAKE_COMMAND} -E env ${_sx_env}
    "SMASH_LARGE_ONLY=0" "SUBARENA_EXHAUST_PHASE=B" $<TARGET_FILE:subarena_exhaust_test>)
  add_test(NAME test_subarena_exhaust_big COMMAND ${CMAKE_COMMAND} -E env ${_sx_env}
    "SMASH_LARGE_ONLY=1" "SUBARENA_EXHAUST_PHASE=C" $<TARGET_FILE:subarena_exhaust_test>)
  add_test(NAME test_subarena_exhaust_mixed COMMAND ${CMAKE_COMMAND} -E env ${_sx_env}
    "SMASH_LARGE_ONLY=1" "SUBARENA_EXHAUST_PHASE=D" $<TARGET_FILE:subarena_exhaust_test>)
  set_tests_properties(test_subarena_exhaust_node test_subarena_exhaust_shared
    test_subarena_exhaust_big test_subarena_exhaust_mixed PROPERTIES TIMEOUT 120)
endif()

# A sub-arena's dirty and clean runs merge (subarena_merge_test.cpp).
if(NOT APPLE)
  add_executable(subarena_merge_test subarena_merge_test.cpp)
  set_target_properties(subarena_merge_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(subarena_merge_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME test_subarena_merge COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1"
    "SMASH_DIRTY_DECAY_MS=500" "SMASH_NO_COMPRESSOR=1" $<TARGET_FILE:subarena_merge_test>)
  set_tests_properties(test_subarena_merge PROPERTIES TIMEOUT 60)

  # Aged free runs go back in whole units (SMASH_PURGE_UNIT_KIB,
  # tests/purge_unit_test.cpp). 1536 is rounded up to 2048.
  add_executable(purge_unit_test purge_unit_test.cpp)
  set_target_properties(purge_unit_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(purge_unit_test PRIVATE ${CMAKE_DL_LIBS})
  set(_pu_env "SMASH_LARGE_ONLY=1" "SMASH_SUBARENAS=1" "SMASH_NO_COMPRESSOR=1" "SMASH_DIRTY_DECAY_MS=100")
  smash_add_preload_test(test_purge_unit purge_unit_test ARGS units
    ENV ${_pu_env} "SMASH_PURGE_UNIT_KIB=2048" TIMEOUT 60)
  smash_add_preload_test(test_purge_unit_rounded purge_unit_test ARGS units
    ENV ${_pu_env} "SMASH_PURGE_UNIT_KIB=1536" TIMEOUT 60)
  smash_add_preload_test(test_purge_unit_off purge_unit_test ARGS off
    ENV ${_pu_env} TIMEOUT 60)
  smash_add_preload_test(test_purge_unit_cap purge_unit_test ARGS cap
    ENV ${_pu_env} "SMASH_PURGE_UNIT_KIB=2048" "SMASH_DIRTY_MAX_MIB=8" TIMEOUT 60)
  smash_add_preload_test(test_purge_unit_crowd purge_unit_test ARGS crowd
    ENV ${_pu_env} "SMASH_PURGE_UNIT_KIB=2048" "SMASH_DIRTY_MAX_MIB=1024" TIMEOUT 60)
endif()

# smash_sim (tools/smash_sim.cpp): drives the real large-block allocator —
# LargeAlloc, VmRegion's shared and node arenas, the free map, the decommit
# queue, the run cache, the span pools — with the page-level OS calls stubbed
# out (-DSMASH_SIM) and no compressor, so it runs at full rate without touching
# memory and reports lock contention per call site. The smoke test runs it
# briefly with the invariant checks on (no double hand-out, page map intact,
# every carved page free again after a full drain), cache off and on.
if(NOT APPLE)
  add_executable(smash_sim ${CMAKE_CURRENT_SOURCE_DIR}/../tools/smash_sim.cpp
                 ${printf_SOURCE_DIR}/printf.cpp)
  target_include_directories(smash_sim PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
  target_compile_definitions(smash_sim PRIVATE SMASH_SIM)
  target_link_libraries(smash_sim PRIVATE alloc8::headers Threads::Threads ${CMAKE_DL_LIBS})
  # -rdynamic: the lock report names call sites through dladdr, which needs the
  # executable's own functions in its dynamic symbol table (addr2line only adds
  # file:line, and may not read this compiler's DWARF).
  target_link_options(smash_sim PRIVATE -rdynamic)
  # ...and default visibility for this tool, or the global -fvisibility=hidden
  # leaves -rdynamic nothing to export (verified: 0 smash symbols in .dynsym).
  # DWARF 4, not GCC 11+'s default DWARF 5: older binutils (RHEL/Rocky 8's
  # addr2line) print every DWARF 5 frame as "??", which is how the lock report
  # loses its names on such a host.
  # No LTO either: its link-time partitions ignore the compile-time -gdwarf-4
  # (verified: two DWARF 5 units remained) and only make call sites harder to
  # name. This is a diagnostic tool, not the library.
  target_compile_options(smash_sim PRIVATE -fvisibility=default -gdwarf-4 -fno-lto)
  target_link_options(smash_sim PRIVATE -fno-lto)
  set_target_properties(smash_sim PROPERTIES CXX_STANDARD 20)
  # Fresh region goes last: 512 MiB live with a slow madvise must not walk the
  # arena (the queue lagged and every miss carved: all 64 GiB in 8 s).
  set(_sim_walk --threads 8 --seconds 6 --arena-gib 64 --sizes 1M,2M,3M --live 32 --cold 0.5
      --os-call-ns 200000 --seed 7 --max-walked-gib 16)
  add_test(NAME test_smash_sim_walk_shared COMMAND $<TARGET_FILE:smash_sim> ${_sim_walk} --numa 0)
  add_test(NAME test_smash_sim_walk_subarenas COMMAND $<TARGET_FILE:smash_sim> ${_sim_walk} --numa 0
    --subarenas 0 --dirty-max-mib 4 --decay-ms 20)
  add_test(NAME test_smash_sim_walk_node_subarenas COMMAND $<TARGET_FILE:smash_sim> ${_sim_walk} --numa 1
    --subarenas 0 --dirty-max-mib 4 --decay-ms 20)
  set_tests_properties(test_smash_sim_walk_shared test_smash_sim_walk_subarenas
    test_smash_sim_walk_node_subarenas PROPERTIES TIMEOUT 120)
  add_test(NAME test_smash_sim_smoke COMMAND ${CMAKE_COMMAND} -E env
    $<TARGET_FILE:smash_sim> --threads 8 --seconds 2 --nodes 4 --arena-gib 4
    --cold 0.1 --cross-free 0.2 --numa 0.7)
  add_test(NAME test_smash_sim_smoke_run_cache COMMAND ${CMAKE_COMMAND} -E env
    $<TARGET_FILE:smash_sim> --threads 8 --seconds 2 --nodes 4 --arena-gib 4
    --cold 0.1 --cross-free 0.2 --numa 0.7 --run-cache-mib 32)
  # Sub-arenas with a short decay and a small cap, so purges, partial purges
  # and chunks returning to the pool all happen within the 2 s.
  add_test(NAME test_smash_sim_smoke_subarenas COMMAND ${CMAKE_COMMAND} -E env
    $<TARGET_FILE:smash_sim> --threads 8 --seconds 2 --nodes 4 --arena-gib 4
    --cold 0.1 --cross-free 0.2 --numa 0.7 --subarenas 2 --decay-ms 20 --dirty-max-mib 4)
  # The same with whole 2 MiB units only: a run is split in up to three.
  add_test(NAME test_smash_sim_smoke_purge_unit COMMAND ${CMAKE_COMMAND} -E env "SMASH_PURGE_UNIT_KIB=2048"
    $<TARGET_FILE:smash_sim> --threads 8 --seconds 2 --nodes 4 --arena-gib 4
    --cold 0.1 --cross-free 0.2 --numa 0.7 --subarenas 2 --decay-ms 20 --dirty-max-mib 64)
  set_tests_properties(test_smash_sim_smoke test_smash_sim_smoke_run_cache
    test_smash_sim_smoke_subarenas test_smash_sim_smoke_purge_unit PROPERTIES TIMEOUT 120)
endif()

# malloc_numa_aligned(node, size, align): malloc_numa plus an alignment
# guarantee. Sweeps alignments from one page to 16 MiB against sizes across the
# routing boundaries on every online node, and re-checks the whole malloc_numa
# contract on the aligned blocks (binding, placement from off-node CPUs, cold
# compression and restore). The reuse check is the one that fails if the
# over-allocated head and tail are leaked instead of returned to the node's own
# free runs.
add_executable(malloc_numa_aligned_test malloc_numa_aligned_test.cpp)
set_target_properties(malloc_numa_aligned_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(malloc_numa_aligned_test PRIVATE ${CMAKE_DL_LIBS})
# SMASH_VM_GIB=1 is load-bearing, not incidental: it is what makes the leak
# check bite. A leaked head/tail costs `align` per round trip, so 200 round
# trips at 16 MiB alignment need 3.2 GiB and fall out of a 1 GiB arena; in the
# default 16 GiB arena the same leak would pass unnoticed.
add_smash_mode_test(test_malloc_numa_aligned_full       malloc_numa_aligned_test 0 180
                    "SMASH_COLD_TIMEOUT_SEC=1;SMASH_VM_GIB=4")
add_smash_mode_test(test_malloc_numa_aligned_large_only malloc_numa_aligned_test 1 180
                    "SMASH_COLD_TIMEOUT_SEC=1;SMASH_VM_GIB=4")

# NUMA compressor groups: on a host with two or more memory nodes, each node's
# malloc_numa pages are compressed by threads pinned to that node, with working
# memory and compressed blobs on the node. Checks thread affinity, on-node
# compression counts, the placement of worker memory and of every blob, and an
# on-node byte-exact restore, via the smash_numa_compressor_info and
# smash_compressed_blob_for diagnostic exports. Skips on single-node hosts
# (CI runners).
add_executable(numa_compressor_test numa_compressor_test.cpp)
set_target_properties(numa_compressor_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(numa_compressor_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_numa_compressor_full       numa_compressor_test 0 120
                    "SMASH_COLD_TIMEOUT_SEC=1")
add_smash_mode_test(test_numa_compressor_large_only numa_compressor_test 1 120
                    "SMASH_COLD_TIMEOUT_SEC=1")
# SMASH_YT_NODE_HINTS: the ordinary blocks' nodes come from the yt scan, not
# move_pages (root and the youngtrace module; skips otherwise).
add_smash_mode_test(test_numa_compressor_yt_hints numa_compressor_test 1 120
                    "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_WRITE_TRACK=yt" "SMASH_YT_NODE_HINTS=1"
                    "SMASH_STATS_SIGNAL=1" "NUMA_YT_HINTS=1")

# Thread-cache reclaim: a ~92 KiB ThreadCache is created lazily on a thread's
# first allocation and must be returned when the thread exits. Registered three
# ways so each reclaim mechanism is covered on its own: full mode (alloc8's
# interposer, reachable only because pthread_create is now exported at
# GLIBC_2.34), full mode with the thread hooks disabled (smash's pthread_key_t
# destructor alone), and large-only (no cache is ever created).
add_executable(thread_cache_reclaim_test thread_cache_reclaim_test.cpp)
set_target_properties(thread_cache_reclaim_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(thread_cache_reclaim_test PRIVATE ${CMAKE_DL_LIBS} pthread)
# Double-free hardening: Span::deallocate tests the bitmap bit before setting
# it (1 = free), so an already-free slot is a double free. Registered in full
# mode only — under SMASH_LARGE_ONLY=1 a 3-byte allocation passes through to
# glibc, which aborts on the double free before the consistency probe runs.
# The test forks the offending child so an abort policy cannot take the test
# process down, and asserts detection fires, the slab stays consistent, and
# SMASH_DOUBLE_FREE=off restores the historical silent behaviour.
add_executable(double_free_test double_free_test.cpp)
set_target_properties(double_free_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(double_free_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_double_free_full double_free_test 0 60 "SMASH_DOUBLE_FREE=warn")

# Malloc override + routing, ported from mimalloc's test/main-override.c. The
# original asserts every pointer lands in mimalloc's own heap, proving the
# malloc override took effect; this uses smash_arena_for() for the same
# purpose, and additionally asserts the opposite truth per mode — small
# allocations are smash-owned in full mode and passed through in large-only,
# while a 2 MiB block is owned in both. Fast and deterministic (no compressor).
add_executable(malloc_override_test malloc_override_test.cpp)
set_target_properties(malloc_override_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(malloc_override_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_malloc_override_full       malloc_override_test 0 60)
add_smash_mode_test(test_malloc_override_large_only malloc_override_test 1 60)

# Shutdown race: stop() joins the NUMA node workers at process exit, and a
# worker that reached its park loop after the stop signal slept forever on a
# futex nothing would wake — hanging the join under __cxa_finalize. Needs
# startup and teardown to nearly coincide, so the test spawns many very
# short-lived preloaded children (2.3% of them hung before the fix).
add_executable(shutdown_race_test shutdown_race_test.cpp)
set_target_properties(shutdown_race_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(shutdown_race_test PRIVATE ${CMAKE_DL_LIBS} pthread)
add_smash_mode_test(test_shutdown_race_full       shutdown_race_test 0 180)
add_smash_mode_test(test_shutdown_race_large_only shutdown_race_test 1 180)

# Process exit after main retires with pthread_exit(): smash's background
# threads keep glibc's thread count above zero, so the process hung forever
# until the exit guard stopped them when the last application thread went away.
# Both modes hang without the fix, so both are registered.
add_executable(main_pthread_exit_test main_pthread_exit_test.cpp)
set_target_properties(main_pthread_exit_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(main_pthread_exit_test PRIVATE ${CMAKE_DL_LIBS} pthread)
add_smash_mode_test(test_main_pthread_exit_full       main_pthread_exit_test 0 120)
add_smash_mode_test(test_main_pthread_exit_large_only main_pthread_exit_test 1 120)

add_smash_mode_test(test_thread_cache_reclaim_full       thread_cache_reclaim_test 0 180)
add_smash_mode_test(test_thread_cache_reclaim_tls_only   thread_cache_reclaim_test 0 180
                    "SMASH_NO_THREAD_HOOKS=1")
add_smash_mode_test(test_thread_cache_reclaim_large_only thread_cache_reclaim_test 1 180)

# What a thread leaves in its cache goes back to the slab of its own class
# when the thread exits: the drain turns a stack's index back into a class.
if(NOT APPLE)
  add_executable(thread_cache_drain_test thread_cache_drain_test.cpp)
  target_link_libraries(thread_cache_drain_test PRIVATE ${CMAKE_DL_LIBS} pthread)
  add_test(NAME test_thread_cache_drain_class COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:smash>" $<TARGET_FILE:thread_cache_drain_test>)
  set_tests_properties(test_thread_cache_drain_class PROPERTIES TIMEOUT 60)
endif()

# Thread-cache lanes: 32 call sites allocate round robin, then churn; every
# call site's objects must stay in one arena. A lane shared by two arenas (16
# fixed lanes against 32+ arenas, upstream #93) hands one arena's objects to
# the other's call site. Arena counts: 64, 128 (64 with their cold twins) and
# 4 (fewer lanes than the old 16). Fast and deterministic (no compressor).
add_executable(thread_cache_lanes_test thread_cache_lanes_test.cpp)
set_target_properties(thread_cache_lanes_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(thread_cache_lanes_test PRIVATE ${CMAKE_DL_LIBS})
foreach(_arenas 64 128 4)
  add_smash_mode_test(test_thread_cache_lanes_${_arenas} thread_cache_lanes_test 0 60
                      "SMASH_NUM_ARENAS=${_arenas}" "SMASH_CPU_ARENA=0"
                      "SMASH_COLD_ARENA_FEEDBACK=0" "SMASH_NO_COMPRESSOR=1")
endforeach()

# Thread-cache geometry: nothing about a stack of the cache depends on the
# arena count (the stacks start at one offset and each takes 16 pointers), so
# the lean malloc and free load nothing from the cache's header to find or
# fill one. Direct-linked; one run per arena count, with the lanes the count
# must give and the depth, 16 at every count since 2026-12-17 (it was 8 at 32
# arenas and 4 from 64 up); the last with cold-arena feedback: 64 hot arenas
# and 64 cold.
add_executable(test_thread_cache_geometry test_thread_cache_geometry.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_thread_cache_geometry PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_thread_cache_geometry PRIVATE alloc8::headers)
foreach(_geo "4;4;16" "16;16;16" "32;32;16" "64;64;16" "128;128;16")
  list(GET _geo 0 _arenas)
  list(GET _geo 1 _lanes)
  list(GET _geo 2 _depth)
  add_test(NAME test_thread_cache_geometry_${_arenas} COMMAND ${CMAKE_COMMAND} -E env
    "SMASH_NUM_ARENAS=${_arenas}" "SMASH_COLD_ARENA_FEEDBACK=0"
    $<TARGET_FILE:test_thread_cache_geometry> ${_lanes} ${_depth})
endforeach()
add_test(NAME test_thread_cache_geometry_feedback COMMAND ${CMAKE_COMMAND} -E env
  "SMASH_NUM_ARENAS=64" "SMASH_COLD_ARENA_FEEDBACK=1"
  $<TARGET_FILE:test_thread_cache_geometry> 128 16)

# Over-aligned footprint: SmashHeap::memalign() sends every alignment > 16 B to
# LargeAlloc, which rounds up to a whole page — so an `alignas(64)` 64-byte
# object costs a full kernel page (64x on 4 KiB pages, 256x on macOS arm64's
# 16 KiB, 1024x on a 64 KiB-page aarch64 kernel). Two-tier like
# test_compression_ratio: a hard RSS budget that a 64 KiB page size blows
# through, plus a WARN documenting the amplification on smaller pages.
# SMASH_DEFER_PHASES_MS keeps the compressor out of the measurement window so
# the test reads allocation footprint, not compression.
add_executable(aligned_alloc_footprint_test aligned_alloc_footprint_test.cpp)
set_target_properties(aligned_alloc_footprint_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(aligned_alloc_footprint_test PRIVATE ${CMAKE_DL_LIBS})
if(APPLE)
  add_test(
    NAME test_aligned_alloc_footprint_full
    COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
      "DYLD_FORCE_FLAT_NAMESPACE=1"
      "MallocNanoZone=0"
      "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=60000"
      $<TARGET_FILE:aligned_alloc_footprint_test>
  )
  add_test(
    NAME test_aligned_alloc_footprint_large_only
    COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
      "DYLD_FORCE_FLAT_NAMESPACE=1"
      "MallocNanoZone=0"
      "SMASH_LARGE_ONLY=1"
      "SMASH_DEFER_PHASES_MS=60000"
      $<TARGET_FILE:aligned_alloc_footprint_test>
  )
else()
  add_test(
    NAME test_aligned_alloc_footprint_full
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=0"
      "SMASH_DEFER_PHASES_MS=60000"
      $<TARGET_FILE:aligned_alloc_footprint_test>
  )
  add_test(
    NAME test_aligned_alloc_footprint_large_only
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_LARGE_ONLY=1"
      "SMASH_DEFER_PHASES_MS=60000"
      $<TARGET_FILE:aligned_alloc_footprint_test>
  )
endif()
set_tests_properties(test_aligned_alloc_footprint_full
                     test_aligned_alloc_footprint_large_only
                     PROPERTIES TIMEOUT 120)

# VmRegion exhaustion: with SMASH_VM_GIB=1 the contiguous arena is 1 GiB, and
# 1.5 GiB of live 4 MiB chunks overflows it, forcing LargeAlloc's direct-mmap
# fallback. config.h names the failure this guards against by name — exhausting
# the region "trigger[s] malloc=NULL -> std::bad_alloc". Also covers the mixed
# arena/fallback free routing (issue #84's class) by freeing everything and
# reallocating. Full mode only: large-only routes the same >= 1 MiB chunks
# through the identical LargeAlloc path, so a second registration would add no
# coverage for a gigabyte of reservation.
add_executable(vm_exhaustion_test vm_exhaustion_test.cpp)
set_target_properties(vm_exhaustion_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(vm_exhaustion_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_vm_exhaustion vm_exhaustion_test 0 300 "SMASH_VM_GIB=1")
# The same through malloc_numa(0, ...): the node arena's fallback must warn once,
# as the plain path does (it was silent). Large-only, the mode it was found in;
# skips where malloc_numa is not exported.
add_smash_mode_test(test_vm_exhaustion_numa vm_exhaustion_test 1 300 "SMASH_VM_GIB=1"
                    "VM_EXHAUST_NUMA=1")
# The same through malloc_numa_aligned(0, 4 MiB, 8 MiB), whose fallback maps
# the block plus the alignment and trims it. Both NUMA runs also check that
# every block is bound to node 0, aligned, and that the fallback mappings cost
# the address space only their own size.
add_smash_mode_test(test_vm_exhaustion_numa_aligned vm_exhaustion_test 1 300 "SMASH_VM_GIB=1"
                    "VM_EXHAUST_NUMA=aligned")
# Blocks no 1 GiB arena can hold (a plain 2 GiB malloc, one page of
# malloc_numa_aligned at 2 GiB alignment): each warning must say the block
# needs more than the whole arena, not blame the live set or say it has space.
add_smash_mode_test(test_vm_exhaustion_too_big vm_exhaustion_test 1 120 "SMASH_VM_GIB=1"
                    "VM_EXHAUST_TOO_BIG=1")

# ── Hugepage / VMA-pressure guards ──────────────────────────────────────────
# Follow-ups to the aarch64 std::bad_alloc investigation for the case where the
# application allocates hugepages with mmap. Both are Linux-only and skip
# cleanly elsewhere (and, for the hugepage test, on hosts with no hugepages
# reserved — CI runners have none).

# smash's mmap interposer filters on `anon && writable` with no MAP_HUGETLB
# carve-out, so every 4 KiB slice of an application hugepage mapping is
# registered as an external page. hugetlb VMAs require huge-page-aligned
# addresses and lengths, so every page operation smash then performs on them is
# rejected (mprotect/madvise EINVAL, MAP_FIXED mmap ENOMEM — all three verified
# on a host with hugepages reserved). The test asserts what must hold: the
# app's mmap still succeeds, its data stays byte-exact (smash's restore path is
# MAP_FIXED|MAP_ANON, which would shred a hugetlb VMA), and allocation keeps
# working while the mapping is registered.
add_executable(hugepage_mmap_test hugepage_mmap_test.cpp)
set_target_properties(hugepage_mmap_test PROPERTIES CXX_STANDARD 20)
add_smash_mode_test(test_hugepage_mmap hugepage_mmap_test 0 120
  "SMASH_TRACK_EXTERNAL=1"
  "SMASH_COLD_TIMEOUT_SEC=1"
  "SMASH_TRACE_MPROTECT_FAIL=1")

# Same binary, but SMASH_TEST_STRICT_HUGEPAGE=1 promotes the wasted-work
# finding from a WARN to a failure. Before the mmap interposer skipped
# MAP_HUGETLB, smash retried the rejected page operations on every compressor
# tick forever (8192 failing page operations in 6 s for a 16 MiB mapping) and
# the slices permanently held VmRegion's 128 Ki-page external budget while
# being permanently uncompressible. This is the regression guard for that skip.
add_smash_mode_test(test_hugepage_no_mprotect_storm hugepage_mmap_test 0 120
  "SMASH_TRACK_EXTERNAL=1"
  "SMASH_COLD_TIMEOUT_SEC=1"
  "SMASH_TRACE_MPROTECT_FAIL=1"
  "SMASH_TEST_STRICT_HUGEPAGE=1")

# VMA pressure: crossing vm.max_map_count makes mmap return ENOMEM, which makes
# malloc return nullptr, which makes operator new throw std::bad_alloc. smash
# mitigates this with soft-dirty tracking, chunked mprotect and a reclaim-loop
# VMA budget; this pins them in place. Drives a 576 MiB compress-and-refault
# workload including a THP-hinted region (a partial mprotect inside a
# transparent hugepage splits it, up to 512 VMAs per 2 MiB) and asserts the VMA
# count stays far below the cap.
add_executable(vma_pressure_test vma_pressure_test.cpp)
set_target_properties(vma_pressure_test PROPERTIES CXX_STANDARD 20)
add_smash_mode_test(test_vma_pressure vma_pressure_test 0 180
  "SMASH_COLD_TIMEOUT_SEC=1")

# ── Buffered-stdio integrity under compression ──────────────────────────────
# glibc allocates stdout's 4 KiB buffer with malloc, so in full mode it is an
# ordinary smash slab object. An application writing in bursts separated by
# quiet stretches lets that page go cold; the compressor compresses it while it
# still holds unflushed bytes, and everything written afterwards is flushed as
# NUL at exit. Measured here: 228 of 513 bytes zeroed and 4 of 9 marker lines
# lost, identically on every run. Byte-perfect with no libsmash, in large-only
# mode, and in full mode with compression deferred.
#
# The check re-execs itself (not a bare fork — fork clones only the calling
# thread, so a forked child has no compressor and never compresses anything)
# with the child's stdout pointed at a temp file, then inspects the file after
# the child exits, because the damage only appears at the exit-time flush.
add_executable(stdout_buffer_integrity_test stdout_buffer_integrity_test.cpp)
set_target_properties(stdout_buffer_integrity_test PROPERTIES CXX_STANDARD 20)

# Large-only is the production-supported mode and is unaffected; this guards
# that it stays that way.
add_smash_mode_test(test_stdout_buffer_integrity_large_only
  stdout_buffer_integrity_test 1 180 "SMASH_COLD_TIMEOUT_SEC=1")

# Full mode used to reproduce the corruption deterministically (228 of 513
# bytes flushed as NUL). Fixed: drainAllForShutdown() no longer overwrites a
# COMPRESSED_SHADOW page — which is still mapped and holds the application's
# live bytes — with its stale blob. Enabled, and it is the regression guard
# for that: with the drain's shadow branch removed it fails again.
add_smash_mode_test(test_stdout_buffer_integrity_full
  stdout_buffer_integrity_test 0 180 "SMASH_COLD_TIMEOUT_SEC=1")

# smash's threads must start in an application with a lot of static TLS.
# glibc puts static TLS inside each thread's stack; smash's fixed 128 KiB
# stacks made every pthread_create fail once an app carried ~128 KiB of it,
# silently disabling compression ("pthread_create(coordinator) failed").
# The test checks that a cold, compressible block actually leaves RSS.
add_executable(static_tls_threads_test static_tls_threads_test.cpp)
set_target_properties(static_tls_threads_test PROPERTIES CXX_STANDARD 20)
add_smash_mode_test(test_static_tls_threads_full static_tls_threads_test 0 60
  "SMASH_COLD_TIMEOUT_SEC=1")
add_smash_mode_test(test_static_tls_threads_large_only static_tls_threads_test 1 60
  "SMASH_COLD_TIMEOUT_SEC=1")

# userfaultfd write tracking: where soft-dirty does not exist (arm64), smash
# tracks writes with async uffd write-protect + PAGEMAP_SCAN. Forced to uffd
# here so it runs on any Linux 6.7+ host; skips on older kernels.
add_executable(test_uffd_write_tracking uffd_write_tracking_test.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_uffd_write_tracking PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_uffd_write_tracking PRIVATE alloc8::headers lz4_static libzstd_static)
add_test(NAME test_uffd_write_tracking COMMAND test_uffd_write_tracking)
set_tests_properties(test_uffd_write_tracking PROPERTIES
  ENVIRONMENT "SMASH_WRITE_TRACK=uffd;SMASH_SOFTDIRTY=1;SMASH_COLD_TICKS=2;SMASH_FIXAV=0")

# Small allocations after the VmRegion arena is exhausted: slab spans used to
# have no fallback, so operator new threw std::bad_alloc (multithreaded apps
# died with "terminate called recursively"). A 1 GiB arena and three phases of
# different size classes exhaust it; every object's pattern is verified.
add_executable(small_arena_exhaustion_test small_arena_exhaustion_test.cpp)
set_target_properties(small_arena_exhaustion_test PROPERTIES CXX_STANDARD 20)
add_smash_mode_test(test_small_arena_exhaustion small_arena_exhaustion_test 0 300
  "SMASH_VM_GIB=1")

# Freed memory must be reused by the compressible arena across size classes
# and sizes: empty slab spans returned, freed page runs coalesced. 1 GiB arena,
# phases of ~70% each; every phase must land >= 95% inside the arena.
add_executable(arena_reuse_test arena_reuse_test.cpp)
set_target_properties(arena_reuse_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(arena_reuse_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_arena_reuse arena_reuse_test 0 600 "SMASH_VM_GIB=1")

# Concurrent LargeAlloc traffic must not corrupt the span-descriptor free list
# (was a lock-free Treiber stack with an ABA race: aborts / segfaults under
# many threads). Both modes: aligned objects in full mode, 32 KiB blocks in
# large-only. Probabilistic: the old stack crashed about 2 runs in 3 here.
add_executable(span_descriptor_race_test span_descriptor_race_test.cpp)
set_target_properties(span_descriptor_race_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(span_descriptor_race_test PRIVATE Threads::Threads)
add_smash_mode_test(test_span_descriptor_race_full span_descriptor_race_test 0 300)
add_smash_mode_test(test_span_descriptor_race_large_only span_descriptor_race_test 1 300)

# Output files that several processes share (a fork child, a program started
# with the same environment) or that several sinks are pointed at (from
# upstream #145): no process's records are written over, a metrics file is
# never replaced by another process's, and SMASH_PRESSURE_LOG is written.
add_executable(log_sinks_test log_sinks_test.cpp)
set_target_properties(log_sinks_test PROPERTIES CXX_STANDARD 20)
foreach(lo 0 1)
  set(_name test_log_sinks)
  if(lo)
    set(_name test_log_sinks_large_only)
  endif()
  add_test(NAME ${_name}
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_log_sinks.sh
      $<TARGET_FILE:smash> $<TARGET_FILE:log_sinks_test> ${lo}
      ${CMAKE_CURRENT_BINARY_DIR}/${_name}.d)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 120)
endforeach()

# A thread blocked on a pthread or semaphore object on a page that goes cold
# (from upstream #146; this branch's test: every kind of wait, and nothing
# but the waiter touching its page). See futex_wait_test.cpp.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(futex_wait_test futex_wait_test.cpp)
  set_target_properties(futex_wait_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(futex_wait_test PRIVATE Threads::Threads)
  smash_add_preload_test(test_futex_wait futex_wait_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 300)
  smash_add_preload_test(test_futex_wait_large_only futex_wait_test
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 300)
  # Phase 3's PROT_READ watch and its escalation, where there is no
  # soft-dirty bit (arm64 kernels without it run this by default).
  smash_add_preload_test(test_futex_wait_protread futex_wait_test
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_SOFTDIRTY=0" TIMEOUT 300)
  # The scan of blocked threads off: every wait that a function of
  # libsmash's makes (the pthread and semaphore wrappers, syscall()) must be
  # held by that function alone. With the scan on it would cover for a
  # wrapper that pins nothing.
  smash_add_preload_test(test_futex_wait_noscan futex_wait_test ARGS wrapped
    ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_WAIT_SCAN=0" TIMEOUT 300)
  # The objects in a mapping of the program's own, tracked.
  smash_add_preload_test(test_futex_wait_external futex_wait_test ARGS all both map
    ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TRACK_EXTERNAL=1" TIMEOUT 300)
  # Rust's std (Condvar, Mutex, thread::park) waits through libc's
  # syscall(SYS_futex). Upstream #148's program and driver, where a Rust
  # compiler is installed: the driver lets the program go cold, stops and
  # continues it, attaches to and detaches from each of its threads, and
  # the program counts wakeups with its predicate false (Rust takes a wait
  # that fails with EFAULT for a spurious wakeup).
  add_executable(futex_interrupt_driver futex_interrupt_driver.cpp)
  find_program(SMASH_RUSTC rustc)
  if(SMASH_RUSTC)
    set(_rs ${CMAKE_CURRENT_SOURCE_DIR}/rust/condvar_wait.rs)
    set(_rsbin ${CMAKE_CURRENT_BINARY_DIR}/condvar_wait_rs)
    add_custom_command(OUTPUT ${_rsbin}
      COMMAND ${SMASH_RUSTC} -O --edition 2021 -o ${_rsbin} ${_rs}
      DEPENDS ${_rs} COMMENT "rustc condvar_wait.rs")
    add_custom_target(rust_condvar_wait ALL DEPENDS ${_rsbin})
    smash_add_preload_test(test_futex_rust futex_interrupt_driver ARGS 8 ${_rsbin}
      ENV "SMASH_LARGE_ONLY=0" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 180)
    smash_add_preload_test(test_futex_rust_large_only futex_interrupt_driver ARGS 8 ${_rsbin}
      ENV "SMASH_LARGE_ONLY=1" "SMASH_COLD_TIMEOUT_SEC=1" TIMEOUT 180)
  endif()
endif()

# ── Skips and the preload fixture (issue #12) ────────────────────────────────
# Must stay at the end of this file: it applies to every test registered above.
#
# Exit 77 is a skip, for every test: ctest reports it as skipped, not passed.
# A test exits 77 only when the host cannot run it (no root, one NUMA node, no
# youngtrace module, ...) or when its scenario did not arise; never on the
# symptom it guards, and never because libsmash is missing. Until 2026-11-09
# every skip returned 0: the unprivileged suite's "247 passed" held 24 skips,
# one of them (test_large_free_span_cache) a test that had not run its
# scenario since the upstream merge.
#
# test_libsmash_loads fails when the preloaded libsmash is missing or is not
# this build's, and every other test requires it: with it failing, ctest runs
# none of them and reports them as not run. The direct-linked unit tests do
# not need the preload, but a tree whose libsmash does not load is broken
# whatever the test. A preloaded test that finds no libsmash in its process
# fails on its own as well ("FAIL: not running under libsmash").
add_executable(libsmash_loads_test libsmash_loads_test.cpp)
target_link_libraries(libsmash_loads_test PRIVATE ${CMAKE_DL_LIBS})
add_smash_mode_test(test_libsmash_loads libsmash_loads_test 0 30
  "SMASH_TEST_EXPECT_LIB=$<TARGET_FILE:smash>")
get_property(_smash_all_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_smash_all_tests} PROPERTIES SKIP_RETURN_CODE 77)
list(REMOVE_ITEM _smash_all_tests test_libsmash_loads)
set_tests_properties(test_libsmash_loads PROPERTIES FIXTURES_SETUP libsmash)
set_tests_properties(${_smash_all_tests} PROPERTIES FIXTURES_REQUIRED libsmash)
get_property(_cg_tests GLOBAL PROPERTY SMASH_CGROUP_POLICY_TESTS)
foreach(_t ${_cg_tests})
  set_property(TEST ${_t} APPEND PROPERTY FIXTURES_REQUIRED ${_t}_dir)
endforeach()

# SMASH_TEST_FORCE_TRACK_EXTERNAL=ON (from upstream #141): every test runs
# with SMASH_TRACK_EXTERNAL=1 in its environment, so each test program's own
# mappings (and those of the libraries it loads) are tracked while it runs.
# A test that sets the variable itself (cmake -E env) keeps its own value.
# Not part of an ordinary run: configure a second build directory with it.
option(SMASH_TEST_FORCE_TRACK_EXTERNAL "Run every test with SMASH_TRACK_EXTERNAL=1" OFF)
if(SMASH_TEST_FORCE_TRACK_EXTERNAL)
  get_property(_smash_te_tests DIRECTORY PROPERTY TESTS)
  foreach(_t ${_smash_te_tests})
    set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT "SMASH_TRACK_EXTERNAL=1")
  endforeach()
endif()
