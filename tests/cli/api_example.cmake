# Runs an API example from examples/api that writes an executable, then, when RUN is set, runs
# that executable and checks its output and exit code.
# Variables: EXAMPLE, OUTPUT, RUN, EXPECTED_OUTPUT, EXPECTED_EXIT, and optionally EXTRA_ARGS.
execute_process(COMMAND "${EXAMPLE}" "${OUTPUT}" ${EXTRA_ARGS}
                RESULT_VARIABLE example_result ERROR_VARIABLE example_error)
if(NOT example_result EQUAL 0)
  message(FATAL_ERROR "the example failed (${example_result}): ${example_error}")
endif()
if(NOT EXISTS "${OUTPUT}")
  message(FATAL_ERROR "the example wrote no '${OUTPUT}'")
endif()
if(NOT RUN)
  return()
endif()
execute_process(COMMAND "${OUTPUT}" RESULT_VARIABLE run_result OUTPUT_VARIABLE run_output)
if(NOT run_result EQUAL EXPECTED_EXIT)
  message(FATAL_ERROR "the program exited with ${run_result}, expected ${EXPECTED_EXIT}")
endif()
if(NOT run_output STREQUAL EXPECTED_OUTPUT)
  message(FATAL_ERROR "unexpected output: '${run_output}'")
endif()
