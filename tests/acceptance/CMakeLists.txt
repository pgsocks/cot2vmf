find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_executable(encode_fixture_cot encode_cot.cpp)
target_link_libraries(encode_fixture_cot PRIVATE
	"$<LINK_GROUP:RESCAN,cot::cot,expat>")

add_executable(runtime_fixture ../install/consumer.c)
target_link_libraries(runtime_fixture PRIVATE StreamPipeline::runtime)

add_executable(lattice_fixture_server lattice_server.cpp)
target_include_directories(lattice_fixture_server PRIVATE
	"${PROJECT_SOURCE_DIR}/include")
target_link_libraries(lattice_fixture_server PRIVATE sp_lattice_proto)

add_executable(lattice_lifecycle_fixture lattice_lifecycle.c
	lattice_host_grpc.cpp)
target_link_libraries(lattice_lifecycle_fixture PRIVATE StreamPipeline::runtime
	sp_lattice_proto "${CMAKE_DL_LIBS}")
set_target_properties(lattice_lifecycle_fixture PROPERTIES ENABLE_EXPORTS ON)

find_package(Threads REQUIRED)
add_executable(stream_lattice_benchmark EXCLUDE_FROM_ALL lattice_benchmark.cpp)
target_link_libraries(stream_lattice_benchmark PRIVATE StreamPipeline::runtime
	Threads::Threads)
add_dependencies(stream_lattice_benchmark lattice_fixture_server
	lattice_lifecycle_fixture stream_lattice_events_fixture
	stream_lattice_events_async_fixture)
add_custom_target(lattice_event_engine_experiment
	DEPENDS stream_lattice_benchmark stream_lattice_events_tick_fixture)

# The upstream cucumber-cpp library supplies the native wire-server main.
add_executable(acceptance_steps steps.cpp)
target_link_libraries(acceptance_steps PRIVATE cucumber-cpp GTest::gtest)
add_dependencies(acceptance_steps
	stream-pipeline stream_json encode_fixture_cot runtime_fixture
	stream_lattice_events_async_fixture lattice_fixture_server
	lattice_lifecycle_fixture)
target_compile_definitions(acceptance_steps PRIVATE
	PYTHON="${Python3_EXECUTABLE}"
	PROBE="${CMAKE_CURRENT_SOURCE_DIR}/probe.py"
	RUNNER="$<TARGET_FILE:stream-pipeline>"
	JSON_MODULE="$<TARGET_FILE:stream_json>"
	LATTICE_EVENTS_MODULE="$<TARGET_FILE:stream_lattice_events_async_fixture>"
	LATTICE_SERVER="$<TARGET_FILE:lattice_fixture_server>"
	LATTICE_LIFECYCLE="$<TARGET_FILE:lattice_lifecycle_fixture>"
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
