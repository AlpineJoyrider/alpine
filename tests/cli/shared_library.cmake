# Dynamic executables and shared libraries, checked with the system dynamic linker and C
# compiler. Variables: ALPINE, CC, SOURCE_DIR, WORK_DIR.
function(run expected_output)
  execute_process(COMMAND ${ARGN} WORKING_DIRECTORY "${WORK_DIR}" RESULT_VARIABLE result
                  OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT result EQUAL 0)
    string(JOIN " " command ${ARGN})
    message(FATAL_ERROR "'${command}' failed (${result}): ${output}${error}")
  endif()
  if(NOT expected_output STREQUAL "-" AND NOT output STREQUAL expected_output)
    string(JOIN " " command ${ARGN})
    message(FATAL_ERROR "'${command}' printed '${output}', not '${expected_output}'")
  endif()
endfunction()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
set(ENV{LD_LIBRARY_PATH} "${WORK_DIR}")

# 1. A dynamic executable that uses libc.
run(- "${ALPINE}" build "${SOURCE_DIR}/hello.hil" -lc -o hello)
run("hello, 42\n" "${WORK_DIR}/hello")

# 2. A shared library from Alpine, used by a C program and by an Alpine program.
run(- "${ALPINE}" build "${SOURCE_DIR}/mylib.hil" --emit=shared --soname=libmylib.so -lc
    -o libmylib.so)
run(- "${CC}" "${SOURCE_DIR}/use_mylib.c" -L. -lmylib -o use_mylib)
run("greetings from an Alpine shared library\n15 16 1042\n" "${WORK_DIR}/use_mylib")
run(- "${ALPINE}" build "${SOURCE_DIR}/app.hil" libmylib.so -lc -o app)
run("greetings from an Alpine shared library\n" "${WORK_DIR}/app")

# 3. GCC objects in an Alpine program: copy relocations, callbacks and constructors.
run(- "${CC}" -c "${SOURCE_DIR}/helper.c" -o helper.o)
run(- "${CC}" -c -fPIC "${SOURCE_DIR}/ctor.c" -o ctor.o)
run(- "${ALPINE}" build "${SOURCE_DIR}/helper_main.hil" helper.o ctor.o -lc -o helper)
run("helper destructor ran\n" "${WORK_DIR}/helper")

# 4. A shared library with constructors, loaded by a C program.
run(- "${ALPINE}" build "${SOURCE_DIR}/wrap.hil" ctor.o -lc --emit=shared -o libwrap.so)
run(- "${CC}" "${SOURCE_DIR}/use_wrap.c" -L. -lwrap -o use_wrap)
run("destructor ran\n" "${WORK_DIR}/use_wrap")

# 5. Code that is not position-independent cannot go in a shared library.
execute_process(COMMAND "${ALPINE}" build "${SOURCE_DIR}/wrap.hil" helper.o ctor.o -lc
                        --emit=shared -o libbad.so
                WORKING_DIRECTORY "${WORK_DIR}" RESULT_VARIABLE result ERROR_VARIABLE error)
if(result EQUAL 0 OR NOT error MATCHES "-fPIC")
  message(FATAL_ERROR "linking non-PIC code into a shared library should fail: ${error}")
endif()
