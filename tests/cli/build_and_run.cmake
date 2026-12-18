# Builds a LIL file with the alpine CLI, runs the program, and checks its output and exit code.
# Variables: ALPINE, INPUT, OUTPUT, EXPECTED_OUTPUT, EXTRA_ARGS, and optionally RUNNER, a
# program that runs the executable (like qemu-aarch64).
execute_process(COMMAND "${ALPINE}" build "${INPUT}" -o "${OUTPUT}" ${EXTRA_ARGS}
                RESULT_VARIABLE build_result ERROR_VARIABLE build_error)
if(NOT build_result EQUAL 0)
  message(FATAL_ERROR "alpine build failed: ${build_error}")
endif()
execute_process(COMMAND ${RUNNER} "${OUTPUT}" RESULT_VARIABLE run_result OUTPUT_VARIABLE run_output)
if(NOT run_result EQUAL 0)
  message(FATAL_ERROR "the program exited with ${run_result}")
endif()
if(NOT run_output STREQUAL EXPECTED_OUTPUT)
  message(FATAL_ERROR "unexpected output: '${run_output}'")
endif()
