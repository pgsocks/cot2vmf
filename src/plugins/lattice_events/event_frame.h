#ifndef STREAM_PIPELINE_LATTICE_EVENT_FRAME_H
#define STREAM_PIPELINE_LATTICE_EVENT_FRAME_H

#include "protocol.h"
#include <stream_pipeline/plugin.h>

struct lattice_frame_reader {
	uint8_t header[LATTICE_FRAME_HEADER_SIZE];
	size_t header_used;
	char *body;
	uint32_t size;
	size_t body_used;
};

/* Read one frame in bounded steps. Keep partial data on SP_IDLE. The caller
 * clears the frame before reading the next message or after a failure.
 */
sp_status lattice_frame_read(
	int fd, lattice_frame_reader *frame, sp_diagnostic *diag);
void lattice_frame_clear(lattice_frame_reader *frame);

#endif
