#include "event_frame.h"
#include "plugin_support.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static sp_status read_part(int fd, void *data, size_t size, size_t *used,
	sp_diagnostic *diag)
{
	const size_t limit = 64u * 1024u;
	size_t left = size - *used;
	ssize_t received = recv(fd, static_cast<char *>(data) + *used,
		left < limit ? left : limit, MSG_DONTWAIT);
	if (received > 0) {
		*used += received;
		return *used == size ? SP_OK : SP_IDLE;
	}
	if (received == 0)
		return sp_fail(diag, "Lattice subscriber closed before end");
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
		return SP_IDLE;
	return sp_fail(diag, "could not read from Lattice subscriber");
}

static sp_status read_header(
	int fd, lattice_frame_reader *frame, sp_diagnostic *diag)
{
	sp_status status = read_part(fd, frame->header, sizeof(frame->header),
		&frame->header_used, diag);
	if (status != SP_OK)
		return status;

	uint32_t size;
	memcpy(&size, frame->header + 1, sizeof(size));
	frame->size = ntohl(size);
	bool valid = false;
	switch (frame->header[0]) {
	case LATTICE_EVENT_FRAME:
		valid = frame->size && frame->size <= SP_VALUE_MAX_BYTES;
		break;
	case LATTICE_END_FRAME:
		valid = frame->size == 0;
		break;
	case LATTICE_ERROR_FRAME:
		valid = frame->size && frame->size <= LATTICE_ERROR_MAX_BYTES;
		break;
	}
	if (!valid)
		return sp_fail(diag, "invalid Lattice subscriber frame");
	if (frame->size) {
		frame->body = static_cast<char *>(malloc(frame->size));
		if (!frame->body)
			return sp_fail(diag, "could not allocate frame body");
	}
	return SP_OK;
}

sp_status lattice_frame_read(
	int fd, lattice_frame_reader *frame, sp_diagnostic *diag)
{
	if (frame->header_used < sizeof(frame->header)) {
		sp_status status = read_header(fd, frame, diag);
		if (status != SP_OK)
			return status;
	}
	if (frame->body_used < frame->size)
		return read_part(fd, frame->body, frame->size,
			&frame->body_used, diag);
	return SP_OK;
}

void lattice_frame_clear(lattice_frame_reader *frame)
{
	free(frame->body);
	*frame = {};
}
