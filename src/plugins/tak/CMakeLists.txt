add_library(stream_tak_static STATIC tak.cpp)
target_include_directories(stream_tak_static INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stream_tak_static PRIVATE sp_plugin_support
	stream_io_static stream_xml_static tak_gateway)
