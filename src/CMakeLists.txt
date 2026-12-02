include(CMakePackageConfigHelpers)

set(runtime_install_dir "${CMAKE_INSTALL_LIBDIR}/stream-pipeline")
set(package_install_dir "${CMAKE_INSTALL_LIBDIR}/cmake/StreamPipeline")

# All modules use the same implementation for the ABI's opaque value handles.
add_library(sp_values SHARED native_value.cpp value.cpp json_value.cpp)
target_include_directories(sp_values PUBLIC
	"$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
	"$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(sp_values PRIVATE yyjson)
set_target_properties(sp_values PROPERTIES SOVERSION 2 EXPORT_NAME values)

add_library(stream_json_static STATIC json_plugin.cpp)
target_link_libraries(stream_json_static PRIVATE sp_values yyjson)
add_library(stream_json MODULE json_plugin.cpp)
target_compile_definitions(stream_json PRIVATE SP_SHARED_MODULE)
target_link_libraries(stream_json PRIVATE sp_values yyjson)
target_link_options(stream_json PRIVATE "LINKER:--exclude-libs,ALL")
set_target_properties(stream_json PROPERTIES
	PREFIX "" CXX_VISIBILITY_PRESET hidden INSTALL_RPATH "$ORIGIN"
)

add_library(sp_files STATIC file.cpp)
target_include_directories(sp_files PRIVATE "${PROJECT_SOURCE_DIR}/include")
add_library(sp_runner STATIC config_value.cpp graph.cpp project.cpp record.cpp
	registry.cpp builtin.cpp io.cpp xml.cpp vmf.cpp)
target_link_libraries(sp_runner PUBLIC sp_values yyjson PRIVATE
	sp_files stream_json_static tak_gateway cot::cot vmf::schema_json
	LibXml2::LibXml2 "${CMAKE_DL_LIBS}"
)
target_include_directories(sp_runner PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

add_library(stream_pipeline_runtime SHARED runtime.cpp)
add_library(StreamPipeline::runtime ALIAS stream_pipeline_runtime)
target_link_libraries(stream_pipeline_runtime PUBLIC sp_values PRIVATE sp_runner)
target_link_options(stream_pipeline_runtime PRIVATE
	"LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/runtime.map")
set_target_properties(stream_pipeline_runtime PROPERTIES
	OUTPUT_NAME stream_pipeline VERSION "${PROJECT_VERSION}" SOVERSION 1
	EXPORT_NAME runtime INSTALL_RPATH "$ORIGIN"
	LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime.map")

if(SP_BUILD_CLI)
	add_executable(stream-pipeline main.cpp)
	target_compile_definitions(stream-pipeline PRIVATE
		SP_BUILD_WEB=$<BOOL:${SP_BUILD_WEB}>)
	target_link_libraries(stream-pipeline PRIVATE
		StreamPipeline::runtime sp_files yyjson)
	file(RELATIVE_PATH runtime_from_bin "${CMAKE_INSTALL_FULL_BINDIR}"
		"${CMAKE_INSTALL_FULL_LIBDIR}/stream-pipeline")
	set_target_properties(stream-pipeline PROPERTIES
		INSTALL_RPATH "$ORIGIN/${runtime_from_bin}")
	install(TARGETS stream-pipeline RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()

if(SP_BUILD_WEB)
	find_package(Threads REQUIRED)
	foreach(asset html css js)
		set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
			"${CMAKE_CURRENT_SOURCE_DIR}/web/editor.${asset}")
		file(READ "${CMAKE_CURRENT_SOURCE_DIR}/web/editor.${asset}" CONTENT)
		file(CONFIGURE OUTPUT "editor_${asset}.h"
			CONTENT "R\"SP_EDITOR(${CONTENT})SP_EDITOR\"\n" @ONLY)
	endforeach()
	target_sources(stream-pipeline PRIVATE web.cpp)
	target_include_directories(stream-pipeline PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
	target_link_libraries(stream-pipeline PRIVATE civetweb-c-library Threads::Threads)
endif()

install(TARGETS stream_json LIBRARY DESTINATION "${runtime_install_dir}")
install(TARGETS stream_pipeline_runtime sp_values EXPORT StreamPipelineTargets
	LIBRARY DESTINATION "${runtime_install_dir}")
install(EXPORT StreamPipelineTargets NAMESPACE StreamPipeline::
	DESTINATION "${package_install_dir}")
configure_package_config_file(
	"${PROJECT_SOURCE_DIR}/cmake/StreamPipelineConfig.cmake.in"
	"${CMAKE_CURRENT_BINARY_DIR}/StreamPipelineConfig.cmake"
	INSTALL_DESTINATION "${package_install_dir}")
write_basic_package_version_file(
	"${CMAKE_CURRENT_BINARY_DIR}/StreamPipelineConfigVersion.cmake"
	VERSION "${PROJECT_VERSION}" COMPATIBILITY SameMinorVersion)
install(FILES
	"${CMAKE_CURRENT_BINARY_DIR}/StreamPipelineConfig.cmake"
	"${CMAKE_CURRENT_BINARY_DIR}/StreamPipelineConfigVersion.cmake"
	DESTINATION "${package_install_dir}")

install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/stream_pipeline"
	DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
