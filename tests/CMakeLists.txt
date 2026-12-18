add_library(alpine_test_framework STATIC
  framework/filecheck.cpp
  framework/test_main.cpp)
target_link_libraries(alpine_test_framework PUBLIC alpine PRIVATE alpine_options)

add_executable(alpine_unit_tests
  unit/aarch64_encoder_test.cpp
  unit/apint_test.cpp
  unit/arena_test.cpp
  unit/data_layout_test.cpp
  unit/filecheck_test.cpp
  unit/float_format_test.cpp
  unit/hil_test.cpp
  unit/interpreter_test.cpp
  unit/lil_builder_test.cpp
  unit/link_test.cpp
  unit/memory_ssa_test.cpp
  unit/opt_exhaustive_test.cpp
  unit/opt_test.cpp
  unit/triple_test.cpp
  unit/x86_avx_test.cpp
  unit/x86_encoder_test.cpp
  unit/x86_outliner_test.cpp
  unit/x86_peephole_test.cpp
  unit/x86_scalarize_test.cpp
  unit/x86_scheduler_test.cpp)
target_link_libraries(alpine_unit_tests PRIVATE alpine_test_framework alpine_options)
add_test(NAME unit COMMAND alpine_unit_tests)

add_executable(lil_test runner/lil_test.cpp framework/filecheck.cpp)
target_link_libraries(lil_test PRIVATE alpine alpine_options)
target_compile_definitions(lil_test PRIVATE ALPINE_TEST_SUPPORT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/native")

file(GLOB lil_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lil/*.lil")
foreach(lil_file IN LISTS lil_files)
  get_filename_component(test_name "${lil_file}" NAME_WE)
  add_test(NAME lil/${test_name} COMMAND lil_test "${lil_file}")
  set_tests_properties(lil/${test_name} PROPERTIES TIMEOUT 300)
endforeach()

file(GLOB hil_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/hil/*.hil")
foreach(hil_file IN LISTS hil_files)
  get_filename_component(test_name "${hil_file}" NAME_WE)
  add_test(NAME hil/${test_name} COMMAND lil_test "${hil_file}")
  set_tests_properties(hil/${test_name} PROPERTIES TIMEOUT 300)
endforeach()

# End-to-end: the CLI builds real executables, which run on Linux x86-64 hosts.
if(TARGET alpine_cli AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  foreach(variant IN ITEMS plain stripped hil optimized native)
    set(extra_args "")
    set(input hello.lil)
    if(variant STREQUAL "stripped")
      set(extra_args "--strip")
    elseif(variant STREQUAL "hil")
      set(input hello.hil)
    elseif(variant STREQUAL "optimized")
      set(input hello.hil)
      set(extra_args "-O1")
    elseif(variant STREQUAL "native")
      set(input hello.hil)
      set(extra_args "-O3;-march=native")
    endif()
    add_test(NAME cli/hello_${variant}
             COMMAND ${CMAKE_COMMAND}
                     -DALPINE=$<TARGET_FILE:alpine_cli>
                     -DINPUT=${PROJECT_SOURCE_DIR}/examples/${input}
                     -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/hello_${variant}
                     "-DEXPECTED_OUTPUT=Hello, world!\n"
                     "-DEXTRA_ARGS=${extra_args}"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/build_and_run.cmake)
  endforeach()

  # C ABI cross-tests against the system C compiler, when there is one.
  find_program(ALPINE_TEST_CC NAMES cc gcc clang)
  if(ALPINE_TEST_CC)
    foreach(abi_name IN ITEMS structs variadic cpu_has)
      foreach(level IN ITEMS O0 O1 O2)
        set(abi_test abi/${abi_name}_${level})
        set(opt_flag -${level})
        if(level STREQUAL "O0")
          set(abi_test abi/${abi_name})
          set(opt_flag "")
        endif()
        add_test(NAME ${abi_test}
                 COMMAND ${CMAKE_COMMAND}
                         -DALPINE=$<TARGET_FILE:alpine_cli>
                         -DCC=${ALPINE_TEST_CC}
                         -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/abi/${abi_name}.hil
                         -DDRIVER=${CMAKE_CURRENT_SOURCE_DIR}/abi/${abi_name}_main.c
                         -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/abi_${abi_name}_${level}
                         -DOPT=${opt_flag}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/abi/c_abi.cmake)
      endforeach()
    endforeach()
    if(EXISTS /lib64/ld-linux-x86-64.so.2)
      add_test(NAME cli/shared_library
               COMMAND ${CMAKE_COMMAND}
                       -DALPINE=$<TARGET_FILE:alpine_cli>
                       -DCC=${ALPINE_TEST_CC}
                       -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/cli/shared
                       -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/shared_library
                       -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/shared_library.cmake)
    endif()
    find_program(ALPINE_TEST_AR NAMES ar llvm-ar)
    if(ALPINE_TEST_AR)
      add_test(NAME cli/static_library
               COMMAND ${CMAKE_COMMAND}
                       -DALPINE=$<TARGET_FILE:alpine_cli>
                       -DCC=${ALPINE_TEST_CC}
                       -DAR=${ALPINE_TEST_AR}
                       -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/cli/archive
                       -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/static_library
                       -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/static_library.cmake)
    endif()
  endif()
endif()
