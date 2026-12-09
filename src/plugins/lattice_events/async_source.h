#ifndef STREAM_PIPELINE_LATTICE_ASYNC_SOURCE_H
#define STREAM_PIPELINE_LATTICE_ASYNC_SOURCE_H

#include <stream_pipeline/plugin.h>

struct lattice_async_source;

/* The fixed state is pool-backed. The gRPC and Protobuf objects manage
 * their internal storage.
 */
size_t lattice_async_state_size();
sp_status lattice_async_open(bool snapshot, bool all_components,
	const char *components, int max_message_bytes, lattice_async_source **out,
	sp_diagnostic *diag);
sp_status lattice_async_poll(lattice_async_source *source,
	sp_event_writer *writer, sp_diagnostic *diag);

/* Cancel requests termination without draining. Destroy drains the queue
 * and releases resources before returning.
 */
void lattice_async_cancel(lattice_async_source *source);
void lattice_async_destroy(lattice_async_source *source);

#endif
