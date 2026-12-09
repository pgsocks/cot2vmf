#ifndef STREAM_PIPELINE_LATTICE_EVENT_FRAME_H
#define STREAM_PIPELINE_LATTICE_EVENT_FRAME_H

#include "protocol.h"
#include <stream_pipeline/plugin.h>

#define LATTICE_FRAME_READ_MAX_BYTES (64u * 1024u)

struct lattice_frame_reader {
	char *body;
	size_t body_capacity;
	uint8_t header[LATTICE_FRAME_HEADER_SIZE];
	size_t header_used;
	uint32_t size;
	size_t body_used;
	bool grow_body;
	size_t max_event_bytes;
};

/* Read a header and at most one body chunk into the caller's buffer. Keep
 * partial data on SP_IDLE. Clear the reader before reading the next frame
 * or after a failure. Clearing preserves the buffer for reuse.
 */
sp_status lattice_frame_read(
	int fd, lattice_frame_reader *frame, sp_diagnostic *diag);
void lattice_frame_clear(lattice_frame_reader *frame);

#endif
