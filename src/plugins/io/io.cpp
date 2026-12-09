#include "datagram.h"
#include "file.h"
#include "io_plugin.h"
#include "plugin_support.h"

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct endpoint {
	int fd;
	sockaddr_in address;
	ip_mreqn membership;
	char interface_name[IF_NAMESIZE];
	bool multicast;
};

struct file_state {
	char *path;
	char *contents;
	size_t size;
	sp_diagnostic error;
	bool delivered;
};

static sp_status file_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *path =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "path"));
	auto *file = static_cast<file_state *>(
		sp_allocate_zeroed(1, sizeof(file_state)));
	*state = file;
	if (file && path && *path)
		file->path = sp_copy_string(path);
	yyjson_doc_free(doc);
	return file && file->path ? SP_OK : sp_fail(diag, "invalid file path");
}

static void file_destroy(void *state)
{
	auto *file = static_cast<file_state *>(state);
	sp_deallocate(file->contents);
	sp_deallocate(file->path);
	sp_deallocate(file);
}

static sp_status file_open(void *state, sp_diagnostic *)
{
	auto *file = static_cast<file_state *>(state);
	file->contents =
		sp_read_pooled_file(file->path, &file->size, &file->error);
	/* A read failure belongs to the first event. */
	return SP_OK;
}

static sp_status file_read(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *file = static_cast<file_state *>(state);
	if (file->delivered)
		return SP_END;
	file->delivered = true;
	if (!file->contents) {
		if (diag)
			*diag = file->error;
		return SP_ERROR;
	}
	sp_value *value = sp_make_octets(file->contents, file->size);
	sp_deallocate(file->contents);
	file->contents = nullptr;
	if (!value)
		return sp_fail(diag, "could not publish file contents");
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status file_write(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit, void *, sp_diagnostic *diag)
{
	const auto *file = static_cast<const file_state *>(state);
	sp_span bytes = sp_get_span(in[0]);
	if (!bytes.data)
		return sp_fail(diag, "invalid octet data");
	return sp_write_file(file->path, bytes.data, bytes.size, diag);
}

static bool parse_multicast_interface(endpoint *ep, yyjson_val *value)
{
	ep->membership.imr_address.s_addr = htonl(INADDR_ANY);
	if (!value)
		return true;
	const char *name = sp_string(value);
	if (!name)
		return false;
	if (!*name ||
		inet_pton(AF_INET, name, &ep->membership.imr_address) == 1)
		return true;
	if (strlen(name) >= sizeof(ep->interface_name) || !strcmp(name, ".") ||
		!strcmp(name, "..") || strpbrk(name, "/: \t\n\r\f\v"))
		return false;
	strcpy(ep->interface_name, name);
	return true;
}

static sp_status make_endpoint(
	void **state, sp_settings settings, sp_diagnostic *diag, bool multicast)
{
	auto *ep = static_cast<endpoint *>(
		sp_allocate_zeroed(1, sizeof(endpoint)));
	if (!ep)
		return sp_fail(diag, "could not allocate endpoint");
	*state = ep;
	ep->fd = -1;
	ep->address.sin_family = AF_INET;
	ep->multicast = multicast;
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	uint64_t port = yyjson_get_uint(yyjson_obj_get(root, "port"));
	const char *host = sp_string(
		yyjson_obj_get(root, multicast ? "group" : "address"));
	ep->address.sin_port = htons(port);
	const char *error = nullptr;
	if (!port || port > 65535 || !host ||
		inet_pton(AF_INET, host, &ep->address.sin_addr) != 1 ||
		(multicast &&
			!IN_MULTICAST(ntohl(ep->address.sin_addr.s_addr)))) {
		error = "invalid IPv4 address or port";
	} else if (multicast) {
		yyjson_val *interface = yyjson_obj_get(root, "interface");
		ep->membership.imr_multiaddr = ep->address.sin_addr;
		if (!parse_multicast_interface(ep, interface))
			error = "invalid IPv4 multicast interface";
	}
	yyjson_doc_free(doc);
	return error ? sp_fail(diag, "%s", error) : SP_OK;
}

static sp_status udp_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return make_endpoint(state, settings, diag, false);
}

static sp_status multicast_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return make_endpoint(state, settings, diag, true);
}

static sp_status udp_send_open(void *state, sp_diagnostic *diag)
{
	auto *ep = static_cast<endpoint *>(state);
	ep->fd = sp_udp_socket();
	return ep->fd >= 0 ? SP_OK
			   : sp_fail(diag, "UDP socket: %s", strerror(errno));
}

