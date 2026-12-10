/* gRPC's pinned SDK references these optional thread-local initializers as
 * undefined weak symbols. Supply local no-ops so a host's unrelated gRPC
 * cannot interpose them. The build verifies that the SDK does not define any
 * initializer before linking this provider.
 */
__attribute__((visibility("hidden")))
void lattice_optional_cord_tls(void)
	__asm__("_ZTHN4absl12lts_2025051213cord_internal17cordz_next_sampleE");
__attribute__((visibility("hidden")))
void lattice_optional_exec_ctx_tls(void)
	__asm__("_ZTHN9grpc_core7ExecCtx9exec_ctx_E");
__attribute__((visibility("hidden")))
void lattice_optional_activity_tls(void)
	__asm__("_ZTHN9grpc_core8Activity19g_current_activity_E");

void lattice_optional_cord_tls(void) {}
void lattice_optional_exec_ctx_tls(void) {}
void lattice_optional_activity_tls(void) {}
