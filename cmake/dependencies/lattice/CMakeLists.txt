include(CMakePackageConfigHelpers)

# Satisfy gRPC's package lookup with the c-ares target from Gateway.
get_target_property(cares_source c-ares::cares SOURCE_DIR)
get_directory_property(cares_version DIRECTORY "${cares_source}"
	DEFINITION PROJECT_VERSION)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/c-ares-config.cmake"
	"set(c-ares_VERSION ${cares_version})\n")
write_basic_package_version_file(
	"${CMAKE_CURRENT_BINARY_DIR}/c-ares-config-version.cmake"
	VERSION "${cares_version}" COMPATIBILITY SameMajorVersion)
set(c-ares_DIR "${CMAKE_CURRENT_BINARY_DIR}")

CPMAddPackage(NAME gRPC GITHUB_REPOSITORY grpc/grpc
	GIT_TAG v1.74.1 GIT_SHALLOW TRUE
	GIT_SUBMODULES third_party/abseil-cpp third_party/boringssl-with-bazel
		third_party/envoy-api third_party/googleapis third_party/protobuf
		third_party/protoc-gen-validate third_party/re2 third_party/xds
		third_party/zlib
	GIT_SUBMODULES_RECURSE FALSE EXCLUDE_FROM_ALL YES
	OPTIONS "BUILD_SHARED_LIBS OFF" "BUILD_TESTING OFF"
		"RE2_BUILD_TESTING OFF" "ZLIB_BUILD_EXAMPLES OFF"
		"gRPC_CARES_PROVIDER package" "gRPC_DOWNLOAD_ARCHIVES OFF"
		"gRPC_INSTALL OFF" "gRPC_USE_SYSTEMD OFF"
		"gRPC_BUILD_GRPC_CSHARP_PLUGIN OFF"
		"gRPC_BUILD_GRPC_NODE_PLUGIN OFF"
		"gRPC_BUILD_GRPC_OBJECTIVE_C_PLUGIN OFF"
		"gRPC_BUILD_GRPC_PHP_PLUGIN OFF"
		"gRPC_BUILD_GRPC_PYTHON_PLUGIN OFF"
		"gRPC_BUILD_GRPC_RUBY_PLUGIN OFF" "protobuf_INSTALL OFF")

set(schema_revision 39b4c85ede3542faabe55e4b65f92376)
set(schema_registry "https://buf.build/anduril/lattice-sdk")
set(schema_hash
	514a09419702187cd3c94e8e1c3b299a9bd6c2d44351b72438ecd6db5f6589a0)
CPMAddPackage(NAME LatticeSchema DOWNLOAD_ONLY YES
	URL "${schema_registry}/archive/${schema_revision}.zip?imports=true"
	URL_HASH "SHA256=${schema_hash}" DOWNLOAD_NAME lattice-sdk.zip)

set(service anduril/entitymanager/v1/entity_manager_api.pub)
set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated/${schema_revision}")
set(protobuf_imports "${gRPC_SOURCE_DIR}/third_party/protobuf/src")
file(GLOB_RECURSE proto_files RELATIVE "${LatticeSchema_SOURCE_DIR}"
	CONFIGURE_DEPENDS "${LatticeSchema_SOURCE_DIR}/anduril/*.proto")
# The Task Manager service is outside this revision's import closure.
list(FILTER proto_files EXCLUDE REGEX "^anduril/taskmanager/")
set(proto_dependencies ${proto_files})
list(TRANSFORM proto_dependencies PREPEND "${LatticeSchema_SOURCE_DIR}/")
set(message_sources ${proto_files})
list(TRANSFORM message_sources REPLACE "\\.proto$" ".pb.cc")
list(TRANSFORM message_sources PREPEND "${generated}/")
set(message_headers ${message_sources})
list(TRANSFORM message_headers REPLACE "\\.cc$" ".h")
set(service_source "${generated}/${service}.grpc.pb.cc")
set(service_header "${generated}/${service}.grpc.pb.h")

add_custom_command(OUTPUT ${message_sources} ${message_headers}
		"${service_source}" "${service_header}"
	COMMAND "${CMAKE_COMMAND}" -E make_directory "${generated}"
	COMMAND protobuf::protoc "-I${protobuf_imports}" -I.
		"--cpp_out=${generated}" ${proto_files}
	COMMAND protobuf::protoc "-I${protobuf_imports}" -I.
		"--grpc_out=${generated}"
		"--plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>"
		"${service}.proto"
	DEPENDS protobuf::protoc grpc_cpp_plugin ${proto_dependencies}
	WORKING_DIRECTORY "${LatticeSchema_SOURCE_DIR}"
	VERBATIM)

add_library(sp_lattice_messages STATIC ${message_sources})
target_include_directories(sp_lattice_messages SYSTEM PUBLIC "${generated}")
target_link_libraries(sp_lattice_messages PUBLIC protobuf::libprotobuf)

add_library(sp_lattice_proto STATIC "${service_source}")
target_link_libraries(sp_lattice_proto PUBLIC sp_lattice_messages grpc++)
