add_library(sp_plugin_support INTERFACE)
target_include_directories(sp_plugin_support INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(sp_plugin_support INTERFACE sp_values yyjson)

target_include_directories(sp_values PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
