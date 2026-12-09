find_package(Threads REQUIRED)

add_library(sp_lattice_frame STATIC event_frame.cpp)
target_include_directories(sp_lattice_frame PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(sp_lattice_frame PRIVATE sp_plugin_support)

function(add_lattice_module module directory)
	add_library(${module} MODULE lattice_events.cpp entity_event.cpp)
	target_link_libraries(${module} PRIVATE sp_plugin_support
		stream_json_values sp_lattice_proto Threads::Threads)
	target_link_options(${module} PRIVATE "LINKER:--exclude-libs,ALL")
	set_target_properties(${module} PROPERTIES
		PREFIX "" CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
		LIBRARY_OUTPUT_DIRECTORY "${directory}")
endfunction()

function(add_lattice_helper module subscriber directory)
	add_executable(${subscriber} subscriber.cpp)
	target_include_directories(${subscriber} PRIVATE
		"${PROJECT_SOURCE_DIR}/include")
	target_link_libraries(${subscriber} PRIVATE sp_lattice_proto Threads::Threads)
	set_target_properties(${subscriber} PROPERTIES
		OUTPUT_NAME "stream-lattice-subscriber"
		RUNTIME_OUTPUT_DIRECTORY "${directory}")

	add_lattice_module(${module} "${directory}")
	target_link_libraries(${module} PRIVATE sp_lattice_frame "${CMAKE_DL_LIBS}")
	add_dependencies(${module} ${subscriber})
endfunction()

function(add_lattice_async module directory)
	add_lattice_module(${module} "${directory}")
	target_sources(${module} PRIVATE async_source.cpp)
	target_compile_definitions(${module} PRIVATE SP_LATTICE_ASYNC)
endfunction()

add_lattice_helper(stream_lattice_events stream_lattice_subscriber
	"${PROJECT_BINARY_DIR}/src")
install(TARGETS stream_lattice_events stream_lattice_subscriber
	LIBRARY DESTINATION "${runtime_install_dir}"
	RUNTIME DESTINATION "${runtime_install_dir}")

if(BUILD_TESTING AND BUILD_ACCEPTANCE_TESTS)
	add_lattice_helper(stream_lattice_events_fixture
		stream_lattice_subscriber_fixture "${PROJECT_BINARY_DIR}/src/lattice-fixture")
	target_compile_definitions(stream_lattice_subscriber_fixture PRIVATE
		SP_LATTICE_TEST_TRANSPORT)
	add_lattice_async(stream_lattice_events_async_fixture
		"${PROJECT_BINARY_DIR}/src/lattice-fixture")
	set_target_properties(stream_lattice_events_async_fixture PROPERTIES
		EXCLUDE_FROM_ALL TRUE)
	target_compile_definitions(stream_lattice_events_async_fixture PRIVATE
		SP_LATTICE_TEST_TRANSPORT)
endif()
