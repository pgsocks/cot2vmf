cmake_minimum_required(VERSION 3.24)
project(stream_pipeline_installed_consumer LANGUAGES C)

find_package(StreamPipeline CONFIG REQUIRED)
if(NOT STREAM_PIPELINE_JSON_MODULE)
	message(FATAL_ERROR
		"Set STREAM_PIPELINE_JSON_MODULE to the installed JSON module")
endif()

add_executable(installed_consumer consumer.c)
set_target_properties(installed_consumer PROPERTIES
	C_STANDARD 11
	C_STANDARD_REQUIRED ON
	C_EXTENSIONS OFF
)
target_link_libraries(installed_consumer PRIVATE StreamPipeline::runtime)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
	target_compile_options(installed_consumer PRIVATE
		-Wall -Wextra -Werror -pedantic)
endif()

enable_testing()
if(STREAM_PIPELINE_LEGACY_MODULE)
	add_test(NAME installed_runtime COMMAND installed_consumer
		"${STREAM_PIPELINE_JSON_MODULE}" "${STREAM_PIPELINE_LEGACY_MODULE}")
else()
	add_test(NAME installed_runtime COMMAND installed_consumer
		"${STREAM_PIPELINE_JSON_MODULE}")
endif()
get_filename_component(module_directory
	"${STREAM_PIPELINE_JSON_MODULE}" DIRECTORY)
add_test(NAME installed_transport_modules COMMAND installed_consumer
	--transport-modules
	"${module_directory}/stream_xml${CMAKE_SHARED_LIBRARY_SUFFIX}"
	"${module_directory}/stream_tak${CMAKE_SHARED_MODULE_SUFFIX}")
add_test(NAME installed_vmf_module COMMAND installed_consumer --vmf-module
	"${module_directory}/stream_vmf${CMAKE_SHARED_MODULE_SUFFIX}")
