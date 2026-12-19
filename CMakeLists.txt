cmake_minimum_required(VERSION 3.25)

project(alpine VERSION 0.1.0 LANGUAGES CXX)

option(ALPINE_BUILD_TESTS "Build the Alpine test suite" ${PROJECT_IS_TOP_LEVEL})
option(ALPINE_BUILD_TOOLS "Build the alpine command-line tool" ${PROJECT_IS_TOP_LEVEL})
option(ALPINE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Shared compile settings: no exceptions, no RTTI, strict warnings.
add_library(alpine_options INTERFACE)
if(MSVC)
  target_compile_options(alpine_options INTERFACE /W4 /permissive- /utf-8 /GR- /EHs-c- /Zc:__cplusplus)
  target_compile_definitions(alpine_options INTERFACE _HAS_EXCEPTIONS=0 _CRT_SECURE_NO_WARNINGS)
  if(ALPINE_WARNINGS_AS_ERRORS)
    target_compile_options(alpine_options INTERFACE /WX)
  endif()
else()
  target_compile_options(alpine_options INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wcast-align -Woverloaded-virtual
    -Wimplicit-fallthrough -fno-exceptions -fno-rtti)
  if(ALPINE_WARNINGS_AS_ERRORS)
    target_compile_options(alpine_options INTERFACE -Werror)
  endif()
endif()

add_library(alpine
  src/support/apint.cpp
  src/support/arena.cpp
  src/support/common.cpp
  src/support/diagnostics.cpp
  src/support/float_format.cpp
  src/support/source.cpp
  src/target/triple.cpp
  src/lil/builder.cpp
  src/lil/data_layout.cpp
  src/lil/dominators.cpp
  src/lil/interpreter.cpp
  src/lil/ir.cpp
  src/lil/opcode.cpp
  src/lil/parser.cpp
  src/lil/printer.cpp
  src/lil/type.cpp
  src/lil/verifier.cpp
  src/aarch64/aarch64.cpp
  src/aarch64/encoder.cpp
  src/aarch64/isel.cpp
  src/aarch64/legalize.cpp
  src/aarch64/lowering.cpp
  src/aarch64/outliner.cpp
  src/aarch64/peephole.cpp
  src/mir/mir.cpp
  src/mir/regalloc.cpp
  src/x86/encoder.cpp
  src/x86/isel.cpp
  src/x86/lowering.cpp
  src/x86/legalize.cpp
  src/x86/outliner.cpp
  src/x86/peephole.cpp
  src/x86/regalloc.cpp
  src/x86/scheduler.cpp
  src/x86/x86.cpp
  src/obj/archive.cpp
  src/obj/elf.cpp
  src/link/linker.cpp
  src/opt/alias.cpp
  src/opt/clone_function.cpp
  src/opt/cse.cpp
  src/opt/dce.cpp
  src/opt/deadargelim.cpp
  src/opt/dse.cpp
  src/opt/edges.cpp
  src/opt/fold.cpp
  src/opt/globalopt.cpp
  src/opt/gvn.cpp
  src/opt/indvars.cpp
  src/opt/inline.cpp
  src/opt/instcombine.cpp
  src/opt/jump_threading.cpp
  src/opt/licm.cpp
  src/opt/loop_fusion.cpp
  src/opt/loop_rotate.cpp
  src/opt/loop_unroll.cpp
  src/opt/loop_unswitch.cpp
  src/opt/loop_vectorize.cpp
  src/opt/loop_utils.cpp
  src/opt/loops.cpp
  src/opt/lsr.cpp
  src/opt/mem2reg.cpp
  src/opt/memory_ssa.cpp
  src/opt/pass_manager.cpp
  src/opt/sccp.cpp
  src/opt/scev.cpp
  src/opt/simplify_cfg.cpp
  src/opt/slp_vectorize.cpp
  src/opt/partial_inline.cpp
  src/opt/specialize.cpp
  src/opt/sroa.cpp
  src/opt/tailcallelim.cpp
  src/codegen/codegen.cpp
  src/codegen/float_operations.cpp
  src/codegen/memory_checks.cpp
  src/codegen/memory_runtime.cpp
  src/codegen/scalarize.cpp
  src/codegen/wide_integers.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/generated/memory_runtime_text.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/generated/float_runtime_text.cpp
  src/hil/checker.cpp
  src/hil/lower.cpp
  src/hil/parser.cpp
  src/hil/printer.cpp
  src/hil/type.cpp
)
add_library(alpine::alpine ALIAS alpine)
# The memory runtime of safety=full is LIL source, compiled when an executable needs it.
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated/memory_runtime_text.cpp
  COMMAND ${CMAKE_COMMAND} -DINPUT=${PROJECT_SOURCE_DIR}/src/codegen/memory_runtime.lil
          -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/memory_runtime_text.cpp
          -DNAME=memory_runtime_text -P ${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake
  DEPENDS ${PROJECT_SOURCE_DIR}/src/codegen/memory_runtime.lil
          ${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake
  COMMENT "Embedding the memory runtime")
# So is the float runtime, for the operations no instruction does (frem, f128 arithmetic).
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated/float_runtime_text.cpp
  COMMAND ${CMAKE_COMMAND} -DINPUT=${PROJECT_SOURCE_DIR}/src/codegen/float_runtime.lil
          -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/float_runtime_text.cpp
          -DNAME=float_runtime_text -P ${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake
  DEPENDS ${PROJECT_SOURCE_DIR}/src/codegen/float_runtime.lil
          ${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake
  COMMENT "Embedding the float runtime")
target_include_directories(alpine PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(alpine PRIVATE alpine_options)
target_compile_features(alpine PUBLIC cxx_std_23)

if(ALPINE_BUILD_TOOLS)
  add_subdirectory(tools)
endif()

if(ALPINE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
