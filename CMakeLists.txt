cmake_minimum_required(VERSION 3.24)
project(stream_pipeline LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
	message(FATAL_ERROR "The stream-pipeline prototype requires Linux")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
option(BUILD_UNIT_TESTS "Build GoogleTest unit tests" ON)
option(BUILD_ACCEPTANCE_TESTS "Build Cucumber acceptance tests" OFF)
option(SP_BUILD_DEPENDENCIES_ONLY "Build runtime dependencies without the runner" OFF)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include(cmake/CPM.cmake)
add_subdirectory(cmake/dependencies/vmf EXCLUDE_FROM_ALL)
add_subdirectory(cmake/dependencies/gateway EXCLUDE_FROM_ALL)
add_subdirectory(cmake/dependencies/libxml2 EXCLUDE_FROM_ALL)

if(SP_BUILD_DEPENDENCIES_ONLY)
	add_custom_target(stream_pipeline_dependencies ALL)
	add_dependencies(stream_pipeline_dependencies
		vmf::schema_json tak_gateway cot::cot LibXml2::LibXml2
		yyjson civetweb-c-library)
	return()
endif()

add_subdirectory(src)

if(BUILD_TESTING AND (BUILD_UNIT_TESTS OR BUILD_ACCEPTANCE_TESTS))
	if(BUILD_ACCEPTANCE_TESTS)
		include(cmake/AcceptancePrerequisites.cmake)
	endif()
	add_subdirectory(cmake/dependencies EXCLUDE_FROM_ALL)
	add_subdirectory(tests)
endif()
