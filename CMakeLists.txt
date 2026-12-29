cmake_minimum_required(VERSION 3.15)
project(smash
  VERSION 0.1.2
  LANGUAGES C CXX
  DESCRIPTION "Compression-aware memory allocator"
)

# ── Default build type ──────────────────────────────────────────────────────
# Default to RelWithDebInfo (optimized + debug info) when the user hasn't picked
# a build type. Skipped for multi-config generators (Xcode, VS), which select
# the config at build time rather than configure time.
get_property(_smash_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT _smash_multi_config AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING
      "Choose the build type." FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
      Debug Release RelWithDebInfo MinSizeRel)
endif()

# Generate build/compile_commands.json so clangd (see .clangd) and other
# language servers can resolve include paths, defines, and per-file flags
# without needing the user to remember a CMake option.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Allow FetchContent_Populate for older CMake compatibility
if(POLICY CMP0169)
  cmake_policy(SET CMP0169 OLD)
endif()

# Timestamp URL-downloaded archives at extraction time rather than preserving
# the timestamps stored in the tarball.  Without this, bumping a dependency URL
# can leave the extracted sources looking older than their build outputs, so
# nothing rebuilds.  Applies to every FetchContent/ExternalProject URL download
# in the tree (LZ4, zstd, gperftools, the bench deps, ...).
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

# ── Default build type ────────────────────────────────────────────────────────
# smash is a performance-critical allocator, so a plain `cmake ..` must never
# produce an unoptimized library.  RelWithDebInfo keeps the symbols/line tables
# the allocator needs for profiling and for readable crash reports out of the
# fault handler; the -O3 promotion just below makes it as fast as Release, which
# would otherwise be the only way to get -O3 (at the cost of -g).
# We set the default here rather than letting alloc8 do it (it FORCEs Release
# into the cache when unset, which is where the "Setting build type to
# 'Release'" message came from): our optimization level should not depend on a
# fetched dependency's defaults, and anything between here and
# add_subdirectory(alloc8) should see the final value.  Multi-config generators
# (Xcode, Visual Studio) choose the config at build time, so they are left alone.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
               "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# ── -O3 for every optimized config ────────────────────────────────────────────
# CMake hardcodes -O2 for RelWithDebInfo (and for Release on some toolchains).
# Peak optimization matters more here than compile time, so promote -O2 to -O3
# in the optimized configs.  These are set as *normal* variables, which shadow
# the cache in this directory and every subdirectory — so alloc8, LZ4, zstd,
# mimalloc and the rest of the FetchContent/add_subdirectory tree get -O3 too,
# not just smash's own targets.  Substitution (rather than assignment) preserves
# whatever else the toolchain put in the flags, notably -g and -DNDEBUG.
if(NOT MSVC)
  foreach(_cfg RELWITHDEBINFO RELEASE)
    foreach(_lang C CXX)
      string(REPLACE "-O2" "-O3"
             CMAKE_${_lang}_FLAGS_${_cfg} "${CMAKE_${_lang}_FLAGS_${_cfg}}")
    endforeach()
  endforeach()
endif()

# ── C++ Standard ──────────────────────────────────────────────────────────────
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ── Threads ───────────────────────────────────────────────────────────────────
find_package(Threads REQUIRED)

