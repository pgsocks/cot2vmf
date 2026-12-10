# Undefined weak TLS initializers must remain optional in the pinned SDK.
# Replacing a newly defined initializer with a no-op would skip its work.
set(symbols
	_ZTHN4absl12lts_2025051213cord_internal17cordz_next_sampleE
	_ZTHN9grpc_core7ExecCtx9exec_ctx_E
	_ZTHN9grpc_core8Activity19g_current_activity_E)
file(GLOB_RECURSE archives LIST_DIRECTORIES false "${GRPC_DIR}/*.a")
list(APPEND archives "${PROTO_ARCHIVE}" "${MESSAGES_ARCHIVE}")
find_program(grep_program grep REQUIRED)
set(patterns)
foreach(symbol IN LISTS symbols)
	list(APPEND patterns -e "${symbol}")
endforeach()
execute_process(
	COMMAND "${NM}" -A ${archives}
	COMMAND "${grep_program}" -F ${patterns}
	OUTPUT_VARIABLE matches
	ERROR_VARIABLE error
	RESULTS_VARIABLE results)
list(GET results 0 nm_result)
if(NOT nm_result EQUAL 0)
	message(FATAL_ERROR "Could not inspect gRPC SDK archives: ${error}")
endif()
string(REPLACE "\n" ";" lines "${matches}")
foreach(symbol IN LISTS symbols)
	foreach(line IN LISTS lines)
		if(line MATCHES "[ \t]([A-Za-z?])[ \t]+${symbol}$")
			if(NOT CMAKE_MATCH_1 STREQUAL "w")
				message(FATAL_ERROR
					"SDK TLS initializer is no longer weak undefined: ${line}")
			endif()
		endif()
	endforeach()
endforeach()
