# Keep the JSON value implementation in sp_values for older shared modules.
add_library(stream_json_values INTERFACE)
target_include_directories(stream_json_values INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stream_json_values INTERFACE sp_values yyjson)

add_library(stream_json_static STATIC json_plugin.cpp)
target_link_libraries(stream_json_static PRIVATE
	sp_plugin_support stream_json_values)
add_library(stream_json MODULE json_plugin.cpp)
target_compile_definitions(stream_json PRIVATE SP_SHARED_MODULE)
target_link_libraries(stream_json PRIVATE sp_plugin_support stream_json_values)
target_link_options(stream_json PRIVATE "LINKER:--exclude-libs,ALL")
set_target_properties(stream_json PROPERTIES
	PREFIX "" CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
	LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/src"
)
install(TARGETS stream_json LIBRARY DESTINATION "${runtime_install_dir}")
