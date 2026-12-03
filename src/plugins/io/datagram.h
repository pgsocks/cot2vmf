#ifndef STREAM_PIPELINE_DATAGRAM_H
#define STREAM_PIPELINE_DATAGRAM_H

#include <stream_pipeline/plugin.h>

#define SP_UDP_PAYLOAD_LIMIT 65507u

int sp_udp_socket();

/* Borrow the received portion of bytes in data on success. */
sp_status sp_udp_receive(int fd, uint8_t *bytes, size_t capacity, sp_span *data,
	sp_diagnostic *diag);

#endif
