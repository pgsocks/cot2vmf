#ifndef STREAM_PIPELINE_LATTICE_PROVIDER_H
#define STREAM_PIPELINE_LATTICE_PROVIDER_H

#include <stream_pipeline/plugin.h>

/* Private host-thread interface to the process-resident gRPC provider.
 * No callback or pointer owned by the unloadable module is retained.
 */
#ifdef __cplusplus
extern "C" {
#endif

#define LATTICE_PROVIDER_API __attribute__((visibility("default")))

struct lattice_async_source;

/* The fixed state is pool-backed. The gRPC and Protobuf objects manage
 * their internal storage.
 */
LATTICE_PROVIDER_API size_t lattice_async_state_size(void);
LATTICE_PROVIDER_API sp_status lattice_async_open(bool snapshot,
	bool all_components, const char *components, int max_message_bytes,
	struct lattice_async_source **out, sp_diagnostic *diag);
LATTICE_PROVIDER_API sp_status lattice_async_poll(
	struct lattice_async_source *source, sp_event_writer *writer,
	sp_diagnostic *diag);
/* Cancel requests termination without draining. Destroy drains the queue
 * and releases resources before returning.
 */
LATTICE_PROVIDER_API void lattice_async_cancel(
	struct lattice_async_source *source);
LATTICE_PROVIDER_API void lattice_async_destroy(
	struct lattice_async_source *source);
LATTICE_PROVIDER_API size_t lattice_field_event_size(void);
LATTICE_PROVIDER_API sp_status lattice_field_register(const sp_host_v5 *host);

#undef LATTICE_PROVIDER_API

#ifdef __cplusplus
}
#endif

#endif
