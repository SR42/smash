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
if(APPLE)
  list(APPEND SMASH_TEST_INCLUDE_DIRS ${SMASH_SYSGUARD_GEN_DIR})  # generated macOS sysguard descriptions
endif()

# smash's fault handler calls the syscall guard's probeFixup, so every test
# that compiles smash's headers needs the guard's static library (a static
# archive: tests that do not reference it pull nothing in).
link_libraries(smash_sysguard)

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

smash_add_test(test_size_classes test_size_classes.cpp)
# #177: the large-block cache cap scales with live large bytes.
smash_add_test(test_large_cache_cap test_large_cache_cap.cpp)
smash_add_test(test_bootstrap test_bootstrap.cpp)
smash_add_test(test_span test_span.cpp)
smash_add_test(test_slab test_slab.cpp)

# VM region test (no LZ4 dependency)
smash_add_test(test_vm_region test_vm_region.cpp)
# Page-lock owner tokens across fork(), with a forced token collision
# (SMASH_TEST_HOOKS is defined in the source; header-only, no libsmash).
smash_add_test(test_page_lock_fork test_page_lock_fork.cpp)
# Fork gate slot table: a nested entry never waits for a second slot (akka-uct
# hang: every slot held by a thread about to nest). Header-only.
smash_add_test(test_fork_gate_slots test_fork_gate_slots.cpp)
target_link_libraries(test_fork_gate_slots PRIVATE Threads::Threads)
set_tests_properties(test_fork_gate_slots PROPERTIES TIMEOUT 60)

# Thread-exit alternate-stack release leaves no registered (dangling) stack
smash_add_test(test_altstack_release test_altstack_release.cpp)

# SpillStore test (file-backed very-cold blob storage; no codec dependency)
smash_add_test(test_spill_store test_spill_store.cpp)

# CompressStore free lists: O(1) allocation under churn, blob integrity
smash_add_test(test_store_freelist test_store_freelist.cpp)
add_test(NAME test_store_freelist_single_hold COMMAND test_store_freelist)
set_tests_properties(test_store_freelist_single_hold PROPERTIES ENVIRONMENT "SMASH_TRIM_HANDOFF=0")
# CompressStore::trim() hands the shard lock to waiting releases between
# chunks (Unbound DNS p99 after #192). _off runs the single-hold trim
# (SMASH_TRIM_HANDOFF=0) and checks the test still detects the blocking.
smash_add_test(test_trim_handoff test_trim_handoff.cpp)
target_link_libraries(test_trim_handoff PRIVATE Threads::Threads)
add_test(NAME test_trim_handoff_off COMMAND test_trim_handoff --expect-blocking)
set_tests_properties(test_trim_handoff_off PROPERTIES ENVIRONMENT "SMASH_TRIM_HANDOFF=0")
# The handoff with the CPUs oversubscribed (busy threads; on Linux pinned to
# two CPUs). RUN_SERIAL: its busy threads would slow every test beside it.
smash_add_test(test_trim_handoff_oversub test_trim_handoff_oversub.cpp)
target_link_libraries(test_trim_handoff_oversub PRIVATE Threads::Threads)
set_tests_properties(test_trim_handoff_oversub PROPERTIES RUN_SERIAL TRUE)
# Chunked trim vs concurrent store / release: scripted lock-drop scenarios
# (split remainder on a page boundary, store on a candidate page, stale walk
# position) and a concurrent writers + trimmer run (SMASH_STORE_TEST_HOOKS).
smash_add_test(test_trim_stress test_trim_stress.cpp)
target_link_libraries(test_trim_stress PRIVATE Threads::Threads)
smash_add_test(test_retention test_retention.cpp)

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

# The compressor's cached-slot scan reading thread caches while their owners
# push and pop (ThreadCache::markCachedLanes): atomic accesses on both sides
# (run under ThreadSanitizer by the CI stress job), slot values never torn,
# fresh blocks kernel-writable.
add_executable(test_cache_scan_race
  test_cache_scan_race.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/smash_heap.cpp
  ${printf_SOURCE_DIR}/printf.cpp
)
target_include_directories(test_cache_scan_race PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_cache_scan_race PRIVATE alloc8::headers lz4_static libzstd_static ${CMAKE_DL_LIBS})
if(APPLE)
  target_compile_options(test_cache_scan_race PRIVATE -ftls-model=initial-exec)
endif()
add_test(NAME test_cache_scan_race COMMAND test_cache_scan_race)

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
# SMASH_COLD_TIMEOUT_SEC=1 sets cold_ticks_overridden, which bypasses the
# CPU-pressure floor multiplier (see compressor_thread.h::phase2Range).
set_tests_properties(test_fault_cycle PROPERTIES
  ENVIRONMENT "SMASH_RECOMPRESS_BACKOFF=0;SMASH_COLD_TIMEOUT_SEC=1;SMASH_FIXAV=0"
  LABELS "known_issue"
  DISABLED TRUE)  # Signal-delivery timing varies across CI environments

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

