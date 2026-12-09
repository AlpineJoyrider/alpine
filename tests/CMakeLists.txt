add_library(alpine_test_framework STATIC
  framework/filecheck.cpp
  framework/test_main.cpp)
target_link_libraries(alpine_test_framework PUBLIC alpine PRIVATE alpine_options)

add_executable(alpine_unit_tests
  unit/apint_test.cpp
  unit/arena_test.cpp
  unit/data_layout_test.cpp
  unit/filecheck_test.cpp
  unit/float_format_test.cpp
  unit/interpreter_test.cpp
  unit/lil_builder_test.cpp
  unit/triple_test.cpp)
target_link_libraries(alpine_unit_tests PRIVATE alpine_test_framework alpine_options)
add_test(NAME unit COMMAND alpine_unit_tests)

add_executable(lil_test runner/lil_test.cpp framework/filecheck.cpp)
target_link_libraries(lil_test PRIVATE alpine alpine_options)

file(GLOB lil_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lil/*.lil")
foreach(lil_file IN LISTS lil_files)
  get_filename_component(test_name "${lil_file}" NAME_WE)
  add_test(NAME lil/${test_name} COMMAND lil_test "${lil_file}")
endforeach()
