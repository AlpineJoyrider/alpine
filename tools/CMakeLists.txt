add_executable(alpine_cli alpine/main.cpp)
set_target_properties(alpine_cli PROPERTIES OUTPUT_NAME alpine)
target_link_libraries(alpine_cli PRIVATE alpine alpine_options)
