# Builds an Alpine file to an object, links it with a C driver using the system C compiler, and
# runs the result, which prints "ok" when every ABI check passes.
# Variables: ALPINE, CC, INPUT, DRIVER, OUTPUT, and optionally OPT: an Alpine optimization
# level such as -O1, which also builds the C driver with -O2 (so that it keeps values in
# callee-saved registers across calls into Alpine code). For another machine: TARGET, the
# --target triple; CC_ARGS, extra C compiler flags (like -static); RUNNER, a program that
# runs the executable (like qemu-aarch64); EMIT, "lib" to build an archive instead of an object
# (it then carries the float runtime the code calls); MARCH, an Alpine -march value.
set(alpine_args "")
set(emit obj)
set(suffix o)
if(EMIT STREQUAL "lib")
  set(emit lib)
  set(suffix a)
endif()
set(cc_args ${CC_ARGS})
if(TARGET)
  list(APPEND alpine_args "--target=${TARGET}")
endif()
if(MARCH)
  list(APPEND alpine_args "-march=${MARCH}")
endif()
if(OPT)
  list(APPEND alpine_args "${OPT}")
  list(APPEND cc_args "-O2")
endif()
execute_process(COMMAND "${ALPINE}" build "${INPUT}" -o "${OUTPUT}.${suffix}" --emit=${emit}
                        ${alpine_args}
                RESULT_VARIABLE result ERROR_VARIABLE error)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "alpine build failed: ${error}")
endif()
execute_process(COMMAND "${CC}" ${cc_args} "${DRIVER}" "${OUTPUT}.${suffix}" -o "${OUTPUT}"
                RESULT_VARIABLE result ERROR_VARIABLE error)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "the C compiler failed: ${error}")
endif()
execute_process(COMMAND ${RUNNER} "${OUTPUT}" RESULT_VARIABLE result OUTPUT_VARIABLE output)
if(NOT result EQUAL 0 OR NOT output STREQUAL "ok\n")
  message(FATAL_ERROR "ABI checks failed (exit ${result}):\n${output}")
endif()