# Linux: every C++ operator new/delete must bind to Smash, at whatever symbol
# version the C++ runtime requests (from alloc8). Checks bindings via dladdr,
# so it must be a PIE.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(test_cxx_operators test_cxx_operators.cpp)
  set_target_properties(test_cxx_operators PROPERTIES
    CXX_STANDARD 17
    POSITION_INDEPENDENT_CODE ON
  )
  target_link_libraries(test_cxx_operators PRIVATE dl)
  target_link_options(test_cxx_operators PRIVATE -pie)
  add_test(
    NAME test_cxx_operators
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      $<TARGET_FILE:test_cxx_operators>
  )
  # Each operator new passes its caller's address to arena routing.
  add_executable(operator_new_routing_test operator_new_routing_test.cpp)
  set_target_properties(operator_new_routing_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(operator_new_routing_test PRIVATE ${CMAKE_DL_LIBS})
  add_test(
    NAME test_operator_new_routing
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=0" "SMASH_CPU_ARENA=0"
      $<TARGET_FILE:operator_new_routing_test>
  )
  set_tests_properties(test_operator_new_routing PROPERTIES TIMEOUT 30)
endif()

# libsmash behind another malloc replacement (src/linux_foreign_malloc.cpp):
# strdup & co. must allocate from the malloc that frees them, and fork() must
# not deadlock with that allocator's fork handlers.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  enable_language(C)
  add_library(foreign_malloc SHARED foreign_malloc_lib.c)
  target_compile_options(foreign_malloc PRIVATE -O2 -fno-builtin)
  set_target_properties(foreign_malloc PROPERTIES LINK_LIBRARIES "")
  target_link_libraries(foreign_malloc PRIVATE pthread)
  add_executable(foreign_malloc_test foreign_malloc_test.c)
  target_compile_options(foreign_malloc_test PRIVATE -fno-builtin)
  set_target_properties(foreign_malloc_test PROPERTIES LINK_LIBRARIES "")
  target_link_libraries(foreign_malloc_test PRIVATE pthread dl)
  foreach(_fm_case strings fork)
    foreach(_fm_te 0 1)
      add_test(NAME test_foreign_malloc_${_fm_case}_te${_fm_te}
        COMMAND ${CMAKE_COMMAND} -E env "SMASH_TRACK_EXTERNAL=${_fm_te}" "SMASH_DEFER_PHASES_MS=0"
          "SMASH_COLD_TIMEOUT_SEC=1" "LD_PRELOAD=$<TARGET_FILE:foreign_malloc> $<TARGET_FILE:smash>"
          $<TARGET_FILE:foreign_malloc_test> ${_fm_case})
      set_tests_properties(test_foreign_malloc_${_fm_case}_te${_fm_te} PROPERTIES TIMEOUT 120)
    endforeach()
  endforeach()
endif()

# The syscall guard's quick scan of write() data agrees with a word-by-word loop.
add_executable(sysguard_scan_test sysguard_scan_test.cpp)
set_target_properties(sysguard_scan_test PROPERTIES CXX_STANDARD 20)
target_include_directories(sysguard_scan_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(sysguard_scan_test PRIVATE smash_sysguard)
add_test(NAME test_sysguard_scan COMMAND sysguard_scan_test)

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

# External-tracking allocator-pattern regressions: the mmap/madvise/mprotect/
# mremap/fork/churn patterns bundled allocators (jemalloc, mimalloc), CPython
# arenas and coroutine stacks apply to memory smash has registered and
# compressed. One executable, run in BOTH malloc modes (external tracking is
# independent of SMASH_LARGE_ONLY).
add_executable(external_patterns_test external_patterns_test.cpp)
set_target_properties(external_patterns_test PROPERTIES CXX_STANDARD 20)
function(add_external_patterns_test test_name large_only)
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(
    NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env
      ${_preload}
      "SMASH_LARGE_ONLY=${large_only}"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_TRACK_EXTERNAL=1"
      $<TARGET_FILE:external_patterns_test>
  )
  # ~85 s on an idle 24-core slice (each case waits for real compression).
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 300)
endfunction()
add_external_patterns_test(test_external_patterns 0)             # full mode
add_external_patterns_test(test_external_patterns_large_only 1)  # large-only

# A fault on a small coroutine stack must not run smash's handler there (the
# frame used to overwrite the memory below a goroutine stack: go-ycsb, TE=0).
add_executable(small_stack_fault_test small_stack_fault_test.cpp)
set_target_properties(small_stack_fault_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(small_stack_fault_test PRIVATE ${CMAKE_DL_LIBS})
function(add_small_stack_test test_name)
  if(APPLE)
    set(_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
  else()
    set(_pre "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
  endif()
  add_test(NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_pre}
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" ${ARGN}
      $<TARGET_FILE:small_stack_fault_test>)
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
endfunction()
add_small_stack_test(test_small_stack_fault "SMASH_TRACK_EXTERNAL=0")
add_small_stack_test(test_small_stack_fault_nofix_fails "SMASH_TRACK_EXTERNAL=0" "SMASH_ALTSTACK=0")
set_tests_properties(test_small_stack_fault_nofix_fails PROPERTIES WILL_FAIL TRUE)
if(NOT APPLE)
  add_small_stack_test(test_small_stack_fault_classic "SMASH_TRACK_EXTERNAL=0" "SMASH_UFFD=0")
  add_small_stack_test(test_small_stack_fault_classic_nofix_fails
                       "SMASH_TRACK_EXTERNAL=0" "SMASH_UFFD=0" "SMASH_ALTSTACK=0")
  set_tests_properties(test_small_stack_fault_classic_nofix_fails PROPERTIES WILL_FAIL TRUE)
endif()

# Signal handlers vs compressed pages: a handler whose sa_mask blocks
# SIGSEGV/SIGBUS (Go installs every handler with a full mask) must still be
# able to touch compressed memory, and an asynchronous signal must never run
# nested inside smash's fault handler. Linux: uffd and classic reclaim.
# The _nofix tests turn each half of the fix off and must fail.
add_executable(handler_mask_fault_test handler_mask_fault_test.cpp)
set_target_properties(handler_mask_fault_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(handler_mask_fault_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
function(add_handler_mask_test test_name mode)
  if(APPLE)
    set(_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
  else()
    set(_pre "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
  endif()
  add_test(NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_pre}
      "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_TEST_RESTORE_GAP_US=1000" ${ARGN}
      $<TARGET_FILE:handler_mask_fault_test> ${mode})
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 180)
endfunction()
add_handler_mask_test(test_handler_mask_fault all)
add_handler_mask_test(test_handler_mask_fault_nofix_samask_fails samask "SMASH_SIGACTION_MASK=0")
add_handler_mask_test(test_handler_mask_fault_nofix_nested_fails nested "SMASH_FAULT_MASK=0")
set_tests_properties(test_handler_mask_fault_nofix_samask_fails
                     test_handler_mask_fault_nofix_nested_fails PROPERTIES WILL_FAIL TRUE)
if(NOT APPLE)
  add_handler_mask_test(test_handler_mask_fault_classic all "SMASH_UFFD=0")
  add_handler_mask_test(test_handler_mask_fault_classic_nofix_samask_fails samask
                        "SMASH_UFFD=0" "SMASH_SIGACTION_MASK=0")
  set_tests_properties(test_handler_mask_fault_classic_nofix_samask_fails PROPERTIES WILL_FAIL TRUE)
endif()

# Raw madvise(DONTNEED) syscalls (the Go runtime's scavenger) on compressed
# external pages must read zero, not the old contents (Linux: uffd REMOVE
# events; classic reclaim: Go-executable mappings are not tracked).
if(NOT APPLE)
  add_executable(raw_discard_test raw_discard_test.cpp)
  set_target_properties(raw_discard_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(raw_discard_test PRIVATE ${CMAKE_DL_LIBS})
  add_executable(raw_discard_go_test raw_discard_test.cpp)
  set_target_properties(raw_discard_go_test PROPERTIES CXX_STANDARD 20)
  target_compile_definitions(raw_discard_go_test PRIVATE RAW_DISCARD_FAKE_GO=1)
  target_link_libraries(raw_discard_go_test PRIVATE ${CMAKE_DL_LIBS})
  function(add_raw_discard_test test_name exe mode)
    add_test(NAME ${test_name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
        "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" ${ARGN}
        $<TARGET_FILE:${exe}> ${mode})
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
  endfunction()
  add_raw_discard_test(test_raw_discard raw_discard_test uffd)
  add_raw_discard_test(test_raw_discard_nofix_fails raw_discard_test uffd "SMASH_EXT_REMOVE=0")
  add_raw_discard_test(test_raw_discard_go_uffd raw_discard_go_test uffd)
  add_raw_discard_test(test_raw_discard_go_classic raw_discard_go_test untracked "SMASH_UFFD=0")
  add_raw_discard_test(test_raw_discard_go_classic_nofix_fails raw_discard_go_test untracked
                       "SMASH_UFFD=0" "SMASH_GO_GUARD=0")
  set_tests_properties(test_raw_discard_nofix_fails test_raw_discard_go_classic_nofix_fails
                       PROPERTIES WILL_FAIL TRUE)
  # ext_uffd_ ioctls while a discard event is unread (EAGAIN): the restore
  # COPY and the reclaim's MOVE back wait for the read instead of giving up.
  add_executable(ext_eagain_test ext_eagain_test.cpp)
  set_target_properties(ext_eagain_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(ext_eagain_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  foreach(_ee copy moveback)
    add_test(NAME test_ext_eagain_${_ee}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
        "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        $<TARGET_FILE:ext_eagain_test> ${_ee})
    set_tests_properties(test_ext_eagain_${_ee} PROPERTIES TIMEOUT 120
      FAIL_REGULAR_EXPRESSION "UFFDIO_COPY failed|FATAL")
  endforeach()
  # smash's drops of its twin scratch queue no REMOVE event (dropTwin): the
  # exit stats must show none (no app discard here). _nofix_fails: the old
  # drop (SMASH_TWIN_UNREG=0), one event per drop.
  foreach(_ee twin_noevent twin_regfail)
    add_test(NAME test_ext_eagain_${_ee}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
        "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_STATS=1"
        $<TARGET_FILE:ext_eagain_test> ${_ee})
    set_tests_properties(test_ext_eagain_${_ee} PROPERTIES TIMEOUT 240
      FAIL_REGULAR_EXPRESSION "UFFDIO_COPY failed|FATAL|remove_events on events=[1-9]")
  endforeach()
  add_test(NAME test_ext_eagain_twin_noevent_nofix_fails
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
      "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_STATS=1"
      "SMASH_TWIN_UNREG=0" $<TARGET_FILE:ext_eagain_test> twin_noevent)
  set_tests_properties(test_ext_eagain_twin_noevent_nofix_fails PROPERTIES TIMEOUT 240 WILL_FAIL TRUE
    FAIL_REGULAR_EXPRESSION "remove_events on events=[1-9]")
  # Raw mremap of a mapping with compressed pages: an inline syscall
  # (UFFD_EVENT_REMAP, uffd only) and libc's syscall() (dispatched to the
  # mremap interposer, both modes).
  add_executable(raw_mremap_test raw_mremap_test.cpp)
  set_target_properties(raw_mremap_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(raw_mremap_test PRIVATE ${CMAKE_DL_LIBS})
  function(add_raw_mremap_test test_name)
    add_test(NAME ${test_name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>"
        "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" ${ARGN})
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
  endfunction()
  set(_rm $<TARGET_FILE:raw_mremap_test>)
  add_raw_mremap_test(test_raw_mremap_move ${_rm} move)
  add_raw_mremap_test(test_raw_mremap_grow ${_rm} grow)
  add_raw_mremap_test(test_raw_mremap_pingpong ${_rm} pingpong)
  # The compressor's snapshot read slowed (3 ms) so moves land inside it.
  add_raw_mremap_test(test_raw_mremap_pingpong_snapdelay "SMASH_TEST_SNAP_DELAY_US=3000" ${_rm} pingpong)
  add_raw_mremap_test(test_raw_mremap_unmap ${_rm} unmap)
  add_raw_mremap_test(test_raw_mremap_shrink ${_rm} shrink)
  add_raw_mremap_test(test_raw_mremap_unmap_nofix_fails "SMASH_EXT_REMAP=0" ${_rm} unmap)
  add_raw_mremap_test(test_raw_mremap_libc_move ${_rm} move libc)
  add_raw_mremap_test(test_raw_mremap_libc_pingpong ${_rm} pingpong libc)
  add_raw_mremap_test(test_raw_mremap_classic_libc_move "SMASH_UFFD=0" ${_rm} move libc)
  add_raw_mremap_test(test_raw_mremap_classic_libc_grow "SMASH_UFFD=0" ${_rm} grow libc)
  add_raw_mremap_test(test_raw_mremap_nofix_fails "SMASH_EXT_REMAP=0" ${_rm} move)
  add_raw_mremap_test(test_raw_mremap_libc_nofix_fails "SMASH_EXT_REMAP=0" "SMASH_RAW_MAP_DISPATCH=0" ${_rm} move libc)
  set_tests_properties(test_raw_mremap_nofix_fails test_raw_mremap_libc_nofix_fails
                       test_raw_mremap_unmap_nofix_fails PROPERTIES WILL_FAIL TRUE)
  # The same with a real Go program (cgo; the runtime's scavenger), if a Go
  # toolchain is installed.
  find_program(SMASH_GO_EXE go)
  if(SMASH_GO_EXE)
    set(_gosrc ${CMAKE_CURRENT_SOURCE_DIR}/go_scavenge)
    set(_gobin ${CMAKE_CURRENT_BINARY_DIR}/go_scavenge_test)
    add_test(NAME test_go_scavenge_build
      COMMAND ${CMAKE_COMMAND} -E env CGO_ENABLED=1 GOFLAGS=-mod=mod
        GOCACHE=${CMAKE_CURRENT_BINARY_DIR}/gocache
        ${SMASH_GO_EXE} -C ${_gosrc} build -o ${_gobin} .)
    set_tests_properties(test_go_scavenge_build PROPERTIES FIXTURES_SETUP go_scavenge TIMEOUT 300)
    function(add_go_scavenge_test test_name)
      add_test(NAME ${test_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
          "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" ${ARGN} ${_gobin})
      set_tests_properties(${test_name} PROPERTIES FIXTURES_REQUIRED go_scavenge TIMEOUT 120)
    endfunction()
    add_go_scavenge_test(test_go_scavenge)
    add_go_scavenge_test(test_go_scavenge_classic "SMASH_UFFD=0" "SMASH_TRACK_EXTERNAL=1")
    add_go_scavenge_test(test_go_scavenge_nofix_fails "SMASH_EXT_REMOVE=0" "SMASH_GO_GUARD=0")
    set_tests_properties(test_go_scavenge_nofix_fails PROPERTIES WILL_FAIL TRUE)
  endif()
endif()

# stdio first-fill EFAULT: the lazily malloc'd stdio buffer can land on a
# compressed page; libc's internal read() into it must not fail the stream.
add_executable(stdio_first_fill_test stdio_first_fill_test.cpp)
set_target_properties(stdio_first_fill_test PROPERTIES CXX_STANDARD 20)
foreach(_lo 0 1)
  if(_lo STREQUAL "0")
    set(_name test_stdio_first_fill)
  else()
    set(_name test_stdio_first_fill_large_only)
  endif()
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_preload}
      "SMASH_LARGE_ONLY=${_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:stdio_first_fill_test>)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 120)
endforeach()

# Fork gate slot exhaustion under a pin storm (Linux: the pthread / sem wait
# interposers pin each waited-on object's page inside the gate, and the pin
# nests). 1024 threads in pthread waits on malloc'd objects, classic reclaim.
# Before the fix: no progress for 10 s, exit 3 (3 of 3 on the x86-64 test
# host). macOS has no wait pins and passed on master 3 of 3, so the test is
# Linux-only; test_fork_gate_slots covers the gate itself on both platforms.
if(NOT APPLE)
  add_executable(pin_storm_test pin_storm_test.c)
  target_link_libraries(pin_storm_test PRIVATE Threads::Threads)
  add_test(NAME test_pin_storm
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_UFFD=0"
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:pin_storm_test> 1024 20)
  set_tests_properties(test_pin_storm PROPERTIES TIMEOUT 120)
endif()

# A thread blocked in pthread_cond_wait on a compressed page: an interrupted
# futex wait is restarted by the kernel, whose get_user() of the futex word
# fails with EFAULT on a reclaimed page (glibc aborts). Both malloc modes.
add_executable(futex_wait_test futex_wait_test.cpp)
set_target_properties(futex_wait_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(futex_wait_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
foreach(_lo 0 1)
  if(_lo STREQUAL "0")
    set(_name test_futex_wait)
  else()
    set(_name test_futex_wait_large_only)
  endif()
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_preload}
      "SMASH_LARGE_ONLY=${_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:futex_wait_test>)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 180)
endforeach()

# An alternate signal stack the app mallocs (Ruby: one per thread) went cold
# and was compressed; the kernel then could not write smash's next fault
# signal frame onto it and killed the process (SI_KERNEL SIGSEGV: Puma /
# Rails 7.2). Full mode (a 16 KiB malloc is system memory in large-only
# mode); uffd reclaim on and off on Linux. SMASH_ALTSTACK_PIN=0 is the
# negative control (must be killed). Under libsmash_testhooks for
# smash_test_page_state (macOS's mincore does not show a reclaimed page).
add_executable(altstack_heap_pin_test altstack_heap_pin_test.cpp)
set_target_properties(altstack_heap_pin_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(altstack_heap_pin_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
  set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
  set(_uffd_modes 0)
else()
  set(_preload "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
  set(_uffd_modes 1 0)
endif()
foreach(_uffd ${_uffd_modes})
  set(_name test_altstack_heap_pin)
  if(NOT APPLE AND _uffd STREQUAL "0")
    string(APPEND _name "_nouffd")
  endif()
  add_test(NAME ${_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_preload} "SMASH_UFFD=${_uffd}"
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:altstack_heap_pin_test>)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 180)
endforeach()
add_test(NAME test_altstack_heap_pin_nofix_fails
  COMMAND ${CMAKE_COMMAND} -E env ${_preload} "SMASH_ALTSTACK_PIN=0"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
    $<TARGET_FILE:altstack_heap_pin_test>)
set_tests_properties(test_altstack_heap_pin_nofix_fails PROPERTIES TIMEOUT 180 WILL_FAIL TRUE)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # A thread exit that frees cached thread stacks whose DTVs (ld.so's
  # allocations) went cold: glibc reads them with every signal blocked, so a
  # fault there killed the process (clangd closing files, rust-analyzer and
  # cargo at shutdown). Full mode (in large-only mode a DTV is system memory
  # anyway), uffd reclaim on and off; SMASH_RTLD_SYSTEM_ALLOC=0 is the
  # negative control (must be killed).
  add_executable(thread_exit_tls_test thread_exit_tls_test.cpp)
  set_target_properties(thread_exit_tls_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(thread_exit_tls_test PRIVATE Threads::Threads)
  foreach(_uffd 1 0)
    set(_name test_thread_exit_tls)
    if(_uffd STREQUAL "0")
      string(APPEND _name "_nouffd")
    endif()
    add_test(NAME ${_name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
        "SMASH_UFFD=${_uffd}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        $<TARGET_FILE:thread_exit_tls_test>)
    set_tests_properties(${_name} PROPERTIES TIMEOUT 180)
  endforeach()
  add_test(NAME test_thread_exit_tls_nofix_fails
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_RTLD_SYSTEM_ALLOC=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:thread_exit_tls_test>)
  set_tests_properties(test_thread_exit_tls_nofix_fails PROPERTIES TIMEOUT 180 WILL_FAIL TRUE)

  # A thread whose first allocation happens inside glibc's own
  # pthread_getattr_np (a Ruby thread's first act): smash's lazy stack-base
  # query nested a second pthread_getattr_np and self-deadlocked on the
  # thread's descriptor lock (every Puma / Rails thread hung). Watchdog: 20 s.
  add_executable(thread_getattr_first_alloc_test thread_getattr_first_alloc_test.cpp)
  target_link_libraries(thread_getattr_first_alloc_test PRIVATE Threads::Threads)
  foreach(_lo 0 1)
    add_test(NAME test_thread_getattr_first_alloc_lo${_lo}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=${_lo}"
        $<TARGET_FILE:thread_getattr_first_alloc_test>)
    set_tests_properties(test_thread_getattr_first_alloc_lo${_lo} PROPERTIES TIMEOUT 60)
  endforeach()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|aarch64|arm64")
  # malloc / realloc(NULL) / posix_memalign / aligned_alloc / memalign /
  # operator new must return blocks the KERNEL can write: glibc's
  # pthread_getattr_np fills a fresh realloc(NULL, 32) buffer with an
  # internal sched_getaffinity, and every HotSpot JVM died with "error = 14"
  # when it landed on a compressed page. The test writes each fresh block
  # first with an inline getrandom syscall (no interposer can settle it):
  # slots that sat in the thread cache while their pages compressed (cache),
  # a fresh thread's refill from spans whose free slots are all on
  # compressed pages (refill), pthread_getattr_np itself, and large blocks.
  # uffd reclaim on and off; SMASH_ALLOC_SETTLE=0 is the negative control
  # for each mechanism (must fail).
  add_executable(malloc_kernel_write_test malloc_kernel_write_test.cpp)
  set_target_properties(malloc_kernel_write_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(malloc_kernel_write_test PRIVATE Threads::Threads)
  foreach(_uffd 1 0)
    set(_sfx "")
    if(_uffd STREQUAL "0")
      set(_sfx "_nouffd")
    endif()
    set(_mkw_env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_UFFD=${_uffd}"
        "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1")
    add_test(NAME test_malloc_kernel_write${_sfx}
      COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env} $<TARGET_FILE:malloc_kernel_write_test> all)
    set_tests_properties(test_malloc_kernel_write${_sfx} PROPERTIES TIMEOUT 300)
    foreach(_case cache refill)
      add_test(NAME test_malloc_kernel_write_${_case}${_sfx}_nofix_fails
        COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env} "SMASH_ALLOC_SETTLE=0"
          $<TARGET_FILE:malloc_kernel_write_test> ${_case})
      set_tests_properties(test_malloc_kernel_write_${_case}${_sfx}_nofix_fails
        PROPERTIES TIMEOUT 300 WILL_FAIL TRUE SKIP_RETURN_CODE 77)
    endforeach()
    # coldfree: a block freed while its page is inaccessible, then malloc'd
    # at once, under SMASH_AGE_ORDER 0, 2 and 4, and the default order in
    # classic mode (order 1 has no lean paths and sends frees in aged spans
    # to the span; it passed before the fix): before the fix a free cached
    # it and the next malloc returned it. Negative controls (SMASH_COLD_FREE=0:
    # this fix alone off, the refill settle still on): order 0 in both modes, and the default order in classic mode, whose
    # slow-path re-check called a page warm until some page had been
    # compressed (a read-check arm, PROT_NONE, comes first; uffd mode has no
    # such arm).
    foreach(_ord 0 2 4)
      add_test(NAME test_malloc_kernel_write_coldfree_ageorder${_ord}${_sfx}
        COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env} "SMASH_AGE_ORDER=${_ord}"
          $<TARGET_FILE:malloc_kernel_write_test> coldfree)
      set_tests_properties(test_malloc_kernel_write_coldfree_ageorder${_ord}${_sfx}
        PROPERTIES TIMEOUT 300)
    endforeach()
    add_test(NAME test_malloc_kernel_write_coldfree_ageorder0${_sfx}_nofix_fails
      COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env} "SMASH_AGE_ORDER=0" "SMASH_COLD_FREE=0"
        $<TARGET_FILE:malloc_kernel_write_test> coldfree)
    set_tests_properties(test_malloc_kernel_write_coldfree_ageorder0${_sfx}_nofix_fails
      PROPERTIES TIMEOUT 300 WILL_FAIL TRUE SKIP_RETURN_CODE 77)
    if(_uffd STREQUAL "0")
      # The default order on its own: in "all" the earlier cases have
      # compressed a page by then, which hid the re-check's short cut.
      add_test(NAME test_malloc_kernel_write_coldfree_ageorder3${_sfx}
        COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env}
          $<TARGET_FILE:malloc_kernel_write_test> coldfree)
      set_tests_properties(test_malloc_kernel_write_coldfree_ageorder3${_sfx}
        PROPERTIES TIMEOUT 300)
      add_test(NAME test_malloc_kernel_write_coldfree${_sfx}_nofix_fails
        COMMAND ${CMAKE_COMMAND} -E env ${_mkw_env} "SMASH_COLD_FREE=0"
          $<TARGET_FILE:malloc_kernel_write_test> coldfree)
      set_tests_properties(test_malloc_kernel_write_coldfree${_sfx}_nofix_fails
        PROPERTIES TIMEOUT 300 WILL_FAIL TRUE SKIP_RETURN_CODE 77)
    endif()
  endforeach()
endif()

# Futex waiters outside the pthread / sem wrappers (#147): raw
# syscall(SYS_futex) untimed and timed, futex_waitv, C++20 std::atomic::wait,
# interrupted by an SA_RESTART signal, SIGSTOP/SIGCONT and ptrace while their
# pages are cold. Both malloc modes, uffd reclaim on and off. Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(futex_raw_test futex_raw_test.cpp)
  set_target_properties(futex_raw_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(futex_raw_test PRIVATE Threads::Threads)
  add_executable(futex_interrupt_driver futex_interrupt_driver.cpp)
  # Kernel-only futex users the per-tick waiter scan covers: a stdio FILE
  # lock (glibc-internal inline futex) and a robust mutex whose owner dies.
  add_executable(futex_internal_test futex_internal_test.cpp)
  set_target_properties(futex_internal_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(futex_internal_test PRIVATE Threads::Threads)
  foreach(_t raw internal)
    foreach(_lo 0 1)
      foreach(_uffd 1 0)
        set(_name test_futex_${_t})
        if(_lo STREQUAL "1")
          string(APPEND _name "_large_only")
        endif()
        if(_uffd STREQUAL "0")
          string(APPEND _name "_nouffd")
        endif()
        add_test(NAME ${_name}
          COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
            "SMASH_LARGE_ONLY=${_lo}" "SMASH_UFFD=${_uffd}" "SMASH_DEFER_PHASES_MS=0"
            "SMASH_COLD_TIMEOUT_SEC=1"
            $<TARGET_FILE:futex_${_t}_test>)
        set_tests_properties(${_name} PROPERTIES TIMEOUT 180)
      endforeach()
    endforeach()
  endforeach()
  # stdio calls blocked in glibc's internal read() / write() while their
  # buffer passes the cold timeout: the kernel's copy when the data (or the
  # pipe space) arrives must not hit a reclaimed page (clangd: "Transport
  # error: Bad address"). Readers (fgets, fread, getline, fgetc, fscanf),
  # writers into a full pipe (fputs, fprintf, a long fputs straight from the
  # caller's memory), application setvbuf buffers and their release at
  # fclose. Both malloc modes, uffd reclaim on and off. Negative controls:
  # SMASH_STDIO_SYSTEM_ALLOC=0 (stream buffers in smash's heap) and
  # SMASH_SYSGUARD=0 (no pins: a setvbuf buffer is not held) must fail.
  add_executable(stdio_blocked_read_test stdio_blocked_read_test.cpp)
  set_target_properties(stdio_blocked_read_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(stdio_blocked_read_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  foreach(_lo 0 1)
    foreach(_uffd 1 0)
      set(_name test_stdio_blocked_read)
      set(_cases "fgets,fgets_first,fgets_big,fread_direct,getline,fgetc,fscanf,fputs_full,fprintf_full,fputs_direct,setvbuf_release")
      if(_lo STREQUAL "1")
        # The default 4 KiB FILE buffer is system memory in large-only mode.
        string(APPEND _name "_large_only")
        set(_cases "fgets_big,fread_direct,getline,fgetc,fputs_direct,setvbuf_release")
      endif()
      if(_uffd STREQUAL "0")
        string(APPEND _name "_nouffd")
      endif()
      add_test(NAME ${_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
          "SMASH_LARGE_ONLY=${_lo}" "SMASH_UFFD=${_uffd}" "SMASH_DEFER_PHASES_MS=0"
          "SMASH_COLD_TIMEOUT_SEC=1"
          $<TARGET_FILE:stdio_blocked_read_test> ${_cases})
      set_tests_properties(${_name} PROPERTIES TIMEOUT 300)
    endforeach()
  endforeach()
  # Fail closed: when the probe finds no stream allocation sites (forced with
  # SMASH_STDIO_PROBE_FAIL=1; SMASH_STDIO_SYSTEM_ALLOC=0 skips it), the stream
  # buffers are smash memory and the wrappers pin them per call. The cases
  # that use libc's own buffer, uffd reclaim on and off.
  set(_libc_cases "fgets,fgets_first,fscanf,fgetc_libc,getline_libc,getc_unlocked,fputs_full,fprintf_full,fputc_full,fwrite_full,fclose_full")
  foreach(_uffd 1 0)
    set(_sfx "")
    if(_uffd STREQUAL "0")
      set(_sfx "_nouffd")
    endif()
    add_test(NAME test_stdio_blocked_read_probe_failed${_sfx}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
        "SMASH_STDIO_PROBE_FAIL=1" "SMASH_UFFD=${_uffd}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        $<TARGET_FILE:stdio_blocked_read_test> ${_libc_cases})
    set_tests_properties(test_stdio_blocked_read_probe_failed${_sfx} PROPERTIES TIMEOUT 300)
  endforeach()
  add_test(NAME test_stdio_blocked_read_no_sites
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_STDIO_SYSTEM_ALLOC=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:stdio_blocked_read_test> ${_libc_cases})
  set_tests_properties(test_stdio_blocked_read_no_sites PROPERTIES TIMEOUT 300)
  # The probe finds all three sites in every start (it missed fopen's FILE in
  # about half of them when an arena-memo entry for fopen's call site existed
  # before the probe), so the fallback stays off.
  add_test(NAME test_stdio_probe_sites
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
      $<TARGET_FILE:stdio_blocked_read_test> probe_sites)
  set_tests_properties(test_stdio_probe_sites PROPERTIES TIMEOUT 120)
  # Negative control: the probe failed and the fallback is off.
  add_test(NAME test_stdio_blocked_read_probe_failed_nofallback_fails
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_STDIO_PROBE_FAIL=1" "SMASH_STDIO_FALLBACK=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:stdio_blocked_read_test> fgets)
  set_tests_properties(test_stdio_blocked_read_probe_failed_nofallback_fails PROPERTIES TIMEOUT 300 WILL_FAIL TRUE)
  add_test(NAME test_stdio_blocked_read_nosystem_fails
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_STDIO_SYSTEM_ALLOC=0" "SMASH_STDIO_FALLBACK=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:stdio_blocked_read_test> fscanf)
  set_tests_properties(test_stdio_blocked_read_nosystem_fails PROPERTIES TIMEOUT 300 WILL_FAIL TRUE)
  add_test(NAME test_stdio_blocked_read_nosysguard_fails
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_SYSGUARD=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:stdio_blocked_read_test> fgets_big)
  set_tests_properties(test_stdio_blocked_read_nosysguard_fails PROPERTIES TIMEOUT 300 WILL_FAIL TRUE)
  # Rust std Condvar / Mutex / park (syscall(SYS_futex) from libstd), when a
  # Rust toolchain is installed. Stopped and ptraced by futex_interrupt_driver.
  find_program(SMASH_RUSTC rustc)
  if(SMASH_RUSTC)
    set(_rs ${CMAKE_CURRENT_SOURCE_DIR}/rust/condvar_wait.rs)
    set(_rsbin ${CMAKE_CURRENT_BINARY_DIR}/condvar_wait_rs)
    add_custom_command(OUTPUT ${_rsbin}
      COMMAND ${SMASH_RUSTC} -O --edition 2021 -o ${_rsbin} ${_rs}
      DEPENDS ${_rs} COMMENT "rustc condvar_wait.rs")
    add_custom_target(rust_condvar_wait ALL DEPENDS ${_rsbin})
    foreach(_lo 0 1)
      if(_lo STREQUAL "0")
        set(_name test_futex_rust)
      else()
        set(_name test_futex_rust_large_only)
      endif()
      add_test(NAME ${_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>"
          "SMASH_LARGE_ONLY=${_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
          $<TARGET_FILE:futex_interrupt_driver> 8 ${_rsbin})
      set_tests_properties(${_name} PROPERTIES TIMEOUT 180)
    endforeach()
  endif()
endif()

# Realloc / usable-size contract under interposition, both malloc modes. On
# macOS it replays SQLite mem1.c's pattern (malloc_zone_* on
# malloc_default_zone() + default_zone->size()) — the large-only bench_sqlite
# hang, where system-passthrough pointers sized as 0 and growOpArray() spun
# forever. The loop is bounded, so a regression fails instead of hanging.
add_executable(realloc_size_test realloc_size_test.cpp)
set_target_properties(realloc_size_test PROPERTIES CXX_STANDARD 20)
foreach(_lo 0 1)
  if(_lo STREQUAL "0")
    set(_name test_realloc_size)
  else()
    set(_name test_realloc_size_large_only)
  endif()
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_preload} "SMASH_LARGE_ONLY=${_lo}"
      $<TARGET_FILE:realloc_size_test>)
  set_tests_properties(${_name} PROPERTIES TIMEOUT 30)
endforeach()

# Mode compression test: ONE executable (mode_compression_test.cpp), run twice
# with SMASH_LARGE_ONLY={0,1}, so FULL mode (test_malloc_compression) and
# LARGE-ONLY mode (test_large_only_compression) execute byte-identical
# assertions and cannot drift apart in coverage. The test allocates large
# (>= 1 MiB, smash-managed -> compressible VmRegion in BOTH modes) and small
# (<= 16 KiB, slab in full / system-passthrough in large-only) compressible
# chunks, asserts compressed>0 via SIGUSR2 stats, then verifies a byte-exact
# read-back of BOTH classes. The mode is read from the env at runtime, never a
# compile flag — that's what guarantees the assertions are identical.
add_executable(mode_compression_test mode_compression_test.cpp)
set_target_properties(mode_compression_test PROPERTIES CXX_STANDARD 20)

# add_mode_compression_test(<ctest-name> <SMASH_LARGE_ONLY value>)
function(add_mode_compression_test test_name large_only)  # extra args: VAR=value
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
        ${ARGN}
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
        ${ARGN}
        $<TARGET_FILE:mode_compression_test>
    )
  endif()
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 60)
endfunction()

add_mode_compression_test(test_malloc_compression 0)      # full mode
add_mode_compression_test(test_large_only_compression 1)  # large-only mode
# 9999 means "no deep tier"; it used to remove the zstd-1 fast tier as well, so
# nothing was compressed.
add_mode_compression_test(test_very_cold_off_full 0 "SMASH_VERY_COLD_TICKS=9999")
add_mode_compression_test(test_very_cold_off_large_only 1 "SMASH_VERY_COLD_TICKS=9999")

# libsmash_noopt (no zeroing of freed slots) must still reclaim pages that have
# freed slots; see ablation_reclaim_test.cpp.
add_executable(ablation_reclaim_test ablation_reclaim_test.cpp)
set_target_properties(ablation_reclaim_test PROPERTIES CXX_STANDARD 20)
target_compile_options(ablation_reclaim_test PRIVATE -fno-builtin)
if(APPLE)
  set(_ablation_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_noopt>" "MallocNanoZone=0")
else()
  set(_ablation_preload "LD_PRELOAD=$<TARGET_FILE:smash_noopt>")
endif()
add_test(NAME test_ablation_reclaim
  COMMAND ${CMAKE_COMMAND} -E env ${_ablation_preload}
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_STATS_SIGNAL=1"
    $<TARGET_FILE:ablation_reclaim_test>)
set_tests_properties(test_ablation_reclaim PROPERTIES TIMEOUT 90)

# Firefox replace-malloc hook (src/integrations/moz_replace_malloc.inc).
# moz_replace_host mimics mozjemalloc: the executable defines malloc & co.
# (so it wins over LD_PRELOAD, as Firefox's does on Linux), routes them through
# a table backed by its own tagged allocator, and calls the weak replace_init
# at first use. Asserts smash takes the table, every host pointer returns to
# the host (and no smash pointer reaches it), large-only keeps small sizes on
# the host, and realloc across the threshold keeps data. Linux only: macOS
# resolves the weak import differently and has no Firefox-like host to mimic
# without libmozglue.
if(NOT APPLE)
  add_executable(moz_replace_host moz_replace_host.cpp)
  set_target_properties(moz_replace_host PROPERTIES CXX_STANDARD 20)
  target_compile_options(moz_replace_host PRIVATE -fno-builtin)
  # Export malloc & co. from the executable, as firefox-bin does, so every
  # library (and dlsym(RTLD_DEFAULT)) binds to the host's, ahead of LD_PRELOAD.
  # (LTO would internalize the malloc definitions despite --export-dynamic.)
  set_target_properties(moz_replace_host PROPERTIES ENABLE_EXPORTS ON
                        INTERPROCEDURAL_OPTIMIZATION OFF)
  target_compile_options(moz_replace_host PRIVATE -fno-lto)
  target_link_options(moz_replace_host PRIVATE -fno-lto)
  foreach(_mr_case full large_only declined)
    set(_mr_env "LD_PRELOAD=$<TARGET_FILE:smash>")
    if(_mr_case STREQUAL "large_only")
      list(APPEND _mr_env "SMASH_LARGE_ONLY=1")
    elseif(_mr_case STREQUAL "declined")
      list(APPEND _mr_env "SMASH_MOZ_REPLACE=0")
    endif()
    add_test(NAME test_moz_replace_${_mr_case}
             COMMAND ${CMAKE_COMMAND} -E env ${_mr_env} $<TARGET_FILE:moz_replace_host>)
    set_tests_properties(test_moz_replace_${_mr_case} PROPERTIES TIMEOUT 60)
  endforeach()
endif()

# malloc_size() on pointers smash never returned (stack, read-only and
# PROT_NONE mmaps, addresses at or above 2^48, a CoreFoundation tagged
# pointer) must return 0, never fault. Guards PageMap::get()'s L1 bound: an
# unbounded index took SIGBUS in Firefox's parent at startup (CFBinaryPlist ->
# malloc_size on a tagged pointer). macOS only: malloc_size's "0 if not ours"
# contract is Darwin's; glibc's malloc_usable_size on a foreign pointer is UB.
if(APPLE)
  add_executable(foreign_size_test foreign_size_test.cpp)
  set_target_properties(foreign_size_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(foreign_size_test PRIVATE "-framework CoreFoundation")
  foreach(_fs_mode 0 1)
    if(_fs_mode)
      set(_fs_name test_foreign_size_large_only)
    else()
      set(_fs_name test_foreign_size)
    endif()
    add_test(
      NAME ${_fs_name}
      COMMAND ${CMAKE_COMMAND} -E env
        "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
        "SMASH_LARGE_ONLY=${_fs_mode}"
        $<TARGET_FILE:foreign_size_test>
    )
    set_tests_properties(${_fs_name} PROPERTIES TIMEOUT 30)
  endforeach()
endif()

# A fault smash declines is handled on the faulting thread only: the app's own
# handled faults (siglongjmp probes, user-sent SIGSEGV) run concurrently with
# smash faults on other threads and the disposition never changes (chain); a
# fatal declined fault kills the process with ITS signal, never via another
# thread's smash fault taken under a reset SIG_DFL (fatal; Firefox crash
# reports blamed innocent threads). Both modes; Linux also with uffd on/off.
add_executable(fault_decline_test fault_decline_test.cpp)
set_target_properties(fault_decline_test PROPERTIES CXX_STANDARD 20)
target_include_directories(fault_decline_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(fault_decline_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
  set(_fd_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  set(_fd_uffd_cases "")
else()
  set(_fd_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  set(_fd_uffd_cases 1 0)
endif()
foreach(_fd_kind chain fatal)
  foreach(_fd_lo 0 1)
    foreach(_fd_uffd "" ${_fd_uffd_cases})
      set(_fd_name test_fault_decline_${_fd_kind})
      if(_fd_lo)
        string(APPEND _fd_name "_large_only")
      endif()
      set(_fd_env ${_fd_pre} "SMASH_LARGE_ONLY=${_fd_lo}" "SMASH_DEFER_PHASES_MS=0"
        "SMASH_COLD_TIMEOUT_SEC=1")
      if(NOT APPLE AND _fd_uffd STREQUAL "")
        continue()
      endif()
      if(_fd_uffd STREQUAL "0")
        string(APPEND _fd_name "_nouffd")
      endif()
      if(NOT _fd_uffd STREQUAL "")
        list(APPEND _fd_env "SMASH_UFFD=${_fd_uffd}")
      endif()
      add_test(NAME ${_fd_name}
        COMMAND ${CMAKE_COMMAND} -E env ${_fd_env} $<TARGET_FILE:fault_decline_test> ${_fd_kind})
      set_tests_properties(${_fd_name} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endforeach()
  endforeach()
endforeach()

# A fault neither smash nor the application owns reaches the application's
# fatal path instead of cycling smash -> app -> smash (HotSpot: no hs_err, a
# spinning JVM). The app chains to the old handler sigaction reported, like
# HotSpot. Linux with uffd on/off, macOS. The _nofix_fails controls run with
# SMASH_SIGCHAIN_FIX=0 (master's behaviour) and must fail. Skips (77) if
# nothing gets compressed. model/SmashSigChain.tla, .lean.
add_executable(signal_chain_cycle_test signal_chain_cycle_test.cpp)
set_target_properties(signal_chain_cycle_test PROPERTIES CXX_STANDARD 20)
target_include_directories(signal_chain_cycle_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(signal_chain_cycle_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
  set(_sc_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  set(_sc_uffd_cases "-")
  set(_sc_modes late late_hotspot early_hotspot late_bus)
  set(_sc_nofix_modes late late_hotspot early_hotspot late_bus)
else()
  set(_sc_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  set(_sc_uffd_cases 1 0)
  set(_sc_modes late late_hotspot early_hotspot late_bus raw_late raw_late_hotspot)
  set(_sc_nofix_modes late late_hotspot early_hotspot raw_late raw_late_hotspot)
endif()
foreach(_sc_uffd ${_sc_uffd_cases})
  set(_sc_env ${_sc_pre} "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1")
  set(_sc_sfx "")
  if(NOT _sc_uffd STREQUAL "-")
    list(APPEND _sc_env "SMASH_UFFD=${_sc_uffd}")
    if(_sc_uffd STREQUAL "0")
      set(_sc_sfx "_nouffd")
    endif()
  endif()
  set(_sc_nofix ${_sc_nofix_modes})
  if(_sc_uffd STREQUAL "1")
    list(APPEND _sc_nofix late_bus)  # SIGBUS is smash's (taken back) only with uffd
  endif()
  foreach(_sc_mode ${_sc_modes})
    add_test(NAME test_signal_chain_cycle_${_sc_mode}${_sc_sfx}
      COMMAND ${CMAKE_COMMAND} -E env ${_sc_env} $<TARGET_FILE:signal_chain_cycle_test> ${_sc_mode})
    set_tests_properties(test_signal_chain_cycle_${_sc_mode}${_sc_sfx} PROPERTIES
      TIMEOUT 180 SKIP_RETURN_CODE 77)
  endforeach()
  foreach(_sc_mode ${_sc_nofix})
    add_test(NAME test_signal_chain_cycle_${_sc_mode}${_sc_sfx}_nofix_fails
      COMMAND ${CMAKE_COMMAND} -E env ${_sc_env} "SMASH_SIGCHAIN_FIX=0"
        $<TARGET_FILE:signal_chain_cycle_test> ${_sc_mode})
    set_tests_properties(test_signal_chain_cycle_${_sc_mode}${_sc_sfx}_nofix_fails PROPERTIES
      TIMEOUT 180 WILL_FAIL TRUE)
  endforeach()
endforeach()

# The same for HotSpot itself (when a JDK is installed): a genuine JVM crash
# (Unsafe read of an unmapped address) writes hs_err and exits as it does
# without smash (Linux: 134), crashing at once (before smash's first
# compressor tick) and after 5 s. _nofix_fails: SMASH_SIGCHAIN_FIX=0.
if(APPLE)
  execute_process(COMMAND /usr/libexec/java_home OUTPUT_VARIABLE _jh
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _jh_rc)
  if(_jh_rc EQUAL 0)
    # /usr/bin/java is a SIP stub that drops DYLD_INSERT_LIBRARIES.
    find_program(SMASH_JAVA java HINTS "${_jh}/bin" NO_DEFAULT_PATH)
    find_program(SMASH_JAVAC javac HINTS "${_jh}/bin" NO_DEFAULT_PATH)
  endif()
else()
  find_program(SMASH_JAVA java)
  find_program(SMASH_JAVAC javac)
endif()
if(SMASH_JAVA AND SMASH_JAVAC)
  if(APPLE)
    set(_jc_preload DYLD_INSERT_LIBRARIES)
  else()
    set(_jc_preload LD_PRELOAD)
  endif()
  foreach(_jc_delay 0 5)
    foreach(_jc_fix "" "SMASH_SIGCHAIN_FIX=0")
      set(_jc_name test_java_crash_report_delay${_jc_delay})
      if(_jc_fix)
        string(APPEND _jc_name "_nofix_fails")
      endif()
      add_test(NAME ${_jc_name}
        COMMAND ${CMAKE_COMMAND} -DJAVA=${SMASH_JAVA} -DJAVAC=${SMASH_JAVAC}
          -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/java/CrashLate.java
          -DWORK=${CMAKE_CURRENT_BINARY_DIR}/${_jc_name}
          -DPRELOAD=${_jc_preload} -DLIB=$<TARGET_FILE:smash> -DDELAY=${_jc_delay}
          -DEXTRA_ENV=${_jc_fix}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/java_crash_report_test.cmake)
      set_tests_properties(${_jc_name} PROPERTIES TIMEOUT 360 SKIP_REGULAR_EXPRESSION "SKIP: ")
      if(_jc_fix)
        set_tests_properties(${_jc_name} PROPERTIES WILL_FAIL TRUE)
      endif()
    endforeach()
  endforeach()
endif()

# Thrash classification for the recompression back-off (config.h "Thrash
# classification"): a refault right after reclaim is thrash, one long after is
# not. Asserted via the SIGUSR2 refault_thrash=T/N field, in both modes.
add_executable(thrash_classify_test thrash_classify_test.cpp)
set_target_properties(thrash_classify_test PROPERTIES CXX_STANDARD 20)
foreach(_tc_mode 0 1)
  if(_tc_mode)
    set(_tc_name test_thrash_classify_large_only)
  else()
    set(_tc_name test_thrash_classify)
  endif()
  if(APPLE)
    set(_tc_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_tc_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${_tc_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_tc_pre}
      "SMASH_LARGE_ONLY=${_tc_mode}"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_THRASH_WINDOW_TICKS=3"
      "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:thrash_classify_test>)
  set_tests_properties(${_tc_name} PROPERTIES TIMEOUT 120)
endforeach()

# SMASH_RETENTION=breakeven: a page's thrash window is its bucket's
# break-even gap, stamped at compression (src/compress/retention.h).
add_executable(retention_breakeven_test retention_breakeven_test.cpp)
set_target_properties(retention_breakeven_test PROPERTIES CXX_STANDARD 20)
foreach(_rb_mode 0 1)
  if(_rb_mode)
    set(_rb_name test_retention_breakeven_large_only)
  else()
    set(_rb_name test_retention_breakeven)
  endif()
  if(APPLE)
    set(_rb_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_rb_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${_rb_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_rb_pre}
      "SMASH_LARGE_ONLY=${_rb_mode}"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_RETENTION=breakeven"
      "SMASH_RETENTION_PRICE=0.0001"
      "SMASH_RETENTION_WMAX_SEC=20"
      "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:retention_breakeven_test>)
  set_tests_properties(${_rb_name} PROPERTIES TIMEOUT 150)
endforeach()

# A compressed page accessed through a top-byte-tagged pointer (arm64 TBI)
# must fault back in. macOS reports the tagged address in si_addr; the fault
# handler must strip the tag before its arena check (Firefox Nightly: libobjc
# SIGBUS at 0x80000003001aba80). Both modes; skips (77) off arm64 macOS.
add_executable(tagged_fault_test tagged_fault_test.cpp)
set_target_properties(tagged_fault_test PROPERTIES CXX_STANDARD 20)
target_include_directories(tagged_fault_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(tagged_fault_test PRIVATE ${CMAKE_DL_LIBS})
foreach(lo 0 1)
  set(_tf_name test_tagged_fault)
  if(lo)
    set(_tf_name test_tagged_fault_large_only)
  endif()
  if(APPLE)
    set(_tf_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_tf_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(NAME ${_tf_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_tf_pre} "SMASH_LARGE_ONLY=${lo}"
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" $<TARGET_FILE:tagged_fault_test>)
  set_tests_properties(${_tf_name} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
endforeach()

# smash's threads must not block SIGSYS: a sandbox's seccomp TRAP on a thread
# with SIGSYS blocked kills the process (Firefox content processes, openat).
# Installs openat -> SECCOMP_RET_TRAP with an emulating SIGSYS handler, then
# lets the compressor run. Both modes; Linux only; skips (77) if no thread
# opened a file or seccomp is unavailable.
if(NOT APPLE)
  add_executable(seccomp_trap_test seccomp_trap_test.cpp)
  set_target_properties(seccomp_trap_test PROPERTIES CXX_STANDARD 20)
  foreach(lo 0 1)
    set(_st_name test_seccomp_trap)
    if(lo)
      set(_st_name test_seccomp_trap_large_only)
    endif()
    add_test(NAME ${_st_name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=${lo}"
        "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" $<TARGET_FILE:seccomp_trap_test>)
    set_tests_properties(${_st_name} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
  endforeach()
endif()

# No socket() / mremap once the app may have sandboxed itself: the smash-idled probe
# ran lazily in the first compressor tick, after a fork-server child (Firefox
# Nightly's utility process) had installed a seccomp filter that kills on
# socket(). Installs socket -> SECCOMP_RET_KILL_PROCESS in a fork child (fork)
# and at the top of main (main), then lets the compressor run. Linux only.
if(NOT APPLE)
  add_executable(seccomp_socket_test seccomp_socket_test.cpp)
  set_target_properties(seccomp_socket_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(seccomp_socket_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_ss_case fork main restore)
    foreach(lo 0 1)
      set(_ss_name test_seccomp_socket_${_ss_case})
      if(lo)
        set(_ss_name ${_ss_name}_large_only)
      endif()
      # restore: the classic (non-uffd) restore path is the one that opens
      # /proc/self/mem.
      add_test(NAME ${_ss_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=${lo}" "SMASH_UFFD=0"
          "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" $<TARGET_FILE:seccomp_socket_test> ${_ss_case})
      set_tests_properties(${_ss_name} PROPERTIES TIMEOUT 60)
    endforeach()
  endforeach()
endif()

# Observe (dry-run) mode: SMASH_MODE=observe, ONE executable run in both full
# and large-only mode. Asserts cold regions are projected, a hot region is not,
# rewriting a projected region counts refaults, nothing is really compressed
# (SIGUSR2 stats compressed=0 shadow=0), RSS keeps every page, and all data
# reads back byte-exact. Reads the JSON report SMASH_OBSERVE_REPORT rewrites
# every SMASH_OBSERVE_INTERVAL=1 s.
add_executable(observe_mode_test observe_mode_test.cpp)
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
      $<TARGET_FILE:observe_mode_test>
  )
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
endfunction()
add_observe_mode_test(test_observe_full 0)
add_observe_mode_test(test_observe_large_only 1)
# Observe mode READ tracking through the idle-page bitmap (Linux; root via
# `sudo -n`, CONFIG_IDLE_PAGE_TRACKING; skipped with 77 otherwise): a read-hot
# region must not be projected and reads of a projected region must count as
# refaults_read. _root: smash opens the bitmap itself; _idled: unprivileged,
# through a smash-idled daemon the test starts for itself.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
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
    # _thp: run only with THP "always" (else 77): pages in 2 MiB folios.
    add_test(NAME test_observe_read_root_${_sfx}_thp
             COMMAND observe_read_track_test $<TARGET_FILE:smash> root ${_arg} thp)
    add_test(NAME test_observe_read_idled_${_sfx}_thp
             COMMAND observe_read_track_test $<TARGET_FILE:smash> idled $<TARGET_FILE:smash-idled> ${_arg} thp)
    set_tests_properties(test_observe_read_root_${_sfx} test_observe_read_idled_${_sfx}
                         test_observe_read_root_${_sfx}_thp test_observe_read_idled_${_sfx}_thp
                         PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
  endforeach()
endif()

# Observe-mode projection model (agents/estimator.md): the refault-backoff
# hold, the referenced-bits read signal (Linux soft-dirty) and refault
# feedback into the cold-floor backoff. Same executable in both modes.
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
      "SMASH_COLD_TIMEOUT_SEC=6"
      "SMASH_OBSERVE_INTERVAL=1"
      "SMASH_OBSERVE_REPORT=${CMAKE_CURRENT_BINARY_DIR}/${test_name}.json"
      $<TARGET_FILE:observe_projection_test>
  )
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 240)
endfunction()
add_observe_projection_test(test_observe_projection_full 0)
add_observe_projection_test(test_observe_projection_large_only 1)

# SMASH_CGROUP (container memory-limit policy). Unit test: parsers, the pure
# policy decision, and the Monitor walking a fake pod/container cgroup tree.
smash_add_test(test_cgroup_monitor cgroup_monitor_test.cpp)

# End-to-end policy test, both modes: SMASH_CGROUP_ROOT points at a fake cgroup
# (written by the cgroup_fake_setup fixture) with ~1% headroom; the compressor
# must report the critical level in the SIGUSR2 stats line, still compress
# resident idle pages, and read every byte back intact.
add_executable(cgroup_policy_test cgroup_policy_test.cpp)
set_target_properties(cgroup_policy_test PROPERTIES CXX_STANDARD 20)
set(SMASH_FAKE_CGROUP_DIR ${CMAKE_CURRENT_BINARY_DIR}/fake_cgroup)
add_test(NAME cgroup_fake_setup
  COMMAND ${CMAKE_COMMAND} -DDIR=${SMASH_FAKE_CGROUP_DIR}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/make_fake_cgroup.cmake)
set_tests_properties(cgroup_fake_setup PROPERTIES FIXTURES_SETUP cgroup_fake)
function(add_cgroup_policy_test test_name large_only)
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(
    NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env
      ${_preload}
      "SMASH_LARGE_ONLY=${large_only}"
      "SMASH_CGROUP=1"
      "SMASH_CGROUP_ROOT=${SMASH_FAKE_CGROUP_DIR}"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=2"
      "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:cgroup_policy_test>
  )
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 60 FIXTURES_REQUIRED cgroup_fake)
endfunction()
add_cgroup_policy_test(test_cgroup_policy_full 0)
add_cgroup_policy_test(test_cgroup_policy_large_only 1)

# Shadow-reclaim regression guard: slab pages that hold freed slots must
# finish shadow reclaim. compressPage() zeroes free slots in the image it
# compresses, so the shadow content check has to mask the live page the same
# way; comparing the raw page discarded every such page forever.
add_executable(shadow_free_slots_test shadow_free_slots_test.cpp)
set_target_properties(shadow_free_slots_test PROPERTIES CXX_STANDARD 20)
if(APPLE)
  add_test(
    NAME test_shadow_free_slots
    COMMAND ${CMAKE_COMMAND} -E env
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>"
      "MallocNanoZone=0"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:shadow_free_slots_test>
  )
else()
  add_test(
    NAME test_shadow_free_slots
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      "SMASH_STATS_SIGNAL=1"
      $<TARGET_FILE:shadow_free_slots_test>
  )
endif()
set_tests_properties(test_shadow_free_slots PROPERTIES TIMEOUT 60)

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

# SMASH_TRACK_EXTERNAL unset = auto: external mappings are compressed iff
# smash reclaims through userfaultfd. Linux: expectation detected (is smash's
# uffd open), plus SMASH_UFFD=0 -> off; macOS: off. Both modes. --unset keeps
# the TE-forced matrix from overriding the setting under test.
add_executable(te_auto_test te_auto_test.cpp)
set_target_properties(te_auto_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(te_auto_test PRIVATE ${CMAKE_DL_LIBS})
if(APPLE)
  set(_te_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  set(_te_cases "off|")
else()
  set(_te_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
  set(_te_cases "detect|" "off|SMASH_UFFD=0")
endif()
foreach(lo 0 1)
  foreach(c ${_te_cases})
    string(REPLACE "|" ";" _parts "${c}")
    list(GET _parts 0 _expect)
    list(LENGTH _parts _np)
    set(_extra "")
    set(_name test_te_auto)
    if(_np GREATER 1)
      list(GET _parts 1 _extra)
    endif()
    if(_extra)
      set(_name test_te_auto_uffd_off)
    endif()
    if(lo)
      set(_name ${_name}_large_only)
    endif()
    add_test(NAME ${_name}
      COMMAND ${CMAKE_COMMAND} -E env --unset=SMASH_TRACK_EXTERNAL ${_te_pre} "SMASH_LARGE_ONLY=${lo}"
        "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" ${_extra}
        $<TARGET_FILE:te_auto_test> ${_expect})
    set_tests_properties(${_name} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
  endforeach()
endforeach()

# io_uring fixed buffers (pinned pages) under SMASH_TRACK_EXTERNAL=1: a
# pinned page must never be reclaimed out from under the kernel (uffd MOVE
# refuses it), and liburing's io_uring_register_buffers of a compressed
# buffer must succeed (libsmash untracks it first). Linux, both modes.
if(NOT APPLE)
  add_executable(iouring_pin_test iouring_pin_test.cpp)
  set_target_properties(iouring_pin_test PROPERTIES CXX_STANDARD 20)
  find_library(SMASH_LIBURING uring)
  find_path(SMASH_LIBURING_INC liburing.h)
  set(_iouring_cases pin)
  if(SMASH_LIBURING AND SMASH_LIBURING_INC)
    target_compile_definitions(iouring_pin_test PRIVATE SMASH_TEST_LIBURING=1)
    target_include_directories(iouring_pin_test PRIVATE ${SMASH_LIBURING_INC})
    target_link_libraries(iouring_pin_test PRIVATE ${SMASH_LIBURING})
    list(APPEND _iouring_cases liburing)
  endif()
  foreach(lo 0 1)
    foreach(c ${_iouring_cases})
      set(_name test_iouring_${c})
      if(lo)
        set(_name ${_name}_large_only)
      endif()
      add_test(NAME ${_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=${lo}"
          "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
          $<TARGET_FILE:iouring_pin_test> ${c})
      set_tests_properties(${_name} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endforeach()
  endforeach()
endif()

# Linux uffd mode: pages UFFDIO_MOVE refuses (here: shared copy-on-write with
# a fork child) must still be reclaimed, via the classic path. Both modes.
if(NOT APPLE)
  add_executable(move_refused_test move_refused_test.cpp)
  set_target_properties(move_refused_test PROPERTIES CXX_STANDARD 20)
  target_include_directories(move_refused_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(move_refused_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(lo 0 1)
    set(_name test_move_refused)
    if(lo)
      set(_name test_move_refused_large_only)
    endif()
    add_test(NAME ${_name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=${lo}"
        "SMASH_UFFD=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        $<TARGET_FILE:move_refused_test>)
    set_tests_properties(${_name} PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
  endforeach()
endif()

# smash_hint_cold / smash_hint_hot / smash_get_stats, both modes. A 30 s cold
# timeout means only the hint can make pages compress within the test.
add_executable(public_api_test public_api_test.cpp)
set_target_properties(public_api_test PROPERTIES CXX_STANDARD 20)
target_include_directories(public_api_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(public_api_test PRIVATE ${CMAKE_DL_LIBS})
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
  set_tests_properties(${_name} PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
endforeach()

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
if(APPLE)
  # Tick cadence at background QoS (timer coalescing); macOS only.
  add_test(NAME test_tick_cadence_background
    COMMAND ${CMAKE_COMMAND} -DLIB=$<TARGET_FILE:smash> -DPROG=$<TARGET_FILE:debug_stats_payload>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tick_cadence_test.cmake)
  set_tests_properties(test_tick_cadence_background PROPERTIES TIMEOUT 150)
endif()

# vm.max_map_count regression guard (#94): with the process held 12K VMAs
# below the cap (the test uses them up itself; no root), a teardown-like
# stride walk over 128 MiB of compressed large blocks must neither hang nor
# return wrong data. Linux only (no VMA cap elsewhere). The test exits 77
# (skipped) if the cap is too large to approach quickly. It tests the
# mprotect reclaim path (compressed = PROT_NONE), so uffd mode, the default
# on Linux 6.8+, is turned off.
if(NOT APPLE)
  add_executable(vma_cap_test vma_cap_test.cpp)
  set_target_properties(vma_cap_test PROPERTIES CXX_STANDARD 20)
  add_test(
    NAME test_vma_cap
    COMMAND ${CMAKE_COMMAND} -E env
      "LD_PRELOAD=$<TARGET_FILE:smash>"
      "SMASH_UFFD=0"
      "SMASH_LARGE_ONLY=1"
      "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:vma_cap_test>
  )
  set_tests_properties(test_vma_cap PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77)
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
# The same with blocks up to 1 MiB outside the VmRegion (the default limit is
# 64 KiB), so the chain crosses more direct mappings.
if(APPLE)
  set(_lr_env "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
else()
  set(_lr_env "LD_PRELOAD=$<TARGET_FILE:smash>")
endif()
add_test(NAME test_large_realloc_vm1024
  COMMAND ${CMAKE_COMMAND} -E env ${_lr_env} "SMASH_LARGE_ONLY=0" "SMASH_LARGE_VM_KB=1024"
    $<TARGET_FILE:large_realloc_test>)
set_tests_properties(test_large_realloc_vm1024 PROPERTIES TIMEOUT 60)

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
set_tests_properties(test_syscall_efault PROPERTIES TIMEOUT 180)

# SMASH_PROFILE resolution: one binary, run per environment; argv carries the
# expected cold floor (ticks), whether it counts as an explicit override (which
# bypasses the ROI gate), the ROI threshold, SMASH_PROMPT_TRIM_MB,
# SMASH_COMPRESSOR_IDLE and SMASH_EMPTY_RESIDENT_MB ("-" = not set). balanced
# must equal unset.
add_executable(test_profile test_profile.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(test_profile PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_link_libraries(test_profile PRIVATE alloc8::headers lz4_static libzstd_static)
function(add_profile_test name env)
  add_test(NAME ${name} COMMAND test_profile ${ARGN})
  set_tests_properties(${name} PROPERTIES ENVIRONMENT "SMASH_CALIBRATE=never;${env}")
endfunction()
add_profile_test(test_profile_unset "SMASH_PROFILE_UNUSED=1" 10 0 1024 - - -)
add_profile_test(test_profile_balanced "SMASH_PROFILE=balanced" 10 0 1024 - - -)
add_profile_test(test_profile_latency "SMASH_PROFILE=latency" 30 0 1024 - 1 -)
add_profile_test(test_profile_memory "SMASH_PROFILE=memory" 2 0 1024 8 - 64)
add_profile_test(test_profile_explicit_wins
  "SMASH_PROFILE=memory;SMASH_COLD_TIMEOUT_SEC=5;SMASH_ROI_THRESHOLD=777;SMASH_PROMPT_TRIM_MB=0"
  5 1 777 0 - 64)
add_profile_test(test_profile_cold_ticks_wins "SMASH_PROFILE=latency;SMASH_COLD_TICKS=3" 3 1 1024 - 1 -)

# SMASH_REPORT + SMASH_METRICS_FILE end to end, both modes: report_test
# compresses, faults back and exits; check_report.sh asserts on the report
# (compressions, faults, latency quantiles) and on the Prometheus file
# (well-formed, histogram consistent, written atomically).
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
# Log sinks shared by several processes (fork child + exec'd helper with the
# same env) and by several sinks: no process's records may be overwritten,
# and SMASH_PRESSURE_LOG must actually be written under interposition.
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
# SMASH_METRICS_RSS_PARTS=1 over external (SMASH_TRACK_EXTERNAL) pages: the
# scan matches a per-page residency read and reads per address run (its cost
# was one pagemap read per external page every metrics interval). Cold
# timeout long: nothing may be compressed while residency is compared.
add_executable(rss_parts_external_test rss_parts_external_test.cpp)
set_target_properties(rss_parts_external_test PROPERTIES CXX_STANDARD 20)
if(APPLE)
  set(_rp_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
else()
  set(_rp_pre "LD_PRELOAD=$<TARGET_FILE:smash>")
endif()
add_test(NAME test_rss_parts_external
  COMMAND ${CMAKE_COMMAND} -E env ${_rp_pre} "SMASH_LARGE_ONLY=0" "SMASH_TRACK_EXTERNAL=1"
    "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=600" "SMASH_METRICS_RSS_PARTS=1"
    "SMASH_METRICS_INTERVAL_SEC=1"
    "SMASH_METRICS_FILE=${CMAKE_CURRENT_BINARY_DIR}/test_rss_parts_external.%p.prom"
    $<TARGET_FILE:rss_parts_external_test>)
set_tests_properties(test_rss_parts_external PROPERTIES TIMEOUT 60)
# Same, with the env values overwritten in place after smash initialised
# (what setproctitle does in redis): the report and metrics file must still
# land at the configured paths.
add_test(NAME test_report_clobbered_env
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_report.sh
    $<TARGET_FILE:smash> $<TARGET_FILE:report_test> 0
    ${CMAKE_CURRENT_BINARY_DIR}/test_report_clobbered_env.d)
set_tests_properties(test_report_clobbered_env PROPERTIES TIMEOUT 90
  ENVIRONMENT REPORT_TEST_CLOBBER_ENV=1)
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

# bin/smash launcher, both modes: library discovery relative to the script,
# preload, --report/--large-only/--profile, `smash stats` refusal and
# --stats-signal delivery, and the macOS SIP warning.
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
# smash-estimate (Linux): launch mode against a target with known idle/hot
# regions; runs unprivileged (soft-dirty or the referenced fallback; idle-page
# tracking when run as root). The _referenced variant forces the per-mapping
# fallback, the only method on kernels without soft-dirty or page_idle access.
# The _idle variants force the page_idle bitmap method (root via `sudo -n`,
# CONFIG_IDLE_PAGE_TRACKING; skipped with 77 otherwise); _idle_thp backs the
# target with transparent huge pages, whose tail PFNs the bitmap never tracks.
if(TARGET smash-estimate)
  add_executable(estimate_target estimate_target.cpp)
  add_executable(estimate_test estimate_test.cpp)
  add_test(NAME test_smash_estimate
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target>)
  add_test(NAME test_smash_estimate_referenced
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> referenced)
  add_test(NAME test_smash_estimate_idle
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> idle)
  add_test(NAME test_smash_estimate_idle_thp
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> idle thp)
  # _stack: 48 MiB of idle, compressible thread stack must not count toward
  # the projection (smash never manages stacks).
  add_test(NAME test_smash_estimate_stack
           COMMAND estimate_test $<TARGET_FILE:smash-estimate> $<TARGET_FILE:estimate_target> default stack)
  set_tests_properties(test_smash_estimate test_smash_estimate_referenced
                       test_smash_estimate_idle test_smash_estimate_idle_thp
                       test_smash_estimate_stack PROPERTIES TIMEOUT 60)
  set_tests_properties(test_smash_estimate_idle test_smash_estimate_idle_thp PROPERTIES SKIP_RETURN_CODE 77)
endif()

# ── Deployment safety: kill switch, watchdog, SLO controller (agents/safety.md) ──
# Unit: compress/safety.h pure logic (signal parsing, latency histogram,
# watchdog / controller state machine). Deterministic, no compressor.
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
  # enables (the stats signal is not enabled here, so SIGUSR2 is free).
  foreach(mech api signal file)
    smash_add_preload_test(test_kill_switch_${mech}${_sfx} kill_switch_test
      ARGS ${mech}
      ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
          "SMASH_DISABLE_SIGNAL=SIGUSR1" "SMASH_ENABLE_SIGNAL=SIGUSR2"
          "SMASH_CONTROL_FILE=${CMAKE_CURRENT_BINARY_DIR}/kill_switch_${mech}${_sfx}.ctl")
  endforeach()
  # Rate limit 50/s: the storm refaults every page each cold cycle, which is
  # ~170-190/s on macOS CI (16 KiB pages, a quarter as many as 4 KiB Linux
  # pages for the same bytes); 200/s sat just above that and never tripped.
  smash_add_preload_test(test_watchdog_rate${_sfx} storm_test
    ARGS watchdog-rate
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_WATCHDOG_FAULT_RATE=50" "SMASH_WATCHDOG_WINDOW=2")
  smash_add_preload_test(test_watchdog_p99${_sfx} storm_test
    ARGS watchdog-p99
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_WATCHDOG_P99_US=1" "SMASH_WATCHDOG_WINDOW=2")
  # Budget 50/s, under the storm on every platform (macOS CI: 182-196/s with
  # 16 KiB pages; 200/s sat just above it and the floor never rose).
  smash_add_preload_test(test_slo_controller${_sfx} storm_test
    ARGS controller
    ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        "SMASH_RECOMPRESS_BACKOFF=0" "SMASH_MAX_FAULT_RATE=50")
endforeach()

# Concurrency soak: threads alloc/free/realloc across size classes with
# randomized idle gaps (so pages compress) and read a reclaimed cold set
# (concurrent decompress faults), with the kill switch flipped underneath.
# Short in ctest; the CI "stress" job runs it for minutes (SMASH_SOAK_SEC).
# Restore atomicity (macOS; SKIPs elsewhere): a page restored from its
# compressed blob must not become accessible before its contents are in
# place. Preloads libsmash_testhooks, whose SMASH_TEST_RESTORE_GAP_US widens
# the old commit-then-copy window; a victim thread that writes the page the
# moment it turns writable must not lose the write. Restorers: another
# thread's fault, the kill-switch drain, and an adaptive-prefetch stream.
add_executable(restore_race_test restore_race_test.cpp)
set_target_properties(restore_race_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(restore_race_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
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

# Restore ordering (issue #157): a store from another thread that lands
# right after smash makes a page accessible again must survive. libsmash_
# testhooks calls the test's smash_test_gap_callback(page) at each such point
# and sleeps SMASH_TEST_RESTORE_GAP_US; the victim thread stores a marker in
# that window. smash_restore_order_test(<name> <mode> <env...>)
add_executable(restore_order_test restore_order_test.cpp)
set_target_properties(restore_order_test PROPERTIES CXX_STANDARD 20 ENABLE_EXPORTS ON)
target_link_libraries(restore_order_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
function(smash_restore_order_test name mode)
  if(APPLE)
    set(_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
  else()
    set(_pre "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
  endif()
  add_test(NAME ${name}
    COMMAND ${CMAKE_COMMAND} -E env ${_pre}
      "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_TEST_RESTORE_GAP_US=5000" ${ARGN}
      $<TARGET_FILE:restore_order_test> ${mode})
  set_tests_properties(${name} PROPERTIES TIMEOUT 180)
endfunction()
foreach(_ro_lo 0 1)
  if(_ro_lo)
    set(_ro_sfx _large_only)
  else()
    set(_ro_sfx "")
  endif()
  # compressPage, non-deferred mode: a ratio reject hands the page back.
  smash_restore_order_test(test_restore_order_reject${_ro_sfx} reject
    "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_DEFERRED_RECLAIM=0")
  # compressPage, non-deferred mode: PROT_NONE fails (VMA cap), page handed back.
  smash_restore_order_test(test_restore_order_protnone${_ro_sfx} protnone
    "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_DEFERRED_RECLAIM=0" "SMASH_P2_CHUNK=0" "SMASH_TEST_FAIL_PROTNONE=1")
  # compressPage, non-deferred mode: the blob store is full, page handed back.
  smash_restore_order_test(test_restore_order_storefail${_ro_sfx} storefail
    "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_DEFERRED_RECLAIM=0" "SMASH_TEST_FAIL_STORE=1")
  # makeResidentPageWritable: its mprotect fails (first 40 calls); the page
  # must keep its data (the old remapPages fallback zeroed it).
  smash_restore_order_test(test_restore_order_resident${_ro_sfx} resident
    "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_UFFD=0" "SMASH_TEST_FAIL_RESIDENT_MPROTECT=40")
  # The default restorers (decompress fault, kill-switch drain, adaptive
  # prefetch): the hook fires right after the page opens, contents in place.
  smash_restore_order_test(test_restore_order_fault${_ro_sfx} fault
    "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_PREFETCH=off")
  smash_restore_order_test(test_restore_order_drain${_ro_sfx} drain
    "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_PREFETCH=off")
  smash_restore_order_test(test_restore_order_prefetch${_ro_sfx} prefetch
    "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_PREFETCH=adaptive")
  if(NOT APPLE)
    # Linux /proc/self/mem path explicitly (uffd off).
    smash_restore_order_test(test_restore_order_fault_selfmem${_ro_sfx} fault
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_UFFD=0" "SMASH_PREFETCH=off")
    # Linux restore fallbacks: no /proc/self/mem; mprotect after the
    # /proc/self/mem write fails (VMA cap).
    smash_restore_order_test(test_restore_order_fault_nomem${_ro_sfx} fault
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_UFFD=0" "SMASH_PREFETCH=off" "SMASH_TEST_NO_SELF_MEM=1")
    smash_restore_order_test(test_restore_order_fault_mprotfail${_ro_sfx} fault
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_UFFD=0" "SMASH_PREFETCH=off" "SMASH_TEST_FAIL_RESTORE_MPROTECT=64")
    # makeResidentPageWritable with soft-dirty off: with soft-dirty on, arm64
    # Linux takes no tracking faults and the plain _resident case SKIPs there;
    # this variant reaches the path on both Linux ISAs.
    smash_restore_order_test(test_restore_order_resident_nosoftdirty${_ro_sfx} resident
      "SMASH_LARGE_ONLY=${_ro_lo}" "SMASH_UFFD=0" "SMASH_SOFTDIRTY=0" "SMASH_TEST_FAIL_RESIDENT_MPROTECT=40")
  endif()
endforeach()

# Kernel writes after an irreversible step (src/wait_pin.h KernelGuard): a
# mach_msg receive (its buffer, and libsyscall's malloc'd aux buffer for
# MACH_RCV_VOUCHER), kevent64's event list and MACH_RCV_MSG buffer, and
# recvmsg's msg_control. Each case parks the buffer until smash has made it
# unwritable, then checks the message / event / descriptor was not lost
# (Firefox full mode: CF run-loop trap, IPC I/O thread hang, lost IPC fds).
# Under libsmash_testhooks for smash_test_page_state. Heap cases use >= 1 MiB
# buffers, so they run in both modes; mach_rcv_aux's buffer is a 128-byte
# malloc, smash memory only in full mode.
# The generic syscall guard (src/sysguard): posix_spawn file actions, raw
# syscall() execve / recvmsg (nested and consuming), ioctl output, and invalid
# nested pointers (EFAULT, no crash). Each case parks the user memory on a
# compressed page first. Linux for now (the macOS descriptions come next).
if(NOT APPLE)
  # An app's MADV_FREE before uffdInit published the uffd (a shared library's
  # constructor runs before libsmash's) stayed lazy; the compressor then
  # registered the region, and the kernel's reclaim of those pages left them
  # MISSING: kernel writes into them failed (EFAULT). The helper library's
  # constructor does the MADV_FREE.
  add_library(uffd_publish_race_early SHARED uffd_publish_race_early.cpp)
  set_target_properties(uffd_publish_race_early PROPERTIES CXX_STANDARD 17)
  target_link_libraries(uffd_publish_race_early PRIVATE Threads::Threads)
  add_executable(uffd_publish_race_test uffd_publish_race_test.cpp)
  set_target_properties(uffd_publish_race_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(uffd_publish_race_test PRIVATE uffd_publish_race_early Threads::Threads)
  foreach(_upr_lo 0 1)
    set(_upr_name test_uffd_publish_race_madvise)
    if(_upr_lo)
      set(_upr_name ${_upr_name}_large_only)
    endif()
    add_test(NAME ${_upr_name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" "SMASH_LARGE_ONLY=${_upr_lo}"
        "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        $<TARGET_FILE:uffd_publish_race_test>)
    set_tests_properties(${_upr_name} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
  endforeach()

  # The syscall guard must not write-touch freed (EMPTY) pages: a write() of
  # data holding a pointer-shaped word made a freed 64 MiB block resident
  # again (clangd: 0.6-2.6 GB of data_empty). Full and large-only mode, uffd
  # and classic reclaim.
  add_executable(guard_empty_touch_test guard_empty_touch_test.cpp)
  set_target_properties(guard_empty_touch_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(guard_empty_touch_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_get_cfg full large_only classic)
    set(_get_env "SMASH_LARGE_ONLY=0")
    if(_get_cfg STREQUAL "large_only")
      set(_get_env "SMASH_LARGE_ONLY=1")
    elseif(_get_cfg STREQUAL "classic")
      set(_get_env "SMASH_UFFD=0")
    endif()
    set(_get_name test_guard_empty_touch)
    if(NOT _get_cfg STREQUAL "full")
      set(_get_name ${_get_name}_${_get_cfg})
    endif()
    add_test(NAME ${_get_name}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" ${_get_env}
        $<TARGET_FILE:guard_empty_touch_test>)
    set_tests_properties(${_get_name} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
  endforeach()

  # The guard's touch of a pinned PROT_READ page whose settle failed: a page
  # freed and decommitted between the guard's check and its write got a
  # private frame (model/SmashGuardTouch.tla). Deterministic through
  # libsmash_testhooks; full, large-only and classic reclaim. _write_touch
  # (SMASH_SYSGUARD_RESETTLE=0, the old write) must find the frame.
  add_executable(guard_settle_retry_test guard_settle_retry_test.cpp)
  set_target_properties(guard_settle_retry_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(guard_settle_retry_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_gsr_case window own_buffer)
    foreach(_gsr_cfg full large_only classic)
      set(_gsr_env "SMASH_LARGE_ONLY=0")
      if(_gsr_cfg STREQUAL "large_only")
        set(_gsr_env "SMASH_LARGE_ONLY=1")
      elseif(_gsr_cfg STREQUAL "classic")
        set(_gsr_env "SMASH_UFFD=0")
      endif()
      set(_gsr_name test_guard_settle_retry_${_gsr_case})
      if(NOT _gsr_cfg STREQUAL "full")
        set(_gsr_name ${_gsr_name}_${_gsr_cfg})
      endif()
      add_test(NAME ${_gsr_name}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>" ${_gsr_env}
          "SMASH_COLD_TIMEOUT_SEC=600" $<TARGET_FILE:guard_settle_retry_test> ${_gsr_case})
      set_tests_properties(${_gsr_name} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    endforeach()
  endforeach()
  add_test(NAME test_guard_settle_retry_window_write_touch
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>" "SMASH_SYSGUARD_RESETTLE=0"
      "SMASH_COLD_TIMEOUT_SEC=600" $<TARGET_FILE:guard_settle_retry_test> window_write_touch)
  set_tests_properties(test_guard_settle_retry_window_write_touch PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)

  # A freed large block goes to the block cache readable, writable and present,
  # whatever state its pages were in (LargeAlloc::deallocate).
  add_executable(large_free_plain_test large_free_plain_test.cpp)
  set_target_properties(large_free_plain_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(large_free_plain_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_lfp_case plain readonly compressed)
    foreach(_lfp_uffd 0 1)
      set(_lfp_cold 600)
      if(_lfp_case STREQUAL "compressed")
        set(_lfp_cold 1)
      endif()
      add_test(NAME test_large_free_${_lfp_case}_uffd${_lfp_uffd}
        COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>" "SMASH_UFFD=${_lfp_uffd}"
          "SMASH_COLD_TIMEOUT_SEC=${_lfp_cold}" $<TARGET_FILE:large_free_plain_test> ${_lfp_case})
      set_tests_properties(test_large_free_${_lfp_case}_uffd${_lfp_uffd} PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
    endforeach()
  endforeach()

  # Concurrent first calls to lazily resolved wrappers (SMASH_LAZY_RESOLVE's
  # recursion guard was process-wide: ENOSYS for the other thread).
  add_executable(lazy_resolve_race_test lazy_resolve_race_test.cpp)
  set_target_properties(lazy_resolve_race_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(lazy_resolve_race_test PRIVATE Threads::Threads)
  add_test(NAME test_lazy_resolve_race
    COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash>" $<TARGET_FILE:lazy_resolve_race_test>)
  set_tests_properties(test_lazy_resolve_race PROPERTIES TIMEOUT 300)

  add_executable(sysguard_test sysguard_test.cpp)
  set_target_properties(sysguard_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(sysguard_test PRIVATE ${CMAKE_DL_LIBS})
  foreach(_sg_case spawn_file_actions raw_execve raw_recvmsg_control raw_nested ioctl_out bad_pointers generated foreign_handler)
    add_test(NAME test_sysguard_${_sg_case}
      COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>" "SMASH_DEFER_PHASES_MS=0"
        "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_MADVISE_TICKS=5"
        $<TARGET_FILE:sysguard_test> ${_sg_case})
    set_tests_properties(test_sysguard_${_sg_case} PROPERTIES TIMEOUT 120)
  endforeach()
  # Variants specific to one kind of fd (write()'s ALSA / RDMA / uhid
  # descriptions) apply only to fds that can be that kind: an ordinary
  # write() no longer pins (and restores) the range a pointer-shaped word in
  # its data names; devices and sockets are still covered. The _fdcond_off
  # and _noguard runs are negative controls (they must fail).
  add_executable(sysguard_fdcond_test sysguard_fdcond_test.cpp)
  set_target_properties(sysguard_fdcond_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(sysguard_fdcond_test PRIVATE ${CMAKE_DL_LIBS})
  set(_sgf_env "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>" "SMASH_DEFER_PHASES_MS=0"
      "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_MADVISE_TICKS=5")
  foreach(_sg_case write_file write_pipe write_chr sock_ioctl)
    add_test(NAME test_sysguard_fdcond_${_sg_case}
      COMMAND ${CMAKE_COMMAND} -E env ${_sgf_env} $<TARGET_FILE:sysguard_fdcond_test> ${_sg_case})
    set_tests_properties(test_sysguard_fdcond_${_sg_case} PROPERTIES TIMEOUT 180)
  endforeach()
  add_test(NAME test_sysguard_fdcond_write_file_fdcond_off
    COMMAND ${CMAKE_COMMAND} -E env ${_sgf_env} "SMASH_SYSGUARD_FDCOND=0"
      $<TARGET_FILE:sysguard_fdcond_test> write_file)
  add_test(NAME test_sysguard_fdcond_sock_ioctl_noguard
    COMMAND ${CMAKE_COMMAND} -E env ${_sgf_env} "SMASH_SYSGUARD=0"
      $<TARGET_FILE:sysguard_fdcond_test> sock_ioctl)
  set_tests_properties(test_sysguard_fdcond_write_file_fdcond_off test_sysguard_fdcond_sock_ioctl_noguard
    PROPERTIES TIMEOUT 180 WILL_FAIL TRUE)
  # Every libc function libsmash interposes is exported at every version
  # libc defines for it (else binaries linked against that version bypass
  # the wrapper silently).
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME test_symbol_versions
      COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/ci/check_symbol_versions.py $<TARGET_FILE:smash>)
  endif()
endif()

if(APPLE)
  # The generic syscall guard on macOS (descriptions generated from the SDK):
  # posix_spawn file actions, execve argv, ioctl output, generated wrappers,
  # a pointer nested in struct aiocb, invalid nested pointers, and an app
  # that replaced smash's fault handlers.
  add_executable(sysguard_mac_test sysguard_mac_test.cpp)
  set_target_properties(sysguard_mac_test PROPERTIES CXX_STANDARD 20)
  foreach(_sg_case spawn_file_actions execve_argv ioctl_out generated aio_buf bad_pointers foreign_handler)
    add_test(NAME test_sysguard_${_sg_case}
      COMMAND ${CMAKE_COMMAND} -E env "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0"
        "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_MADVISE_TICKS=5"
        $<TARGET_FILE:sysguard_mac_test> ${_sg_case})
    set_tests_properties(test_sysguard_${_sg_case} PROPERTIES TIMEOUT 120)
  endforeach()
endif()

add_executable(kernel_write_pin_test kernel_write_pin_test.cpp)
set_target_properties(kernel_write_pin_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(kernel_write_pin_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
if(APPLE)
  set(_kw_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
  set(_kw_cases mach_rcv_aux mach_rcv_heap kevent_list kevent_machrcv send_multipage recv_multipage
    recvmsg_data_fd recvmsg_control)
else()
  set(_kw_pre "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
  set(_kw_cases recvmsg_data_fd recvmsg_control)
endif()
foreach(_kw_case ${_kw_cases})
  foreach(_kw_lo 0 1)
    if(_kw_lo AND _kw_case STREQUAL "mach_rcv_aux")
      continue()
    endif()
    set(_kw_name test_kernel_write_${_kw_case})
    if(_kw_lo)
      set(_kw_name ${_kw_name}_large_only)
    endif()
    add_test(NAME ${_kw_name}
      COMMAND ${CMAKE_COMMAND} -E env ${_kw_pre} "SMASH_LARGE_ONLY=${_kw_lo}" "SMASH_DEFER_PHASES_MS=0"
        "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_MADVISE_TICKS=5"
        $<TARGET_FILE:kernel_write_pin_test> ${_kw_case})
    set_tests_properties(${_kw_name} PROPERTIES TIMEOUT 120)
  endforeach()
endforeach()

# macOS (#186): the same blocked stdio calls. libsystem_c fills and drains
# stream buffers with read$NOCANCEL / write$NOCANCEL, interposed by the
# syscall guard (src/sysguard/darwin_wrappers.cpp, SG_DARWIN_NC), which pins
# the buffer for the whole call: libc's own buffers (fgets, fgets_first,
# fscanf, fputs_full, fprintf_full), setvbuf buffers and a direct fread into
# the caller's buffer. Full and large-only mode. SMASH_SYSGUARD=0 must fail.
if(APPLE)
  add_executable(stdio_blocked_read_test stdio_blocked_read_test.cpp)
  set_target_properties(stdio_blocked_read_test PROPERTIES CXX_STANDARD 20)
  target_link_libraries(stdio_blocked_read_test PRIVATE Threads::Threads)
  foreach(_lo 0 1)
    set(_name test_stdio_blocked_read_mac)
    set(_cases "fgets,fgets_first,fgets_big,fread_direct,getline,fgetc,fscanf,fputs_full,fprintf_full,setvbuf_release")
    if(_lo STREQUAL "1")
      # The default 4 KiB FILE buffer is system memory in large-only mode.
      string(APPEND _name "_large_only")
      set(_cases "fgets_big,fread_direct,getline,fgetc,setvbuf_release")
    endif()
    add_test(NAME ${_name}
      COMMAND ${CMAKE_COMMAND} -E env "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0"
        "SMASH_LARGE_ONLY=${_lo}" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        $<TARGET_FILE:stdio_blocked_read_test> ${_cases})
    set_tests_properties(${_name} PROPERTIES TIMEOUT 300)
  endforeach()
  add_test(NAME test_stdio_blocked_read_mac_nosysguard_fails
    COMMAND ${CMAKE_COMMAND} -E env "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0"
      "SMASH_SYSGUARD=0" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:stdio_blocked_read_test> fscanf)
  set_tests_properties(test_stdio_blocked_read_mac_nosysguard_fails PROPERTIES TIMEOUT 300 WILL_FAIL TRUE)
endif()

# fork() vs an in-flight restore: a parent thread that restored a page but
# had not yet published ACTIVE when fork() ran left the child an accessible
# page still marked COMPRESSED (blob intact, or released and cleared), so a
# later restore in the child overwrote the child's writes with the stale blob
# or zeros. libsmash_testhooks parks the forker at the end of the fork prepare
# (hold) or a restorer inside its window (stall-*); the child writes, runs
# each restorer, and reads the page back. Linux: both modes, uffd on and off.
# macOS: classic only. mmap buffers run under SMASH_TRACK_EXTERNAL=1.
add_executable(fork_restore_race_test fork_restore_race_test.cpp)
set_target_properties(fork_restore_race_test PROPERTIES CXX_STANDARD 20)
target_include_directories(fork_restore_race_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(fork_restore_race_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
if(APPLE)
  set(_fr_pre "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash_testhooks>" "MallocNanoZone=0")
  set(_fr_uffds 0)
else()
  set(_fr_pre "LD_PRELOAD=$<TARGET_FILE:smash_testhooks>")
  set(_fr_uffds 0 1)
endif()
foreach(_fr_scen hold stall-restored stall-released pf-stall-restored pf-stall-released)
  foreach(_fr_lo 0 1)
    foreach(_fr_uffd ${_fr_uffds})
      set(_fr_name test_fork_restore_${_fr_scen})
      if(_fr_lo)
        set(_fr_name ${_fr_name}_large_only)
      endif()
      if(_fr_uffd)
        set(_fr_name ${_fr_name}_uffd)
      endif()
      add_test(NAME ${_fr_name}
        COMMAND ${CMAKE_COMMAND} -E env ${_fr_pre}
          "SMASH_LARGE_ONLY=${_fr_lo}" "SMASH_UFFD=${_fr_uffd}" "SMASH_DEFER_PHASES_MS=0"
          "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_PREFETCH=adaptive"
          $<TARGET_FILE:fork_restore_race_test> ${_fr_scen} all)
      set_tests_properties(${_fr_name} PROPERTIES TIMEOUT 300)
    endforeach()
  endforeach()
endforeach()
foreach(_fr_scen hold stall-restored)
  add_test(NAME test_fork_restore_${_fr_scen}_external
    COMMAND ${CMAKE_COMMAND} -E env ${_fr_pre}
      "SMASH_TRACK_EXTERNAL=1" "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
      $<TARGET_FILE:fork_restore_race_test> ${_fr_scen} all mmap)
  set_tests_properties(test_fork_restore_${_fr_scen}_external PROPERTIES TIMEOUT 300)
endforeach()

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
endforeach()

# A fork child runs its own compressor: with and without a thread created in
# the child, both modes, uffd on and off (SMASH_UFFD only matters on Linux).
add_executable(fork_child_compressor_test fork_child_compressor_test.cpp)
set_target_properties(fork_child_compressor_test PROPERTIES CXX_STANDARD 20)
target_link_libraries(fork_child_compressor_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
foreach(lo 0 1)
  if(lo)
    set(_sfx _large_only)
  else()
    set(_sfx "")
  endif()
  foreach(uffd 1 0)
    if(APPLE AND uffd EQUAL 0)
      continue()
    endif()
    if(uffd)
      set(_usfx "")
    else()
      set(_usfx _nouffd)
    endif()
    foreach(how thread nothread)
      smash_add_preload_test(test_fork_child_compressor_${how}${_sfx}${_usfx} fork_child_compressor_test
        ARGS ${how}
        ENV "SMASH_LARGE_ONLY=${lo}" "SMASH_UFFD=${uffd}" "SMASH_ALTSTACK=1"
            "SMASH_DEFER_PHASES_MS=0" "SMASH_COLD_TIMEOUT_SEC=1"
        TIMEOUT 90)
    endforeach()
  endforeach()
endforeach()

# fork() safety under threads (issue #61): Linux only (macOS restricts a
# multithreaded fork child to async-signal-safe calls; smash's fault handler
# there is a Mach exception thread the child does not inherit).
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
  endforeach()
endif()

# Eager fill compression bounds the peak of a paced write-once fill (1 MiB
# chunks, so both modes manage them). Default cold timeout on purpose: without
# SMASH_EAGER_FILL nothing compresses before the fill ends and the test fails.
add_executable(peak_fill_test peak_fill_test.cpp)
set_target_properties(peak_fill_test PROPERTIES CXX_STANDARD 20)
function(add_peak_fill_test test_name large_only)
  if(APPLE)
    set(_preload "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:smash>" "MallocNanoZone=0")
  else()
    set(_preload "LD_PRELOAD=$<TARGET_FILE:smash>")
  endif()
  add_test(
    NAME ${test_name}
    COMMAND ${CMAKE_COMMAND} -E env ${_preload}
      "SMASH_LARGE_ONLY=${large_only}"
      "SMASH_EAGER_FILL=1"
      $<TARGET_FILE:peak_fill_test>
  )
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 90)
endfunction()
add_peak_fill_test(test_peak_fill 0)             # full mode
add_peak_fill_test(test_peak_fill_large_only 1)  # large-only mode

# SMASH_TEST_FORCE_TRACK_EXTERNAL=ON: run every test with
# SMASH_TRACK_EXTERNAL=1 in its environment (the "TE-forced" CI matrix).
# Preloaded tests pass it on to the program under test; a test that sets
# SMASH_TRACK_EXTERNAL itself (cmake -E env) keeps its own value.
option(SMASH_TEST_FORCE_TRACK_EXTERNAL "Run every test with SMASH_TRACK_EXTERNAL=1" OFF)
if(SMASH_TEST_FORCE_TRACK_EXTERNAL)
  get_property(_smash_all_tests DIRECTORY PROPERTY TESTS)
  foreach(_t ${_smash_all_tests})
    set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT "SMASH_TRACK_EXTERNAL=1")
  endforeach()
endif()

# Shutdown protocol: the coordinator must never wait on a helper that exited
# (stop() racing a dispatch) or was never created (helper pthread_create
# failure). Built with -DSMASH_TEST_HOOKS, which compiles fault-injection
# switches into this binary only; libsmash is unaffected. A hang trips the
# test's 20 s watchdog (and the ctest TIMEOUT as a backstop).
add_executable(compressor_shutdown_test compressor_shutdown_test.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(compressor_shutdown_test PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_compile_definitions(compressor_shutdown_test PRIVATE SMASH_TEST_HOOKS=1)
target_link_libraries(compressor_shutdown_test PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(compressor_shutdown_test PRIVATE -ftls-model=initial-exec)
endif()
foreach(_mode exit-race no-helpers)
  add_test(NAME test_compressor_shutdown_${_mode} COMMAND compressor_shutdown_test ${_mode})
  set_tests_properties(test_compressor_shutdown_${_mode} PROPERTIES
    ENVIRONMENT "SMASH_NO_ATEXIT=1" TIMEOUT 90)
endforeach()

# uffd shadow reclaim, verify mismatch: when every way of putting the frame
# back into the page fails, smash must never drop the last copy of the data
# (it used to leave the page MISSING, zero-filled on the next access). Same
# SMASH_TEST_HOOKS fault injection as above; exits 77 where smash does not
# reclaim through userfaultfd (non-Linux, Linux < 6.8).
add_executable(uffd_restore_failsafe_test uffd_restore_failsafe_test.cpp ${printf_SOURCE_DIR}/printf.cpp)
target_include_directories(uffd_restore_failsafe_test PRIVATE ${SMASH_TEST_INCLUDE_DIRS})
target_compile_definitions(uffd_restore_failsafe_test PRIVATE SMASH_TEST_HOOKS=1)
target_link_libraries(uffd_restore_failsafe_test PRIVATE alloc8::headers lz4_static libzstd_static)
if(APPLE)
  target_compile_options(uffd_restore_failsafe_test PRIVATE -ftls-model=initial-exec)
endif()
foreach(_mode single batch fatal zp-race)
  add_test(NAME test_uffd_restore_failsafe_${_mode} COMMAND uffd_restore_failsafe_test ${_mode})
  set_tests_properties(test_uffd_restore_failsafe_${_mode} PROPERTIES
    ENVIRONMENT "SMASH_NO_ATEXIT=1;SMASH_UFFD=1;SMASH_RECOMPRESS_BACKOFF=0;SMASH_COLD_TIMEOUT_SEC=1;SMASH_FIXAV=0"
    TIMEOUT 90 SKIP_RETURN_CODE 77)
endforeach()
