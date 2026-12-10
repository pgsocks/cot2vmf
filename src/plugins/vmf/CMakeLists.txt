add_library(stream_vmf_static STATIC vmf.cpp header_card.cpp decode_cards.cpp
	codec_storage.cpp)
target_include_directories(stream_vmf_static INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stream_vmf_static PRIVATE
	sp_plugin_support stream_json_values vmf::schema_json yyjson)
