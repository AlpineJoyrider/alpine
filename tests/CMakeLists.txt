add_library(alpine_test_framework STATIC
  framework/filecheck.cpp
  framework/test_main.cpp)
target_link_libraries(alpine_test_framework PUBLIC alpine PRIVATE alpine_options)

add_executable(alpine_unit_tests
  unit/aarch64_encoder_test.cpp
  unit/aarch64_peephole_test.cpp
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
# The first of the C compilers named that compiles _BitInt(N) (GCC 14 or later, or Clang), or
# nothing.
function(alpine_find_bitint_cc out)
  set(probe ${CMAKE_CURRENT_BINARY_DIR}/bitint_probe.c)
  file(WRITE ${probe} "_BitInt(200) f(_BitInt(200) x) { return x + 1; }\n")
  set(found "")
  foreach(candidate IN LISTS ARGN)
    find_program(candidate_path NAMES ${candidate} NO_CACHE)
    if(candidate_path AND NOT found)
      execute_process(COMMAND ${candidate_path} -c ${probe}
                              -o ${CMAKE_CURRENT_BINARY_DIR}/bitint_probe.o
                      RESULT_VARIABLE result OUTPUT_QUIET ERROR_QUIET)
      if(result EQUAL 0)
        set(found ${candidate_path})
      endif()
    endif()
    unset(candidate_path)
  endforeach()
  set(${out} "${found}" PARENT_SCOPE)
endfunction()

# With qemu-aarch64, the runner also runs every native test compiled for AArch64 Linux.
find_program(ALPINE_TEST_QEMU_AARCH64 NAMES qemu-aarch64 qemu-aarch64-static)
if(ALPINE_TEST_QEMU_AARCH64)
  target_compile_definitions(lil_test PRIVATE ALPINE_TEST_QEMU_AARCH64="${ALPINE_TEST_QEMU_AARCH64}")
endif()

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
    foreach(abi_name IN ITEMS structs variadic cpu_has vectors halves quads wide_vectors)
      # Half and f128 arithmetic call the float runtime, which an archive carries along.
      set(abi_emit obj)
      if(abi_name MATCHES "^(halves|quads|wide_vectors)$")
        set(abi_emit lib)
      endif()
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
                         -DEMIT=${abi_emit}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/abi/c_abi.cmake)
      endforeach()
    endforeach()
    # Integers wider than 128 bits against _BitInt(N), with a C compiler that has it (GCC 14
    # or later, or Clang).
    alpine_find_bitint_cc(bitint_cc ${ALPINE_TEST_CC} gcc-14 gcc-15 clang)
    if(bitint_cc)
      foreach(level IN ITEMS O0 O1 O2)
        add_test(NAME abi/bitints_${level}
                 COMMAND ${CMAKE_COMMAND}
                         -DALPINE=$<TARGET_FILE:alpine_cli>
                         -DCC=${bitint_cc}
                         -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/abi/bitints.hil
                         -DDRIVER=${CMAKE_CURRENT_SOURCE_DIR}/abi/bitints_main.c
                         -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/abi_bitints_${level}
                         -DOPT=-${level}
                         -DEMIT=lib
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/abi/c_abi.cmake)
      endforeach()
    endif()
    # 256-bit vectors in ymm registers, when this machine can run AVX2 code.
    if(EXISTS /proc/cpuinfo)
      file(READ /proc/cpuinfo cpu_info)
      if(cpu_info MATCHES " avx2 " AND cpu_info MATCHES " f16c ")
        foreach(level IN ITEMS O0 O2)
          add_test(NAME abi/wide_vectors_avx2_${level}
                   COMMAND ${CMAKE_COMMAND}
                           -DALPINE=$<TARGET_FILE:alpine_cli>
                           -DCC=${ALPINE_TEST_CC}
                           "-DCC_ARGS=-mavx2;-mf16c;-Wno-psabi"
                           -DMARCH=x86-64-v3
                           -DEMIT=lib
                           -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/abi/wide_vectors.hil
                           -DDRIVER=${CMAKE_CURRENT_SOURCE_DIR}/abi/wide_vectors_main.c
                           -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/abi_wide_vectors_avx2_${level}
                           -DOPT=-${level}
                           -P ${CMAKE_CURRENT_SOURCE_DIR}/abi/c_abi.cmake)
        endforeach()
      endif()
    endif()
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

