# A genuine JVM crash under smash must reach HotSpot's crash reporter (an
# hs_err file, the same exit status as without smash: 134, SIGABRT, on Linux)
# in bounded time, not cycle between smash's SIGSEGV handler and HotSpot's
# chained one (no hs_err, a spinning or stack-overflowing JVM).
#
# cmake -DJAVA=... -DJAVAC=... -DSRC=CrashLate.java -DWORK=dir
#       -DPRELOAD=LD_PRELOAD|DYLD_INSERT_LIBRARIES -DLIB=libsmash -DDELAY=s
#       [-DEXTRA_ENV=VAR=value] -P java_crash_report_test.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/classes" "${WORK}/plain" "${WORK}/smash")
execute_process(COMMAND "${JAVAC}" -nowarn -d "${WORK}/classes" "${SRC}"
  RESULT_VARIABLE rc OUTPUT_QUIET ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "javac failed (${rc}): ${err}")
endif()

# java under `cmake -E env` (not a shell: macOS strips DYLD_* for SIP binaries).
function(run_java tag out_rc)
  set(dir "${WORK}/${tag}")
  set(envs SMASH_SIGTRACE_UNUSED=1)
  if(tag STREQUAL "smash")
    set(envs "${PRELOAD}=${LIB}" "SMASH_COLD_TIMEOUT_SEC=1" "SMASH_DEFER_PHASES_MS=0")
    if(APPLE)
      list(APPEND envs "MallocNanoZone=0")
    endif()
    if(EXTRA_ENV)
      list(APPEND envs "${EXTRA_ENV}")
    endif()
  endif()
  string(TIMESTAMP t0 "%s")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env ${envs}
      "${JAVA}" -Xmx256m -XX:-CreateCoredumpOnCrash "-XX:ErrorFile=${dir}/hs_err_%p.log"
      -cp "${WORK}/classes" CrashLate "${DELAY}"
    WORKING_DIRECTORY "${dir}"
    RESULT_VARIABLE r OUTPUT_FILE "${dir}/stdout" ERROR_FILE "${dir}/stderr"
    TIMEOUT 120)
  string(TIMESTAMP t1 "%s")
  math(EXPR secs "${t1} - ${t0}")
  file(GLOB hs "${dir}/hs_err_*.log")
  list(LENGTH hs nhs)
  message(STATUS "${tag}: result '${r}' after ${secs} s, ${nhs} hs_err file(s)")
  if(nhs EQUAL 0)
    message(FATAL_ERROR "${tag}: no hs_err file (result '${r}'); stderr: ${dir}/stderr")
  endif()
  list(GET hs 0 hs0)
  file(STRINGS "${hs0}" sigline REGEX "SIG(SEGV|BUS)" LIMIT_COUNT 1)
  if(NOT sigline)
    message(FATAL_ERROR "${tag}: ${hs0} does not report the SIGSEGV/SIGBUS")
  endif()
  set(${out_rc} "${r}" PARENT_SCOPE)
endfunction()

# A JVM that does not even start under this libsmash (the JVM fixes are not
# in it) cannot tell us anything about crash reports: skip.
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "${PRELOAD}=${LIB}" "SMASH_COLD_TIMEOUT_SEC=1"
    "${JAVA}" -Xmx256m -cp "${WORK}/classes" CrashLate -1
  RESULT_VARIABLE pre OUTPUT_VARIABLE pre_out ERROR_QUIET TIMEOUT 60)
if(NOT pre EQUAL 0)
  message(STATUS "SKIP: a JVM that does not crash fails under this libsmash ('${pre}')")
  return()
endif()

run_java(plain plain_rc)
run_java(smash smash_rc)
if(NOT smash_rc STREQUAL plain_rc)
  message(FATAL_ERROR "exit status under smash '${smash_rc}' differs from without smash '${plain_rc}'")
endif()
message(STATUS "PASS: hs_err written, exit status ${smash_rc} as without smash")
