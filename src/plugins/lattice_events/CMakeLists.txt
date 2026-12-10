find_package(Threads REQUIRED)

add_library(sp_lattice_frame STATIC event_frame.cpp)
target_include_directories(sp_lattice_frame PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(sp_lattice_frame PRIVATE sp_plugin_support)

function(add_lattice_module module directory)
	add_library(${module} MODULE lattice_events.cpp)
	target_link_libraries(${module} PRIVATE sp_plugin_support
		stream_json_values Threads::Threads)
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
	target_sources(${module} PRIVATE field_event.cpp)
	target_link_libraries(${module} PRIVATE sp_lattice_proto sp_lattice_frame
		"${CMAKE_DL_LIBS}")
	add_dependencies(${module} ${subscriber})
endfunction()

function(add_lattice_async module provider directory)
	add_library(${provider} SHARED async_source.cpp field_event.cpp
		provider_tls.c)
	target_link_libraries(${provider} PRIVATE sp_plugin_support
		sp_lattice_proto Threads::Threads)
	# The pinned SDK leaves these TLS initializers weak and undefined.
	# Bind them to local no-ops so they cannot resolve to another host SDK.
	# Fail the link if a dependency starts defining any of them.
	add_custom_command(TARGET ${provider} PRE_LINK
		COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
			"-DGRPC_DIR=$<TARGET_FILE_DIR:grpc>"
			"-DPROTO_ARCHIVE=$<TARGET_FILE:sp_lattice_proto>"
			-P "${CMAKE_CURRENT_SOURCE_DIR}/check_provider_tls.cmake"
		VERBATIM)
	target_link_options(${provider} PRIVATE "LINKER:-z,nodelete"
		"LINKER:--exclude-libs,ALL" "LINKER:-Bsymbolic"
		"LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/provider.map")
	set_target_properties(${provider} PROPERTIES
		CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
		LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/provider.map;${CMAKE_CURRENT_SOURCE_DIR}/check_provider_tls.cmake"
		LIBRARY_OUTPUT_DIRECTORY "${directory}")

	add_lattice_module(${module} "${directory}")
	target_compile_definitions(${module} PRIVATE SP_LATTICE_ASYNC)
	target_link_libraries(${module} PRIVATE ${provider})
endfunction()

add_lattice_async(stream_lattice_events stream_lattice_provider
	"${PROJECT_BINARY_DIR}/src")
install(TARGETS stream_lattice_events stream_lattice_provider
	LIBRARY DESTINATION "${runtime_install_dir}")

if(BUILD_TESTING AND BUILD_ACCEPTANCE_TESTS)
	add_lattice_helper(stream_lattice_events_fixture
		stream_lattice_subscriber_fixture "${PROJECT_BINARY_DIR}/src/lattice-fixture")
	target_compile_definitions(stream_lattice_subscriber_fixture PRIVATE
		SP_LATTICE_TEST_TRANSPORT)
	add_lattice_async(stream_lattice_events_async_fixture
		stream_lattice_provider_fixture
		"${PROJECT_BINARY_DIR}/src/lattice-fixture")
	set_target_properties(stream_lattice_events_async_fixture PROPERTIES
		EXCLUDE_FROM_ALL TRUE)
	target_compile_definitions(stream_lattice_provider_fixture PRIVATE
		SP_LATTICE_TEST_TRANSPORT)

	add_lattice_async(stream_lattice_events_tick_fixture
		stream_lattice_tick_provider_fixture
		"${PROJECT_BINARY_DIR}/src/lattice-engine-fixture")
	set_target_properties(stream_lattice_events_tick_fixture
		stream_lattice_tick_provider_fixture PROPERTIES
		EXCLUDE_FROM_ALL TRUE)
	set(engine_fixture_dir "${PROJECT_SOURCE_DIR}/tests/acceptance")
	target_sources(stream_lattice_tick_provider_fixture PRIVATE
		"${engine_fixture_dir}/lattice_tick_engine.cpp")
	target_include_directories(stream_lattice_tick_provider_fixture PRIVATE
		"${engine_fixture_dir}"
		$<TARGET_PROPERTY:grpc,INCLUDE_DIRECTORIES>)
	target_compile_definitions(stream_lattice_tick_provider_fixture PRIVATE
		SP_LATTICE_TEST_TRANSPORT SP_LATTICE_TEST_EVENT_ENGINE)
endif()
