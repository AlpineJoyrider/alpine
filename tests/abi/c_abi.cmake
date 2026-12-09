# Builds an Alpine file to an object, links it with a C driver using the system C compiler, and
# runs the result, which prints "ok" when every ABI check passes.
# Variables: ALPINE, CC, INPUT, DRIVER, OUTPUT.
execute_process(COMMAND "${ALPINE}" build "${INPUT}" -o "${OUTPUT}.o" --emit=obj
                RESULT_VARIABLE result ERROR_VARIABLE error)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "alpine build failed: ${error}")
endif()
execute_process(COMMAND "${CC}" "${DRIVER}" "${OUTPUT}.o" -o "${OUTPUT}"
                RESULT_VARIABLE result ERROR_VARIABLE error)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "the C compiler failed: ${error}")
endif()
execute_process(COMMAND "${OUTPUT}" RESULT_VARIABLE result OUTPUT_VARIABLE output)
if(NOT result EQUAL 0 OR NOT output STREQUAL "ok\n")
  message(FATAL_ERROR "ABI checks failed (exit ${result}):\n${output}")
endif()
