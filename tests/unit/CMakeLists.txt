add_executable(unit_tests main.cpp pipeline.cpp project.cpp c_header.c)
target_link_libraries(unit_tests PRIVATE GTest::gtest sp_runner)
add_dependencies(unit_tests stream_json)
target_compile_definitions(unit_tests PRIVATE
	JSON_MODULE="$<TARGET_FILE:stream_json>")

include(register.cmake)
