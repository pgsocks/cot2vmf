find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_executable(encode_fixture_cot encode_cot.cpp)
target_link_libraries(encode_fixture_cot PRIVATE
	"$<LINK_GROUP:RESCAN,cot::cot,expat>")

add_executable(runtime_fixture ../install/consumer.c)
target_link_libraries(runtime_fixture PRIVATE StreamPipeline::runtime)

add_executable(lattice_fixture_server lattice_server.cpp)
target_link_libraries(lattice_fixture_server PRIVATE sp_lattice_proto)

# The upstream cucumber-cpp library supplies the native wire-server main.
add_executable(acceptance_steps steps.cpp)
target_link_libraries(acceptance_steps PRIVATE cucumber-cpp GTest::gtest)
add_dependencies(acceptance_steps
	stream-pipeline stream_json encode_fixture_cot runtime_fixture
	stream_lattice_events_fixture lattice_fixture_server)
target_compile_definitions(acceptance_steps PRIVATE
	PYTHON="${Python3_EXECUTABLE}"
	PROBE="${CMAKE_CURRENT_SOURCE_DIR}/probe.py"
	RUNNER="$<TARGET_FILE:stream-pipeline>"
	JSON_MODULE="$<TARGET_FILE:stream_json>"
	LATTICE_EVENTS_MODULE="$<TARGET_FILE:stream_lattice_events_fixture>"
	LATTICE_SERVER="$<TARGET_FILE:lattice_fixture_server>"
	COT_ENCODE="$<TARGET_FILE:encode_fixture_cot>"
	RUNTIME_CONSUMER="$<TARGET_FILE:runtime_fixture>"
)

add_test(NAME acceptance
	COMMAND "${RUBY_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/run.rb"
		$<TARGET_FILE:acceptance_steps>
)
set_tests_properties(acceptance PROPERTIES
	LABELS acceptance
	TIMEOUT 120
	WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
