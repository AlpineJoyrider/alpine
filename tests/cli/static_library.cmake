# Static libraries in both directions:
#  1. alpine links a HIL program against archives that the system C compiler and ar built;
#  2. the system C compiler links a C program against an archive that alpine built.
# Variables: ALPINE, CC, AR, SOURCE_DIR, WORK_DIR.
function(run)
  execute_process(COMMAND ${ARGN} WORKING_DIRECTORY "${WORK_DIR}" RESULT_VARIABLE result
                  OUTPUT_VARIABLE output ERROR_VARIABLE output)
  if(NOT result EQUAL 0)
    string(JOIN " " command ${ARGN})
    message(FATAL_ERROR "'${command}' failed (${result}): ${output}")
  endif()
endfunction()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
foreach(name IN ITEMS square twice unused)
  run("${CC}" -c "${SOURCE_DIR}/${name}.c" -o ${name}.o)
endforeach()
run("${AR}" rcs libsquare.a square.o unused.o)
run("${AR}" rcs libtwice.a twice.o)
run("${ALPINE}" build "${SOURCE_DIR}/main.hil" libsquare.a libtwice.a -o program)
execute_process(COMMAND "${WORK_DIR}/program" RESULT_VARIABLE status)
if(NOT status EQUAL 29)
  message(FATAL_ERROR "the program linked against C archives exited with ${status}, not 29")
endif()

run("${ALPINE}" build "${SOURCE_DIR}/add.hil" -o libadd.a --emit=lib)
run("${CC}" "${SOURCE_DIR}/driver.c" libadd.a -o driver)
run("${WORK_DIR}/driver")
