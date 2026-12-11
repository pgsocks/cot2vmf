add_library(stream_tak MODULE tak.cpp)
target_link_libraries(stream_tak PRIVATE sp_plugin_support
	stream_xml tak_gateway)
target_link_options(stream_tak PRIVATE "LINKER:--exclude-libs,ALL")
set_target_properties(stream_tak PROPERTIES
	PREFIX "" CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
	LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/src")
install(TARGETS stream_tak LIBRARY DESTINATION "${runtime_install_dir}")
