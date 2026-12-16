add_executable(unit_tests main.cpp pipeline.cpp project.cpp wire.cpp c_header.c
	lattice_events.cpp lattice_fields.cpp lattice_iterator.cpp
	producers.cpp memory.cpp planner.cpp
	../../src/plugins/lattice_events/message.cpp
	../../src/plugins/lattice_events/iterator.cpp)
target_link_libraries(unit_tests PRIVATE GTest::gtest sp_runner sp_files
	sp_lattice_frame sp_lattice_messages vmf::vmf)
foreach(module type_module conflict_module legacy_module)
	add_library(${module} MODULE type_module.c)
	target_link_libraries(${module} PRIVATE sp_values)
endforeach()
target_compile_definitions(conflict_module PRIVATE TEST_CONFLICTING_TYPE)
target_compile_definitions(legacy_module PRIVATE TEST_LEGACY_TYPE)
add_dependencies(unit_tests stream_json stream_xml stream_tak stream_vmf
	type_module conflict_module legacy_module stream_lattice_events)
target_compile_definitions(unit_tests PRIVATE
	JSON_MODULE="$<TARGET_FILE:stream_json>"
	XML_MODULE="$<TARGET_FILE:stream_xml>"
	TAK_MODULE="$<TARGET_FILE:stream_tak>"
	VMF_MODULE="$<TARGET_FILE:stream_vmf>"
	LATTICE_EVENTS_MODULE="$<TARGET_FILE:stream_lattice_events>"
	TYPE_MODULE="$<TARGET_FILE:type_module>"
	CONFLICT_MODULE="$<TARGET_FILE:conflict_module>"
	LEGACY_MODULE="$<TARGET_FILE:legacy_module>")

include(register.cmake)
