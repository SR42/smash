# `cmake --install` of this build must put exactly the documented layout under
# the prefix (CMakeLists.txt, "Install": the launcher, the packages, the
# container image and the Homebrew formula all rely on it), and nothing of the
# dependencies: alloc8 and zstd carry install() rules of their own (headers,
# libzstd.a, cmake and pkg-config files), which stay out only as long as both
# are added EXCLUDE_FROM_ALL. The installed launcher must then find the
# installed library, not the build tree's. Invoked as:
#   cmake -DBUILD=.. -DOUT=.. -DLIBNAME=.. -DESTIMATE=0|1 -DLINUX=0|1
#         [-DCONFIG=..] -P install_layout_test.cmake
file(REMOVE_RECURSE "${OUT}")
set(cfg "")
if(CONFIG)
  set(cfg --config "${CONFIG}")
endif()
execute_process(
  COMMAND ${CMAKE_COMMAND} --install "${BUILD}" --prefix "${OUT}" ${cfg}
  RESULT_VARIABLE rc OUTPUT_VARIABLE log ERROR_VARIABLE log)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "cmake --install failed (rc=${rc}):\n${log}")
endif()

set(want
  bin/smash
  include/smash/idled_protocol.h
  include/smash/smash.h
  lib/${LIBNAME}
  share/doc/smash/LICENSE
  share/doc/smash/README.md)
if(ESTIMATE)
  list(APPEND want bin/smash-estimate)
endif()
if(LINUX)
  list(APPEND want share/doc/smash/copyright)
endif()
file(GLOB_RECURSE got LIST_DIRECTORIES false RELATIVE "${OUT}" "${OUT}/*")
list(SORT want)
list(SORT got)
if(NOT "${got}" STREQUAL "${want}")
  string(REPLACE ";" "\n  " g "${got}")
  string(REPLACE ";" "\n  " w "${want}")
  message(FATAL_ERROR "install tree differs from the layout.\ninstalled:\n  ${g}\nexpected:\n  ${w}")
endif()

# A preload library is mapped, never executed: 0644 (Debian policy too).
execute_process(COMMAND sh -c "test ! -x '${OUT}/lib/${LIBNAME}'" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "lib/${LIBNAME} is installed executable")
endif()

# The installed launcher resolves ../lib from its own location.
execute_process(COMMAND "${OUT}/bin/smash" version
  RESULT_VARIABLE rc OUTPUT_VARIABLE ver ERROR_VARIABLE ver)
get_filename_component(real "${OUT}" REALPATH)
if(NOT rc EQUAL 0 OR (NOT ver MATCHES "library: ${OUT}/lib/${LIBNAME}"
                      AND NOT ver MATCHES "library: ${real}/lib/${LIBNAME}"))
  message(FATAL_ERROR "installed launcher does not use the installed library (rc=${rc}):\n${ver}")
endif()