# ── macOS: build fat arm64+arm64e so interposition works with all binaries ───
# System binaries (ls, cat, etc.) are arm64e (pointer authentication).
# DYLD_INSERT_LIBRARIES requires the dylib to match the process architecture.
if(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
  if("${CMAKE_OSX_ARCHITECTURES}" STREQUAL "")
    set(CMAKE_OSX_ARCHITECTURES "arm64;arm64e" CACHE STRING
        "Build universal arm64+arm64e for dyld interposition" FORCE)
  endif()
endif()

# ── Compiler flags ────────────────────────────────────────────────────────────
if(NOT WIN32)
  add_compile_options(
    -fvisibility=hidden
    -fno-builtin-malloc
    -fno-builtin-free
    -fno-builtin-realloc
    -fno-builtin-calloc
    -Wall
    -Wextra
    -Wpedantic
  )
endif()

# ── Pull in alloc8 ────────────────────────────────────────────────────────────
# By default smash is self-contained: it clones alloc8 from GitHub via
# FetchContent. To build against a local checkout instead (developer workflow,
# offline builds), pass -DALLOC8_DIR=/path/to/alloc8. ALLOC8_DIR is empty by
# default — we do NOT silently prefer a sibling ../alloc8, so the build is
# reproducible regardless of what happens to sit next to the source tree.
set(ALLOC8_DIR "" CACHE PATH "Local alloc8 source dir (empty = fetch from GitHub)")

# On Linux, use Smash's version script (extends alloc8's with syscall wrappers).
# Generated from src/smash_version_script.map.in with a per-arch GLIBC base
# version so malloc/free etc. are exported at a version that satisfies the
# binaries' requests (aarch64 binaries link against malloc@GLIBC_2.17, so
# emitting only @GLIBC_2.2.5 silently bypasses LD_PRELOAD interception).
# Must be set BEFORE add_subdirectory(alloc8) so alloc8 uses this path.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # pthread_cond_{wait,timedwait} (futex-wait pin wrappers): glibc's default
  # is GLIBC_2.3.2 on x86-64 (GLIBC_2.2.5 is the pre-NPTL compat ABI, which
  # must not be interposed) but the base GLIBC_2.17 on aarch64. They are
  # placed in the matching version node; a .symver alias to the base node
  # does not work, ld drops it when the plain name is assigned elsewhere.
  # The stdio fallback wrappers (linux_syscall_wrappers.cpp, StreamPin) for
  # the fortified and C99 scanf entry points are the same way: GLIBC_2.3.4,
  # GLIBC_2.4 and GLIBC_2.7 on x86-64, the base version on aarch64.
  set(_stdio_234 "__printf_chk; __fprintf_chk; __vprintf_chk; __vfprintf_chk;")
  set(_stdio_24 "__fgets_chk; __fgets_unlocked_chk;")
  set(_stdio_27 "__fread_chk; __fread_unlocked_chk; __isoc99_fscanf; __isoc99_scanf; __isoc99_vfscanf; __isoc99_vscanf;")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(SMASH_GLIBC_BASE_VERSION "GLIBC_2.17")
    set(SMASH_COND_SYMS_BASE "pthread_cond_wait; pthread_cond_timedwait; __register_atfork;")
    set(SMASH_COND_SYMS_232 "")
    set(SMASH_STDIO_SYMS_BASE "${_stdio_234} ${_stdio_24} ${_stdio_27}")
    set(SMASH_STDIO_SYMS_234 "")
    set(SMASH_STDIO_SYMS_24 "")
    set(SMASH_STDIO_SYMS_27 "")
  else()
    set(SMASH_GLIBC_BASE_VERSION "GLIBC_2.2.5")
    set(SMASH_COND_SYMS_BASE "")
    set(SMASH_COND_SYMS_232 "pthread_cond_wait; pthread_cond_timedwait; __register_atfork;")
    set(SMASH_STDIO_SYMS_BASE "")
    set(SMASH_STDIO_SYMS_234 "${_stdio_234}")
    set(SMASH_STDIO_SYMS_24 "${_stdio_24}")
    set(SMASH_STDIO_SYMS_27 "${_stdio_27}")
  endif()
  # Syscall-guard wrapper exports (generated: tools/sysguard/gen_linux_wrappers.py).
  include(${CMAKE_CURRENT_SOURCE_DIR}/src/sysguard/gen/linux_versions.cmake)
  # Those versions' nodes come from the generated SMASH_SG_NODES (x86-64):
  # add the stdio symbols to them, or to the base node where there is none.
  foreach(_v 234 24 27)
    if(_v STREQUAL "234")
      set(_node "GLIBC_2.3.4")
    elseif(_v STREQUAL "24")
      set(_node "GLIBC_2.4")
    else()
      set(_node "GLIBC_2.7")
    endif()
    if(SMASH_STDIO_SYMS_${_v})
      string(FIND "${SMASH_SG_NODES}" "${_node} { global: " _at)
      if(_at EQUAL -1)
        string(APPEND SMASH_STDIO_SYMS_BASE " ${SMASH_STDIO_SYMS_${_v}}")
      else()
        string(REPLACE "${_node} { global: " "${_node} { global: ${SMASH_STDIO_SYMS_${_v}} "
               SMASH_SG_NODES "${SMASH_SG_NODES}")
      endif()
    endif()
  endforeach()
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/smash_version_script.map.in
    ${CMAKE_CURRENT_BINARY_DIR}/smash_version_script.map
    @ONLY
  )
  # A node whose only symbols are generated ones can be empty on one
  # architecture (no aliases above aarch64's GLIBC_2.17 base); GNU ld rejects an
  # empty "global:" list, but an empty node is fine.
  file(READ ${CMAKE_CURRENT_BINARY_DIR}/smash_version_script.map _sg_map)
  string(REGEX REPLACE "global:[ \t\r\n]*}" "}" _sg_map "${_sg_map}")
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/smash_version_script.map "${_sg_map}")
  set(SMASH_VERSION_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/smash_version_script.map")
  set(ALLOC8_VERSION_SCRIPT "${SMASH_VERSION_SCRIPT}" CACHE INTERNAL "Version script" FORCE)
endif()

include(FetchContent)

if(ALLOC8_DIR)
  # Explicit local checkout requested.
  if(NOT EXISTS "${ALLOC8_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
      "ALLOC8_DIR=${ALLOC8_DIR} does not contain a CMakeLists.txt. "
      "Point it at a valid alloc8 checkout, or unset it to fetch from GitHub.")
  endif()
  message(STATUS "Using local alloc8 from ALLOC8_DIR=${ALLOC8_DIR}")
  add_subdirectory("${ALLOC8_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/alloc8" EXCLUDE_FROM_ALL)
else()
  # Default: self-contained. Clone alloc8 from GitHub.
  message(STATUS "Fetching alloc8 from GitHub (set -DALLOC8_DIR=... to use a local checkout)")
  FetchContent_Declare(
    alloc8
    GIT_REPOSITORY https://github.com/emeryberger/alloc8.git
    GIT_TAG main
    GIT_SHALLOW TRUE
  )
  # Populate + add_subdirectory(EXCLUDE_FROM_ALL) rather than
  # FetchContent_MakeAvailable: EXCLUDE_FROM_ALL keeps alloc8's install() rules
  # out of `cmake --install` / CPack (see "Install" below). FetchContent_Declare
  # only accepts EXCLUDE_FROM_ALL from CMake 3.28, above our 3.15 floor.
  FetchContent_GetProperties(alloc8)
  if(NOT alloc8_POPULATED)
    FetchContent_Populate(alloc8)
    add_subdirectory(${alloc8_SOURCE_DIR} ${alloc8_BINARY_DIR} EXCLUDE_FROM_ALL)
  endif()
endif()

# ── emeryberger/printf — allocation-free printf/snprintf ────────────────────
# Standard glibc snprintf may call malloc internally (for large field widths
# or when %g/%a paths grow scratch buffers). Inside the malloc fast path,
# fault handlers, or compressor threads, that recursion can deadlock or
# overflow the stack. We compile this header-then-included library directly
# into libsmash and #include "printf.h" wherever we format diagnostic output
# from those paths.
FetchContent_Declare(
  printf
  GIT_REPOSITORY https://github.com/emeryberger/printf.git
  GIT_TAG        master
  GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(printf)

# ── LZ4 compression library ──────────────────────────────────────────────────
FetchContent_Declare(
  lz4
  GIT_REPOSITORY https://github.com/lz4/lz4.git
  GIT_TAG v1.9.4
  GIT_SHALLOW TRUE
)
FetchContent_GetProperties(lz4)
if(NOT lz4_POPULATED)
  FetchContent_Populate(lz4)
  add_library(lz4_static STATIC ${lz4_SOURCE_DIR}/lib/lz4.c ${lz4_SOURCE_DIR}/lib/lz4hc.c)
  target_include_directories(lz4_static PUBLIC ${lz4_SOURCE_DIR}/lib)
  set_target_properties(lz4_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# ── Zstandard compression library ───────────────────────────────────────────
FetchContent_Declare(
  zstd
  GIT_REPOSITORY https://github.com/facebook/zstd.git
  GIT_TAG v1.5.6
  GIT_SHALLOW TRUE
)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
# EXCLUDE_FROM_ALL: zstd is statically linked into libsmash; its own install()
# rules (headers, libzstd.a, cmake/pkg-config files) must not be installed.
FetchContent_GetProperties(zstd)
if(NOT zstd_POPULATED)
  FetchContent_Populate(zstd)
  add_subdirectory(${zstd_SOURCE_DIR}/build/cmake ${zstd_BINARY_DIR} EXCLUDE_FROM_ALL)
endif()

# ── LTO ───────────────────────────────────────────────────────────────────────
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
if(ipo_supported)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

# ── libsmash shared library ──────────────────────────────────────────────────
# On Linux, gnu_wrapper.cpp already #includes new_delete.inc, so linking
# ALLOC8_COMMON_SOURCES (which contains new_delete.cpp) causes duplicate
# operator new/delete definitions. Only include common sources on non-Linux.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_SMASH_COMMON_SOURCES ${ALLOC8_COMMON_SOURCES})
endif()

# Linux: strdup & co. are smash's own (src/linux_foreign_malloc.cpp): they use
# the process's malloc when another allocator serves it. alloc8's public names
# for them are renamed out of the way (its custom* implementations stay), and
# its newer-glibc versions call smash's.
set(SMASH_FOREIGN_MALLOC_SOURCE "")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(SMASH_FOREIGN_MALLOC_SOURCE src/linux_foreign_malloc.cpp)
  foreach(_src ${ALLOC8_INTERPOSE_SOURCES} ${ALLOC8_COMMON_SOURCES} ${ALLOC8_THREAD_SOURCES})
    if(_src MATCHES "gnu_wrapper\\.cpp$")
      set_property(SOURCE ${_src} APPEND PROPERTY COMPILE_DEFINITIONS
        strdup=alloc8_strdup strndup=alloc8_strndup reallocarray=alloc8_reallocarray
        pvalloc=alloc8_pvalloc cfree=alloc8_cfree free_sized=alloc8_free_sized
        free_aligned_sized=alloc8_free_aligned_sized)
    elseif(_src MATCHES "/glibc_versions\\.cpp$")
      set_property(SOURCE ${_src} APPEND PROPERTY COMPILE_DEFINITIONS
        customreallocarray=smash_reallocarray_entry customfree_sized=smash_free_sized_entry
        customfree_aligned_sized=smash_free_aligned_sized_entry)
    endif()
  endforeach()
endif()

# Option to disable thread hooks (workaround for walrus crash)
option(SMASH_NO_THREAD_HOOKS "Disable alloc8 pthread interposition" OFF)

if(SMASH_NO_THREAD_HOOKS)
  set(_SMASH_THREAD_SOURCES "")
  set(_SMASH_THREAD_DEFINE "SMASH_NO_THREAD_HOOKS_BUILD")
  message(STATUS "Thread hooks DISABLED")
else()
  set(_SMASH_THREAD_SOURCES ${ALLOC8_THREAD_SOURCES})
  set(_SMASH_THREAD_DEFINE "")
  message(STATUS "Thread hooks enabled")
endif()

# Size classes: 16 per doubling between 1 and 2 KiB (step 64) instead of 8
# (step 128). A 1 KiB payload plus a small header (Redis's 1 KiB values are
# 1030-byte sds strings) then rounds to 1088 instead of 1152 bytes. Global
# definition: tests include the size-class headers directly.
# Per-item accounting of smash's own metadata in the metrics file
# (smash_debug_meta_bytes; needs SMASH_METRICS_RSS_PARTS=1). Diagnostics only.
option(SMASH_DEBUG_STATS "Per-item metadata accounting (diagnostic build)" OFF)
if(SMASH_DEBUG_STATS)
  add_compile_definitions(SMASH_DEBUG_STATS=1)
endif()

# Per-page lifecycle trace for the offline retention-policy simulator
# (src/util/retention_trace.h, tools/retention_sim/). Measurement only; the
# trace is written only when SMASH_RETENTION_TRACE_OUT is also set.
option(SMASH_RETENTION_TRACE "Per-page compress/refault/write trace (measurement build)" OFF)
if(SMASH_RETENTION_TRACE)
  add_compile_definitions(SMASH_RETENTION_TRACE=1)
endif()

option(SMASH_FINE_1K_CLASSES "16 size classes per doubling in 1-2 KiB" OFF)
if(SMASH_FINE_1K_CLASSES)
  add_compile_definitions(SMASH_FINE_1K_CLASSES=1)
endif()

# The syscall guard (src/sysguard): its own static library so test binaries
# that compile smash headers (the fault handler calls probeFixup) can link it
# without the heap.
add_library(smash_sysguard STATIC src/sysguard/sysguard.cpp)
target_include_directories(smash_sysguard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src ${printf_SOURCE_DIR})
target_link_libraries(smash_sysguard PRIVATE alloc8::headers ${CMAKE_DL_LIBS})

# macOS: the guard's descriptions are generated from the SDK being compiled
# against (clang's AST of its headers: prototypes and struct layouts), at
# build time -- SDKs differ in what they declare (struct aiocb gained
# aio_iov), so a table generated from one SDK does not compile with another.
# See agents/syscall-guard.md.
if(APPLE)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  set(_sg_sdk "${CMAKE_OSX_SYSROOT}")
  if(NOT _sg_sdk)
    execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE _sg_sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
  endif()
  set(SMASH_SYSGUARD_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/sysguard_gen)
  set(_sg_out ${SMASH_SYSGUARD_GEN_DIR}/sysguard/gen)
  add_custom_command(
    OUTPUT ${_sg_out}/darwin_table.inc ${_sg_out}/darwin_fns.inc
    COMMAND ${CMAKE_COMMAND} -E make_directory ${_sg_out}
    COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/sysguard/gen_darwin.py --build
            ${CMAKE_C_COMPILER} ${_sg_sdk} ${CMAKE_CURRENT_SOURCE_DIR}/tools/sysguard/darwin_protos.c
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/sysguard/darwin_overrides.txt
            ${_sg_out}/darwin_table.inc ${_sg_out}/darwin_fns.inc
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/sysguard/gen_darwin.py
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/sysguard/darwin_overrides.txt
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/sysguard/darwin_protos.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/sysguard/darwin_headers.h
    COMMENT "sysguard: generating the macOS descriptions from ${_sg_sdk}"
    VERBATIM)
  add_custom_target(smash_sysguard_gen DEPENDS ${_sg_out}/darwin_table.inc ${_sg_out}/darwin_fns.inc)
  add_dependencies(smash_sysguard smash_sysguard_gen)
  target_include_directories(smash_sysguard PRIVATE ${SMASH_SYSGUARD_GEN_DIR})
endif()

add_library(smash SHARED
  src/smash_heap.cpp
  src/linux_syscall_wrappers.cpp
  ${SMASH_FOREIGN_MALLOC_SOURCE}
  src/sysguard/linux_wrappers.cpp
  src/sysguard/darwin_wrappers.cpp
  ${printf_SOURCE_DIR}/printf.cpp
  ${ALLOC8_INTERPOSE_SOURCES}
  ${_SMASH_THREAD_SOURCES}
  ${_SMASH_COMMON_SOURCES}
)
target_include_directories(smash PRIVATE ${printf_SOURCE_DIR})
target_compile_definitions(smash PRIVATE SMASH_VERSION_STRING="${PROJECT_VERSION}")

# macOS arm64: keep hot per-thread state in a reserved pthread TSD slot (one
# `mrs` + load) instead of thread_locals (a _tlv_get_addr call each on Mach-O).
# See src/util/tsd_slot.h. The header is force-included so alloc8's wrappers
# store the caller hint there too (ALLOC8_CALLER_RA_HOOK); requires an alloc8
# with that hook (#error otherwise). Slot 89 is the one mimalloc uses; pick
# another reserved-but-unused slot if something else claims it.
if(APPLE)
  option(SMASH_TSD_SLOT "Per-thread state in a reserved pthread TSD slot (macOS)" ON)
  set(SMASH_TSD_SLOT_INDEX 89 CACHE STRING "pthread TSD slot used when SMASH_TSD_SLOT=ON")
  if(SMASH_TSD_SLOT)
    target_compile_definitions(smash PRIVATE
      SMASH_TSD_SLOT=${SMASH_TSD_SLOT_INDEX}
      SMASH_TSD_SLOT_STR="${SMASH_TSD_SLOT_INDEX}")
    target_compile_options(smash PRIVATE
      -include ${CMAKE_CURRENT_SOURCE_DIR}/src/util/tsd_slot.h)
  endif()
endif()

# Linux syscall wrappers need default visibility for LD_PRELOAD interposition.
# The global -fvisibility=hidden flag hides them otherwise.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set_source_files_properties(src/linux_syscall_wrappers.cpp src/sysguard/linux_wrappers.cpp PROPERTIES
    COMPILE_FLAGS "-fvisibility=default -fno-lto"
  )
endif()

target_include_directories(smash PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
if(APPLE)
  target_include_directories(smash PRIVATE ${SMASH_SYSGUARD_GEN_DIR})  # generated darwin_fns.inc
endif()

# Clang Thread Safety Analysis (https://clang.llvm.org/docs/ThreadSafetyAnalysis.html).
# Off by default (annotations in src/util/thread_safety.h are no-ops without it).
# Enable with -DSMASH_THREAD_SAFETY=ON under clang to statically prove that
# GUARDED_BY fields (e.g. VmRegion::FreeShard free_list/free_pool) are only
# touched while their lock is held, and REQUIRES functions are called locked.
# -Werror so a lock-discipline regression (like the 2026-06-25 free_pool race)
# fails the build instead of returning as a runtime livelock.
option(SMASH_THREAD_SAFETY "Enable clang -Wthread-safety static analysis (clang only)" OFF)
if(SMASH_THREAD_SAFETY)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(smash PRIVATE -Wthread-safety -Werror=thread-safety)
    message(STATUS "Clang Thread Safety Analysis ENABLED (-Wthread-safety -Werror)")
  else()
    message(WARNING "SMASH_THREAD_SAFETY=ON ignored: -Wthread-safety needs clang")
  endif()
endif()

# On Linux, link against alloc8 components manually instead of alloc8::interpose
# to avoid the INTERFACE version script and use Smash's instead (includes syscall wrappers)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # alloc8's exports at the newer GLIBC versions glibc-linked binaries
  # reference (pthread_create@GLIBC_2.34, reallocarray@GLIBC_2.26,
  # free_sized/free_aligned_sized@GLIBC_2.43). alloc8::interpose would add
  # these with its own version script; smash uses its own script, which
  # defines the matching nodes, so it adds the definitions itself.
  if(NOT ALLOC8_GLIBC_SYMVER_DEFINITIONS)
    message(FATAL_ERROR
      "alloc8 does not provide ALLOC8_GLIBC_SYMVER_DEFINITIONS (needs alloc8 >= d60d5e3, "
      "emeryberger/alloc8#26). Without it, glibc >= 2.34 binaries bypass smash's "
      "pthread_create interposer. Update ALLOC8_DIR.")
  endif()
  target_compile_definitions(smash PRIVATE ${ALLOC8_GLIBC_SYMVER_DEFINITIONS})
  target_link_libraries(smash PRIVATE alloc8::headers pthread dl)
  target_link_options(smash PRIVATE
    "LINKER:--version-script=${SMASH_VERSION_SCRIPT}"
    "LINKER:-Bsymbolic"
  )
else()
  target_link_libraries(smash PRIVATE alloc8::interpose)
endif()
target_link_libraries(smash PRIVATE smash_sysguard lz4_static libzstd_static Threads::Threads ${CMAKE_DL_LIBS})

# Add thread hooks define if disabled
if(SMASH_NO_THREAD_HOOKS)
  target_compile_definitions(smash PRIVATE SMASH_NO_THREAD_HOOKS_BUILD)
endif()

set_target_properties(smash PROPERTIES
  OUTPUT_NAME "smash"
  PREFIX "lib"
)
# Bind all PLT entries at load time (no lazy binding). The SIGSEGV handler
# must never trigger _dl_runtime_resolve — the dynamic linker's hash tables
# may live on smash-compressed pages, causing infinite signal recursion.
if(NOT APPLE)
  target_link_options(smash PRIVATE "LINKER:-z,now")
endif()

# ── Ablation defines (override config.h defaults via -DSMASH_*=value) ────────
# Numeric overrides (only when non-empty)
foreach(_var NUM_ARENAS COLD_TICKS VERY_COLD_TICKS DICT_TRAIN_SAMPLES
            PREFETCH_WINDOW COMPRESSOR_WORKERS COMPRESS_STORE_SHARDS
            LARGE_ALLOC_VM_THRESHOLD
            MAX_SLOTS_PER_PAGE COLD_ARENA_THRESHOLD
            ADAPTIVE_CAP_TARGET_PCT ADAPTIVE_CAP_MIN ADAPTIVE_CAP_MIN_SAMPLES)
  if(DEFINED SMASH_${_var} AND NOT "${SMASH_${_var}}" STREQUAL "")
    target_compile_definitions(smash PRIVATE "SMASH_${_var}=${SMASH_${_var}}")
  endif()
endforeach()
# Boolean ablation flags (define to enable, must be truthy)
foreach(_flag ABLATION_NO_ZERO_EAGER ABLATION_NO_ZERO_DEFERRED
              ABLATION_NO_SKIP_STATS ABLATION_NO_CHUNK_BITMAP
              ABLATION_NO_CALLSITE_ARENA ABLATION_PLACE_ANY_PAGE USE_LZ4
              COLD_ARENA_FEEDBACK PAGE_LOCAL_BATCH THREAD_ARENA_HASH
              ADAPTIVE_CAP MEASURE_COHORTS)
  if(SMASH_${_flag})
    target_compile_definitions(smash PRIVATE "SMASH_${_flag}=1")
  endif()
endforeach()

if(APPLE)
  set_target_properties(smash PROPERTIES
    SUFFIX ".dylib"
  )
endif()

# ── libsmash_testhooks: libsmash + SMASH_TEST_HOOKS fault injection ─────────
# Same sources and flags as libsmash (copied from the target, so it tracks
# every option above), plus -DSMASH_TEST_HOOKS. Only preload tests that need
# deterministic fault injection use it (tests/restore_race_test.cpp); the
# shipped library never contains the hooks.
if(NOT DEFINED SMASH_BUILD_TESTS OR SMASH_BUILD_TESTS)  # option() is declared below
  get_target_property(_smash_srcs smash SOURCES)
  add_library(smash_testhooks SHARED ${_smash_srcs})
  foreach(_prop INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_LIBRARIES LINK_OPTIONS
                CXX_STANDARD PREFIX SUFFIX)
    get_target_property(_v smash ${_prop})
    if(_v)
      set_target_properties(smash_testhooks PROPERTIES ${_prop} "${_v}")
    endif()
  endforeach()
  target_compile_definitions(smash_testhooks PRIVATE SMASH_TEST_HOOKS=1)
endif()

# ── libsmash_noopt: compression without allocation optimizations ─────────────
# Same code, but arenas=1, no zero-on-free (eager or deferred).
# Used to isolate the contribution of Smash's allocation design.
add_library(smash_noopt SHARED
  src/smash_heap.cpp
  src/linux_syscall_wrappers.cpp
  ${SMASH_FOREIGN_MALLOC_SOURCE}
  src/sysguard/linux_wrappers.cpp
  src/sysguard/darwin_wrappers.cpp
  ${printf_SOURCE_DIR}/printf.cpp
  ${ALLOC8_INTERPOSE_SOURCES}
  ${ALLOC8_THREAD_SOURCES}
  ${_SMASH_COMMON_SOURCES}
)

target_include_directories(smash_noopt PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${printf_SOURCE_DIR}
)
if(APPLE)
  target_include_directories(smash_noopt PRIVATE ${SMASH_SYSGUARD_GEN_DIR})  # generated darwin_fns.inc
endif()

# On Linux, use custom version script (same as smash target)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(smash_noopt PRIVATE ${ALLOC8_GLIBC_SYMVER_DEFINITIONS})
  target_link_libraries(smash_noopt PRIVATE alloc8::headers pthread dl)
  target_link_options(smash_noopt PRIVATE
    "LINKER:--version-script=${SMASH_VERSION_SCRIPT}"
    "LINKER:-Bsymbolic"
  )
else()
  target_link_libraries(smash_noopt PRIVATE alloc8::interpose)
endif()
target_link_libraries(smash_noopt PRIVATE smash_sysguard lz4_static libzstd_static Threads::Threads ${CMAKE_DL_LIBS})

set_target_properties(smash_noopt PROPERTIES
  OUTPUT_NAME "smash_noopt"
  PREFIX "lib"
)

target_compile_definitions(smash_noopt PRIVATE
  SMASH_ABLATION_NO_CALLSITE_ARENA=1
  SMASH_ABLATION_NO_ZERO_EAGER=1
  SMASH_ABLATION_NO_ZERO_DEFERRED=1
)

if(APPLE)
  set_target_properties(smash_noopt PROPERTIES SUFFIX ".dylib")
endif()

# ── libsmash_compress_only: DEPRECATED - use libsmash with SMASH_MODE=compress_only
# Kept for backwards compatibility. The main libsmash library now supports
# compress-only mode at runtime: SMASH_MODE=compress_only LD_PRELOAD=libsmash.so
#
# This separate library can still be useful when you want a smaller binary
# that doesn't include the full Smash allocator code.
add_library(smash_compress_only SHARED
  src/compress_only/co_interpose_mac.cpp
  src/compress_only/co_interpose_linux.cpp
  ${printf_SOURCE_DIR}/printf.cpp
)

target_include_directories(smash_compress_only PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${lz4_SOURCE_DIR}/lib
  ${zstd_SOURCE_DIR}/lib
  ${printf_SOURCE_DIR}
)

target_link_libraries(smash_compress_only PRIVATE alloc8::headers lz4_static libzstd_static Threads::Threads ${CMAKE_DL_LIBS})

set_target_properties(smash_compress_only PROPERTIES
  OUTPUT_NAME "smash_compress_only"
  PREFIX "lib"
)

target_compile_definitions(smash_compress_only PRIVATE SMASH_COMPRESS_ONLY=1)

# No fno-builtin-malloc since we want to forward to the real system malloc
target_compile_options(smash_compress_only PRIVATE
  -fvisibility=hidden -Wall -Wextra -Wpedantic
)

if(APPLE)
  set_target_properties(smash_compress_only PROPERTIES SUFFIX ".dylib")
endif()

# ── smash-estimate (Linux) ────────────────────────────────────────────────────
# Standalone "how much would smash save?" tool for a running process: no
# preload, no restart (tools/smash-estimate/, agents/estimator.md). Defined
# before tests/ so the test can check `if(TARGET smash-estimate)`.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  option(SMASH_BUILD_ESTIMATE "Build the smash-estimate tool" ON)
else()
  option(SMASH_BUILD_ESTIMATE "Build the smash-estimate tool (Linux only)" OFF)
endif()
if(SMASH_BUILD_ESTIMATE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(smash-estimate tools/smash-estimate/smash_estimate.cpp)
  set_target_properties(smash-estimate PROPERTIES CXX_STANDARD 20)
  # smash's size-class table (src/core/size_classes.h) for the allocator-layout
  # model; alloc8::headers only supplies the page-size macro (no interposer).
  target_include_directories(smash-estimate PRIVATE ${zstd_SOURCE_DIR}/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(smash-estimate PRIVATE libzstd_static alloc8::headers)
  # Same fixed layout and component as libsmash and the launcher (see Install).
  install(TARGETS smash-estimate RUNTIME DESTINATION bin COMPONENT smash)
endif()

# ── Launcher ───────────────────────────────────────────────────────
# bin/smash (POSIX sh) finds libsmash at ../lib (installed) or ../ (build tree:
# build/bin/smash -> build/libsmash.*). Install layout: ${prefix}/bin/smash and
# ${prefix}/lib/libsmash.{so,dylib} — packaging depends on these exact paths.
set(SMASH_VERSION "${PROJECT_VERSION}")
configure_file(bin/smash.in ${CMAKE_CURRENT_BINARY_DIR}/smash-launcher.gen @ONLY)
file(COPY ${CMAKE_CURRENT_BINARY_DIR}/smash-launcher.gen
     DESTINATION ${CMAKE_CURRENT_BINARY_DIR}/bin
     FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                      GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
file(RENAME ${CMAKE_CURRENT_BINARY_DIR}/bin/smash-launcher.gen
     ${CMAKE_CURRENT_BINARY_DIR}/bin/smash)
# Installed by the SMASH_INSTALL block below (COMPONENT smash).

# ── Install ───────────────────────────────────────────────────────────────────
# Layout contract (relied on by the bin/smash launcher, the Homebrew formula,
# the .deb/.rpm/.tar.gz packages and the container image):
#
#   ${prefix}/lib/libsmash.so      (Linux)   /  ${prefix}/lib/libsmash.dylib (macOS)
#   ${prefix}/bin/smash            POSIX sh launcher
#   ${prefix}/include/smash/       public headers
#   ${prefix}/share/doc/smash/     LICENSE, README.md (+ copyright on Linux)
#
# The library directory is deliberately a fixed `lib`, not GNUInstallDirs'
# CMAKE_INSTALL_LIBDIR (which becomes lib64 or lib/<multiarch> on some
# distros): libsmash is a preload library, not a link-time dependency, so a
# predictable path the launcher can compute from its own location matters
# more than distro libdir convention. Only libsmash is installed; the ablation
# variants (smash_noopt, smash_compress_only) and dependency install rules
# (alloc8, zstd — EXCLUDE_FROM_ALL above) stay out of the install tree.
# config.h is not installed: it is internal and includes alloc8 headers.
# (PROJECT_IS_TOP_LEVEL needs CMake 3.21; compare source dirs for 3.15.)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(_smash_top_level ON)
else()
  set(_smash_top_level OFF)
endif()
option(SMASH_INSTALL "Generate install() rules for libsmash" ${_smash_top_level})
if(SMASH_INSTALL)
  # 0644, not 0755: a shared library needs no execute bit to be mapped, and
  # Debian policy (lintian shared-library-is-executable) rejects it.
  install(TARGETS smash
    LIBRARY DESTINATION lib COMPONENT smash
      PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ
    RUNTIME DESTINATION bin COMPONENT smash)
  install(FILES include/smash/smash.h include/smash/idled_protocol.h
    DESTINATION include/smash COMPONENT smash)
  install(FILES LICENSE README.md DESTINATION share/doc/smash COMPONENT smash)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Debian policy wants a machine-readable share/doc/<package>/copyright.
    install(FILES packaging/debian/copyright DESTINATION share/doc/smash COMPONENT smash)
  endif()
  # Launcher generated from bin/smash.in (see "Launcher" above).
  install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/bin/smash DESTINATION bin COMPONENT smash)
  include(cmake/SmashCPack.cmake)
endif()

# ── Tests ─────────────────────────────────────────────────────────────────────
option(SMASH_BUILD_TESTS "Build smash tests" ON)
if(SMASH_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

# ── External comparison allocators ───────────────────────────────────────────
# Builds mimalloc / jemalloc / tcmalloc / Hoard as preloadable shared libraries
# into ${CMAKE_BINARY_DIR}/allocators/lib.  All BUILD_* options default OFF, so
# this is a no-op unless asked for (-DBUILD_ALL_ALLOCATORS=ON).  Added before
# bench/ so its allocator sources are configured first.
#
# Guarded on the directory existing: add_subdirectory() on a missing directory
# is a hard CMake error, which would break configure entirely for anyone whose
# tree lacks it (a partial checkout, an exported tarball, a sparse clone). The
# comparison allocators are a benchmarking convenience, never required to build
# or test smash, so degrade to a warning rather than taking the build down.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/allocators/CMakeLists.txt)
  add_subdirectory(allocators)
elseif(BUILD_ALL_ALLOCATORS OR BUILD_MIMALLOC OR BUILD_JEMALLOC
       OR BUILD_TCMALLOC OR BUILD_HOARD)
  # Only worth mentioning if they actually asked for the allocators.
  message(WARNING
    "Comparison allocators requested, but allocators/ is missing from this "
    "source tree — skipping. The BUILD_* allocator options will have no effect.")
endif()

# ── Benchmarks ───────────────────────────────────────────────────────────────
option(SMASH_BUILD_BENCH "Build smash benchmarks" OFF)
if(SMASH_BUILD_BENCH)
  add_subdirectory(bench)
endif()

# smash-idled: root helper giving unprivileged smash processes per-page read
# tracking through the kernel idle-page bitmap (include/smash/idled_protocol.h).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(smash-idled tools/smash_idled.cpp)
  target_include_directories(smash-idled PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
  find_package(Threads REQUIRED)
  target_link_libraries(smash-idled PRIVATE Threads::Threads)
endif()

