add_library(stream_vmf MODULE vmf.cpp header_card.cpp decode_cards.cpp
	codec_storage.cpp)
target_link_libraries(stream_vmf PRIVATE
	sp_plugin_support stream_json_values vmf::schema_json)
target_link_options(stream_vmf PRIVATE "LINKER:--exclude-libs,ALL")
set_target_properties(stream_vmf PROPERTIES
	PREFIX "" CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
	LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/src")
install(TARGETS stream_vmf LIBRARY DESTINATION "${runtime_install_dir}")
