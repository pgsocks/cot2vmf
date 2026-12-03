add_library(stream_xml_static STATIC xml.cpp)
target_include_directories(stream_xml_static INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stream_xml_static PRIVATE
	sp_plugin_support cot::cot LibXml2::LibXml2)
