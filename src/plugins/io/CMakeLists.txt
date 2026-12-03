add_library(sp_files STATIC file.cpp)
target_include_directories(sp_files PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
	PRIVATE "${PROJECT_SOURCE_DIR}/include")

add_library(stream_io_static STATIC io.cpp datagram.cpp)
target_include_directories(stream_io_static INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stream_io_static PRIVATE sp_plugin_support sp_files)