# AArch64 Linux: the same end-to-end and C ABI tests, built with --target=aarch64-linux and run
# natively on AArch64 Linux hosts, or elsewhere under qemu-aarch64 against a cross C compiler.
if(TARGET alpine_cli AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(aarch64_runner "")
  set(aarch64_can_run OFF)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(aarch64_can_run ON)
    find_program(ALPINE_TEST_AARCH64_CC NAMES cc gcc clang)
  elseif(ALPINE_TEST_QEMU_AARCH64)
    set(aarch64_can_run ON)
    set(aarch64_runner "${ALPINE_TEST_QEMU_AARCH64}")
    find_program(ALPINE_TEST_AARCH64_CC
                 NAMES aarch64-linux-gnu-gcc aarch64-linux-gnu-gcc-14 aarch64-linux-gnu-gcc-13
                       aarch64-linux-gnu-gcc-12)
  endif()
  if(aarch64_can_run)
    foreach(variant IN ITEMS hil optimized small)
      set(extra_args "--target=aarch64-linux")
      if(variant STREQUAL "optimized")
        list(APPEND extra_args "-O2")
      elseif(variant STREQUAL "small")
        list(APPEND extra_args "-Oz")
      endif()
      add_test(NAME cli/hello_aarch64_${variant}
               COMMAND ${CMAKE_COMMAND}
                       -DALPINE=$<TARGET_FILE:alpine_cli>
                       -DINPUT=${PROJECT_SOURCE_DIR}/examples/hello.hil
                       -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/hello_aarch64_${variant}
                       "-DEXPECTED_OUTPUT=Hello, world!\n"
                       "-DEXTRA_ARGS=${extra_args}"
                       -DRUNNER=${aarch64_runner}
                       -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/build_and_run.cmake)
    endforeach()
    # Dynamic executables and shared libraries need the AArch64 dynamic linker: the system's
    # on an AArch64 host, or a cross-compilation sysroot's under qemu.
    set(aarch64_sysroot "")
    if(aarch64_runner AND EXISTS /usr/aarch64-linux-gnu/lib/ld-linux-aarch64.so.1)
      set(aarch64_sysroot /usr/aarch64-linux-gnu)
    endif()
    if(ALPINE_TEST_AARCH64_CC AND (aarch64_sysroot OR (NOT aarch64_runner AND
                                                         EXISTS /lib/ld-linux-aarch64.so.1)))
      add_test(NAME cli/shared_library_aarch64
               COMMAND ${CMAKE_COMMAND}
                       -DALPINE=$<TARGET_FILE:alpine_cli>
                       -DCC=${ALPINE_TEST_AARCH64_CC}
                       -DTARGET=aarch64-linux
                       -DRUNNER=${aarch64_runner}
                       -DSYSROOT=${aarch64_sysroot}
                       -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/cli/shared
                       -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/shared_library_aarch64
                       -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/shared_library.cmake)
    endif()
    if(ALPINE_TEST_AARCH64_CC)
      # Static, so that qemu needs no AArch64 dynamic loader.
      alpine_find_bitint_cc(aarch64_bitint_cc ${ALPINE_TEST_AARCH64_CC} aarch64-linux-gnu-gcc-14
                            aarch64-linux-gnu-gcc-15)
      set(aarch64_abi_names structs variadic halves vectors quads wide_vectors)
      if(aarch64_bitint_cc)
        list(APPEND aarch64_abi_names bitints)
      endif()
      foreach(abi_name IN LISTS aarch64_abi_names)
        set(abi_cc ${ALPINE_TEST_AARCH64_CC})
        if(abi_name STREQUAL "bitints")
          set(abi_cc ${aarch64_bitint_cc})
        endif()
        # f128 arithmetic calls the float runtime, which an archive carries along.
        set(abi_emit obj)
        if(abi_name MATCHES "^(quads|wide_vectors|bitints)$")
          set(abi_emit lib)
        endif()
        foreach(level IN ITEMS O0 O1 O2)
          set(opt_flag -${level})
          if(level STREQUAL "O0")
            set(opt_flag "")
          endif()
          add_test(NAME abi/aarch64_${abi_name}_${level}
                   COMMAND ${CMAKE_COMMAND}
                           -DALPINE=$<TARGET_FILE:alpine_cli>
                           -DCC=${abi_cc}
                           -DCC_ARGS=-static
                           -DTARGET=aarch64-linux
                           -DRUNNER=${aarch64_runner}
                           -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/abi/${abi_name}.hil
                           -DDRIVER=${CMAKE_CURRENT_SOURCE_DIR}/abi/${abi_name}_main.c
                           -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/abi_aarch64_${abi_name}_${level}
                           -DOPT=${opt_flag}
                           -DEMIT=${abi_emit}
                           -P ${CMAKE_CURRENT_SOURCE_DIR}/abi/c_abi.cmake)
        endforeach()
      endforeach()
    endif()
  endif()
endif()

# The C++ API examples of docs/api.md: built on every platform, so the guide's code keeps
# compiling, and run. The executables two of them write run on Linux x86-64 hosts.
foreach(example IN ITEMS compile_hil build_hil build_lil custom_pass)
  add_executable(api_${example} ${PROJECT_SOURCE_DIR}/examples/api/${example}.cpp)
  target_link_libraries(api_${example} PRIVATE alpine alpine_options)
endforeach()
add_test(NAME api/build_hil COMMAND api_build_hil)
add_test(NAME api/custom_pass COMMAND api_custom_pass)
set(api_run OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  set(api_run ON)
endif()
add_test(NAME api/compile_hil
         COMMAND ${CMAKE_COMMAND}
                 -DEXAMPLE=$<TARGET_FILE:api_compile_hil>
                 -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/api_compile_hil_out
                 -DRUN=${api_run}
                 "-DEXPECTED_OUTPUT=Hello from the Alpine API!\n"
                 -DEXPECTED_EXIT=129
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/api_example.cmake)
add_test(NAME api/compile_hil_aarch64
         COMMAND ${CMAKE_COMMAND}
                 -DEXAMPLE=$<TARGET_FILE:api_compile_hil>
                 -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/api_compile_hil_aarch64_out
                 -DEXTRA_ARGS=aarch64-linux
                 -DRUN=OFF
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/api_example.cmake)
add_test(NAME api/build_lil
         COMMAND ${CMAKE_COMMAND}
                 -DEXAMPLE=$<TARGET_FILE:api_build_lil>
                 -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/api_build_lil_out
                 -DRUN=${api_run}
                 "-DEXPECTED_OUTPUT=hello!\n"
                 -DEXPECTED_EXIT=120
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/api_example.cmake)
