add_library(stream_xml SHARED xml.cpp)
target_include_directories(stream_xml INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stream_xml PRIVATE
	sp_plugin_support cot::cot LibXml2::LibXml2)
target_link_options(stream_xml PRIVATE "LINKER:--exclude-libs,ALL")
set_target_properties(stream_xml PROPERTIES
	PREFIX "" CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
	LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/src")
install(TARGETS stream_xml LIBRARY DESTINATION "${runtime_install_dir}")
