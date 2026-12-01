find_package(Threads REQUIRED)

# All modules use the same implementation for the ABI's opaque value handles.
add_library(sp_values SHARED native_value.cpp value.cpp json_value.cpp)
target_include_directories(sp_values PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(sp_values PUBLIC yyjson)
set_target_properties(sp_values PROPERTIES SOVERSION 2)

add_library(stream_json_static STATIC json_plugin.cpp)
target_link_libraries(stream_json_static PRIVATE sp_values)
add_library(stream_json MODULE json_plugin.cpp)
target_compile_definitions(stream_json PRIVATE SP_SHARED_MODULE)
target_link_libraries(stream_json PRIVATE sp_values)
target_link_options(stream_json PRIVATE "LINKER:--exclude-libs,ALL")
set_target_properties(stream_json PROPERTIES
	PREFIX "" CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
)

add_library(sp_runner STATIC config_value.cpp graph.cpp project.cpp record.cpp
	registry.cpp builtin.cpp io.cpp xml.cpp vmf.cpp)
target_link_libraries(sp_runner PUBLIC sp_values PRIVATE
	stream_json_static tak_gateway cot::cot vmf::schema_json
	LibXml2::LibXml2 "${CMAKE_DL_LIBS}"
)
target_include_directories(sp_runner PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

foreach(asset html css js)
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
		"${CMAKE_CURRENT_SOURCE_DIR}/web/editor.${asset}")
	file(READ "${CMAKE_CURRENT_SOURCE_DIR}/web/editor.${asset}" CONTENT)
	file(CONFIGURE OUTPUT "editor_${asset}.h"
		CONTENT "R\"SP_EDITOR(${CONTENT})SP_EDITOR\"\n" @ONLY)
endforeach()

add_executable(stream-pipeline main.cpp web.cpp)
target_include_directories(stream-pipeline PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(stream-pipeline PRIVATE
	sp_runner civetweb-c-library Threads::Threads
)
set_target_properties(stream-pipeline PROPERTIES
	INSTALL_RPATH "$ORIGIN/../lib/stream-pipeline")

install(TARGETS stream-pipeline stream_json sp_values
	RUNTIME DESTINATION bin LIBRARY DESTINATION lib/stream-pipeline)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/stream_pipeline"
	DESTINATION include)
