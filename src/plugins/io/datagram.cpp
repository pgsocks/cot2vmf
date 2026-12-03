#include "datagram.h"
#include "plugin_support.h"

#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>

int sp_udp_socket()
{
	return socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
}

sp_status sp_udp_receive(int fd, uint8_t *bytes, size_t capacity, sp_span *data,
	sp_diagnostic *diag)
{
	ssize_t size = recv(fd, bytes, capacity, MSG_TRUNC);
	if (size < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return SP_IDLE;
		return sp_fail(diag, "UDP receive: %s", strerror(errno));
	}
	if (static_cast<size_t>(size) > capacity)
		return sp_fail(diag, "truncated datagram");
	*data = {bytes, static_cast<size_t>(size)};
	return SP_OK;
}