static sp_status udp_receive_open(void *state, sp_diagnostic *diag)
{
	auto *ep = static_cast<endpoint *>(state);
	if (*ep->interface_name) {
		unsigned index = if_nametoindex(ep->interface_name);
		if (!index)
			return sp_fail(diag, "multicast interface %s: %s",
				ep->interface_name, strerror(errno));
		ep->membership.imr_ifindex = index;
	}
	if (udp_send_open(state, diag) != SP_OK)
		return SP_ERROR;
	if (ep->multicast) {
		int enabled = 1;
		int disabled = 0;
		if (setsockopt(ep->fd, SOL_SOCKET, SO_REUSEADDR, &enabled,
			    sizeof(enabled)) ||
			setsockopt(ep->fd, IPPROTO_IP, IP_MULTICAST_ALL,
				&disabled, sizeof(disabled)))
			return sp_fail(
				diag, "multicast option: %s", strerror(errno));
	}
	if (bind(ep->fd, reinterpret_cast<sockaddr *>(&ep->address),
		    sizeof(ep->address)))
		return sp_fail(diag, "UDP bind: %s", strerror(errno));
	if (ep->multicast && setsockopt(ep->fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
				     &ep->membership, sizeof(ep->membership)))
		return sp_fail(diag, "multicast join: %s", strerror(errno));
	return SP_OK;
}

static void endpoint_destroy(void *state)
{
	auto *ep = static_cast<endpoint *>(state);
	if (ep->fd >= 0)
		close(ep->fd);
	sp_deallocate(ep);
}

static sp_status udp_receive(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	uint8_t bytes[SP_UDP_PAYLOAD_LIMIT];
	sp_span datagram = {};
	sp_status status = sp_udp_receive(static_cast<endpoint *>(state)->fd,
		bytes, sizeof(bytes), &datagram, diag);
	if (status != SP_OK)
		return status;
	return sp_emit_owned(emit, context, 0,
		sp_make_octets(datagram.data, datagram.size));
}

static sp_status udp_send(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit, void *, sp_diagnostic *diag)
{
	const auto *ep = static_cast<const endpoint *>(state);
	sp_span bytes = sp_get_span(in[0]);
	if (!bytes.data)
		return sp_fail(diag, "invalid octet data");
	if (bytes.size > SP_UDP_PAYLOAD_LIMIT)
		return sp_fail(diag, "UDP payload exceeds 65507 octets");
	ssize_t sent;
	do {
		sent = sendto(ep->fd, bytes.data, bytes.size, 0,
			reinterpret_cast<const sockaddr *>(&ep->address),
			sizeof(ep->address));
	} while (sent < 0 && errno == EINTR);
	return sent == static_cast<ssize_t>(bytes.size)
		       ? SP_OK
		       : sp_fail(diag, "UDP send: %s", strerror(errno));
}

static const sp_port data[] = {{"data", "octets", 0}};
static const sp_setting path[] = {{"path", "text", 1}};
static const sp_setting udp[] = {{"address", "text", 1}, {"port", "u64", 1}};
static const sp_setting multicast[] = {
	{"group", "text", 1}, {"port", "u64", 1}, {"interface", "text", 0}};

static sp_status produce_file(void *state, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *diag)
{
	return sp_produce_one(file_read, state, writer, diag);
}

static sp_status produce_datagram(void *state, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *diag)
{
	return sp_produce_one(udp_receive, state, writer, diag);
}

static const sp_producer producers[] = {
	{{"file.read", "Read message file", nullptr, 0, data, 1, path, 1,
		 SP_SOURCE, file_prepare, file_open, nullptr, file_destroy},
		produce_file, nullptr},
	{{"udp.receive", "Receive UDP", nullptr, 0, data, 1, udp, 2, SP_SOURCE,
		 udp_prepare, udp_receive_open, nullptr, endpoint_destroy},
		produce_datagram, nullptr},
	{{"multicast.receive", "Receive IPv4 multicast", nullptr, 0, data, 1,
		 multicast, 3, SP_SOURCE, multicast_prepare, udp_receive_open,
		 nullptr, endpoint_destroy},
		produce_datagram, nullptr}};

static const sp_action actions[] = {
	{"file.write", "Write message file", data, 1, nullptr, 0, path, 1, 0,
		file_prepare, nullptr, file_write, file_destroy},
	{"udp.send", "Send UDP", data, 1, nullptr, 0, udp, 2, 0, udp_prepare,
		udp_send_open, udp_send, endpoint_destroy}};

sp_status sp_io_register(const sp_host_v4 *host)
{
	for (const auto &producer : producers)
		if (host->add_producer(host->context, &producer) != SP_OK)
			return SP_ERROR;
	for (const auto &action : actions)
		if (host->add_action(host->context, &action) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}
