#include "datagram.h"
#include "file.h"
#include "io_plugin.h"
#include "plugin_support.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

struct endpoint {
	int fd;
	sockaddr_in address;
	ip_mreqn membership;
	in_addr output_interface;
	char interface_name[IF_NAMESIZE];
	bool multicast;
};

enum endpoint_kind {
	UDP_RECEIVER,
	MULTICAST_RECEIVER,
	UDP_SENDER,
};

struct file_state {
	char *path;
	sp_value *contents;
	size_t remaining;
	sp_diagnostic error;
	bool delivered;
	size_t max_bytes;
	int fd;
	sp_buffer_builder *builder;
};

static bool file_read_settings(sp_settings settings, const char **path,
	size_t *max_bytes, yyjson_doc **document)
{
	*document = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(*document);
	*path = sp_string(yyjson_obj_get(root, "path"));
	yyjson_val *limit = yyjson_obj_get(root, "max_bytes");
	if (!*path || !**path || (limit && (!yyjson_is_uint(limit) ||
		yyjson_get_uint(limit) > SIZE_MAX - 1)))
		return false;
	*max_bytes = limit ? static_cast<size_t>(yyjson_get_uint(limit)) :
		SIZE_MAX;
	return true;
}

static sp_status file_read_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = nullptr;
	const char *path = nullptr;
	size_t max_bytes = 0;
	if (!file_read_settings(settings, &path, &max_bytes, &doc)) {
		yyjson_doc_free(doc);
		return sp_fail(
		        diag, "file.read requires a path and valid max_bytes");
	}
	size_t length = strlen(path);
	auto *file = static_cast<file_state *>(
		sp_allocate_class(1, sizeof(file_state) + length + 1));
	if (file) {
		memset(file, 0, sizeof(*file));
		file->path = reinterpret_cast<char *>(file + 1);
		memcpy(file->path, path, length + 1);
		file->max_bytes = max_bytes;
		file->fd = -1;
	}
	yyjson_doc_free(doc);
	*state = file;
	return file ? SP_OK : sp_fail(diag, "could not allocate file state");
}

static void file_read_reset(void *state)
{
	auto *file = static_cast<file_state *>(state);
	if (file->fd >= 0) {
		close(file->fd);
		file->fd = -1;
	}
	sp_buffer_abort(file->builder);
	file->builder = nullptr;
}

static void file_read_destroy(void *state)
{
	auto *file = static_cast<file_state *>(state);
	if (!file)
		return;
	file_read_reset(file);
	sp_value_release(file->contents);
	sp_deallocate(file);
}

static sp_status file_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *path =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "path"));
	size_t length = path ? strlen(path) : 0;
	auto *file = length && length < SIZE_MAX - sizeof(file_state) ?
		static_cast<file_state *>(sp_allocate_class(0,
			sizeof(file_state) + length + 1)) : nullptr;
	if (file) {
		*file = {};
		file->path = reinterpret_cast<char *>(file + 1);
		memcpy(file->path, path, length + 1);
	}
	*state = file;
	yyjson_doc_free(doc);
	return file && file->path ? SP_OK : sp_fail(diag, "invalid file path");
}

static void file_destroy(void *state)
{
	auto *file = static_cast<file_state *>(state);
	sp_value_release(file->contents);
	sp_deallocate(file);
}

static sp_status file_open(void *state, sp_diagnostic *)
{
	auto *file = static_cast<file_state *>(state);
	if (file->max_bytes == SIZE_MAX) {
		file->fd = open(file->path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		struct stat info = {};
		if (file->fd < 0 || fstat(file->fd, &info) ||
			!S_ISREG(info.st_mode) || info.st_size < 0 ||
			static_cast<uintmax_t>(info.st_size) >= SIZE_MAX) {
			sp_fail(&file->error, "%s: could not open regular file",
				file->path);
			file_read_reset(file);
		} else {
			file->remaining = static_cast<size_t>(info.st_size);
		}
		return SP_OK;
	}
	void *data = nullptr;
	size_t size = 0;
	file->contents =
	        sp_internal_octets_buffer_class(file->max_bytes, 0, &data);
	if (!file->contents) {
		sp_fail(&file->error, "could not allocate file staging space");
	} else if (!sp_read_file_into(file->path, static_cast<char *>(data),
		file->max_bytes, &size, &file->error) ||
		!sp_internal_octets_buffer_finish(file->contents, size)) {
		sp_value_release(file->contents);
		file->contents = nullptr;
	}
	/* A read failure belongs to the first event. */
	return SP_OK;
}

static sp_status read_buffered_file(file_state *file, sp_diagnostic *diag)
{
	if (!file->builder) {
		sp_status status = sp_buffer_begin("octets", 0, &file->builder,
			diag);
		if (status != SP_OK)
			return status;
	}
	if (file->remaining) {
		const size_t slice = 64u * 1024u;
		const size_t size = file->remaining < slice ?
			file->remaining : slice;
		uint8_t *bytes = nullptr;
		sp_status status = sp_buffer_reserve(file->builder, size,
			&bytes, diag);
		if (status != SP_OK)
			return status;
		ssize_t count = read(file->fd, bytes, size);
		if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
			return sp_buffer_commit(file->builder, 0, diag) ==
				SP_OK ? SP_IDLE : SP_ERROR;
		}
		if (count <= 0)
			return sp_fail(diag, "%s: incomplete file read",
				file->path);
		if (sp_buffer_commit(file->builder, count, diag) != SP_OK)
			return SP_ERROR;
		file->remaining -= static_cast<size_t>(count);
		if (file->remaining)
			return SP_IDLE;
	}
	sp_status status = sp_buffer_finish(file->builder, &file->contents,
		diag);
	if (status == SP_OK)
		file->builder = nullptr;
	return status;
}

static sp_status file_read(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *file = static_cast<file_state *>(state);
	if (file->delivered)
		return SP_END;
	if (file->max_bytes == SIZE_MAX && !file->error.text[0]) {
		sp_status status = read_buffered_file(file, &file->error);
		if (status == SP_IDLE)
			return status;
		file_read_reset(file);
	}
	file->delivered = true;
	if (!file->contents) {
		if (diag)
			*diag = file->error;
		return SP_ERROR;
	}
	sp_value *value = file->contents;
	file->contents = nullptr;
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status file_write(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit, void *, sp_diagnostic *diag)
{
	const auto *file = static_cast<const file_state *>(state);
	sp_span bytes = sp_get_span(in[0]);
	if (!bytes.data)
		return sp_fail(diag, "invalid octet data");
	return sp_write_file_class(file->path, bytes.data, bytes.size, 1, diag);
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
	void **state, sp_settings settings, sp_diagnostic *diag,
	endpoint_kind kind)
{
	auto *ep = static_cast<endpoint *>(
		sp_allocate_class(0, sizeof(endpoint)));
	if (!ep)
		return sp_fail(diag, "could not allocate endpoint");
	*ep = {};
	*state = ep;
	ep->fd = -1;
	ep->address.sin_family = AF_INET;
	ep->multicast = kind == MULTICAST_RECEIVER;
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	uint64_t port = yyjson_get_uint(yyjson_obj_get(root, "port"));
	const char *host = sp_string(
		yyjson_obj_get(root, ep->multicast ? "group" : "address"));
	ep->address.sin_port = htons(port);
	const char *error = nullptr;
	if (!port || port > 65535 || !host ||
		inet_pton(AF_INET, host, &ep->address.sin_addr) != 1 ||
		(ep->multicast &&
			!IN_MULTICAST(ntohl(ep->address.sin_addr.s_addr)))) {
		error = "invalid IPv4 address or port";
	} else if (ep->multicast) {
		yyjson_val *interface = yyjson_obj_get(root, "interface");
		ep->membership.imr_multiaddr = ep->address.sin_addr;
		if (!parse_multicast_interface(ep, interface))
			error = "invalid IPv4 multicast interface";
	} else if (kind == UDP_SENDER) {
		yyjson_val *interface = yyjson_obj_get(root, "interface");
		const char *ip = interface ? sp_string(interface) : "";
		if (!ip || (*ip && inet_pton(AF_INET, ip,
			&ep->output_interface) != 1)) {
			error = "invalid IPv4 multicast output interface";
		} else if (*ip &&
			   !IN_MULTICAST(ntohl(ep->address.sin_addr.s_addr))) {
			error = "interface requires an IPv4 "
				"multicast destination";
		}
	}
	yyjson_doc_free(doc);
	return error ? sp_fail(diag, "%s", error) : SP_OK;
}

static sp_status udp_receive_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return make_endpoint(state, settings, diag, UDP_RECEIVER);
}

static sp_status multicast_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return make_endpoint(state, settings, diag, MULTICAST_RECEIVER);
}

static sp_status udp_send_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return make_endpoint(state, settings, diag, UDP_SENDER);
}

static sp_status udp_open(endpoint *ep, sp_diagnostic *diag)
{
	ep->fd = sp_udp_socket();
	return ep->fd >= 0 ? SP_OK
			   : sp_fail(diag, "UDP socket: %s", strerror(errno));
}

static sp_status udp_send_open(void *state, sp_diagnostic *diag)
{
	auto *ep = static_cast<endpoint *>(state);
	if (udp_open(ep, diag) != SP_OK)
		return SP_ERROR;
	if (ep->output_interface.s_addr != htonl(INADDR_ANY) &&
	    setsockopt(ep->fd, IPPROTO_IP, IP_MULTICAST_IF,
		    &ep->output_interface, sizeof(ep->output_interface))) {
		int error = errno;
		close(ep->fd);
		ep->fd = -1;
		return sp_fail(diag, "UDP multicast output interface: %s",
			strerror(error));
	}
	return SP_OK;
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
	if (udp_open(ep, diag) != SP_OK)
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
		sp_make_octets_class(datagram.data, datagram.size, 1));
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
static const sp_setting read_settings[] = {
	{"path", "text", 1}, {"max_bytes", "u64", 0}};
static const sp_setting udp[] = {{"address", "text", 1}, {"port", "u64", 1}};
static const sp_setting udp_output[] = {
	{"address", "text", 1}, {"port", "u64", 1}, {"interface", "text", 0}};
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
	{{"file.read", "Read message file", nullptr, 0, data, 1, read_settings,
		 2, SP_SOURCE, file_read_prepare, file_open, nullptr,
		 file_read_destroy},
		produce_file, file_read_reset},
	{{"udp.receive", "Receive UDP", nullptr, 0, data, 1, udp, 2, SP_SOURCE,
		 udp_receive_prepare, udp_receive_open, nullptr,
		 endpoint_destroy},
		produce_datagram, nullptr},
	{{"multicast.receive", "Receive IPv4 multicast", nullptr, 0, data, 1,
		 multicast, 3, SP_SOURCE, multicast_prepare, udp_receive_open,
		 nullptr, endpoint_destroy},
		produce_datagram, nullptr}};

static const sp_action actions[] = {
	{"file.write", "Write message file", data, 1, nullptr, 0, path, 1, 0,
		file_prepare, nullptr, file_write, file_destroy},
	{"udp.send", "Send UDP", data, 1, nullptr, 0, udp_output,
		SP_COUNT(udp_output), 0, udp_send_prepare, udp_send_open,
		udp_send, endpoint_destroy}};

static sp_status plan_datagram(sp_settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count || output_count != 1 || !outputs || !memory)
		return sp_fail(diag, "invalid datagram memory plan");
	*memory = {};
	outputs[0] = {true, SP_UDP_PAYLOAD_LIMIT};
	return SP_OK;
}

static sp_status plan_udp_send(sp_settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count != 1 || output_count || !memory)
		return sp_fail(diag, "invalid UDP send memory plan");
	sp_plan_borrowed_input(0);
	*memory = {};
	return SP_OK;
}

static sp_status plan_file_read(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count || output_count != 1 || !outputs || !memory)
		return sp_fail(diag, "invalid file read memory plan");
	yyjson_doc *doc = nullptr;
	const char *path = nullptr;
	size_t max_bytes = 0;
	bool valid = file_read_settings(settings, &path, &max_bytes, &doc);
	yyjson_doc_free(doc);
	if (!valid || settings.size > SIZE_MAX - sizeof(file_state) - 1)
		return sp_fail(
		        diag, "file.read requires a path and valid max_bytes");
	*memory = {};
	if (!sp_memory_required(sizeof(file_state) + settings.size + 1, 1,
		&memory->persistent_bytes))
		return sp_fail(diag, "file read memory plan exceeds limits");
	if (max_bytes == SIZE_MAX) {
		max_bytes = sp_plan_buffered_output(0);
		if (!max_bytes)
			return sp_fail(diag, "file.read requires finite "
				"max_bytes before project version 3");
	}
	outputs[0] = {true, max_bytes};
	return SP_OK;
}

static sp_status plan_file_write(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count != 1 || output_count || !memory)
		return sp_fail(diag, "invalid file write memory plan");
	yyjson_doc *doc = sp_parse(settings);
	const char *path = sp_string(
		yyjson_obj_get(yyjson_doc_get_root(doc), "path"));
	size_t length = path ? strlen(path) : 0;
	size_t temp = sp_write_file_temp_size(length);
	bool valid = length && temp &&
		length < SIZE_MAX - sizeof(file_state);
	size_t state = valid ? sizeof(file_state) + length + 1 : 0;
	yyjson_doc_free(doc);
	if (!valid)
		return sp_fail(diag, "file.write requires a valid path");
	*memory = {};
	if (!sp_memory_required(state > temp ? state : temp, 1,
		&memory->persistent_bytes))
		return sp_fail(diag, "file write memory plan exceeds limits");
	sp_plan_borrowed_input(0);
	return SP_OK;
}

sp_status sp_io_register(const sp_host_v5 *host)
{
	for (const auto &producer : producers)
		if (host->add_producer(host->context, &producer) != SP_OK)
			return SP_ERROR;
	for (const auto &action : actions)
		if (host->add_action(host->context, &action) != SP_OK)
			return SP_ERROR;
	static const sp_allocation_class file_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	if (host->add_memory_plan(host->context, &producers[0].action,
	                          plan_file_read) != SP_OK ||
	    host->add_allocation_classes(host->context, &producers[0].action,
	                                 file_classes,
	                                 SP_COUNT(file_classes)) != SP_OK ||
	    host->require_class_outputs(host->context, &producers[0].action) !=
	            SP_OK ||
	    host->require_class_allocations(host->context,
	                                    &producers[0].action) != SP_OK)
		return SP_ERROR;
	static const sp_allocation_class datagram_classes[] = {
		{sizeof(endpoint), 1, 0}, {SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	for (size_t i = 1; i < SP_COUNT(producers); ++i)
		if (host->add_memory_plan(host->context, &producers[i].action,
			plan_datagram) != SP_OK ||
			host->add_allocation_classes(host->context,
				&producers[i].action, datagram_classes,
				SP_COUNT(datagram_classes)) != SP_OK ||
			host->require_class_outputs(host->context,
				&producers[i].action) != SP_OK ||
			host->require_class_allocations(host->context,
				&producers[i].action) != SP_OK)
			return SP_ERROR;
	static const sp_allocation_class send_classes[] = {
		{sizeof(endpoint), 1, 0}};
	static const sp_allocation_class write_classes[] = {
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	if (host->add_memory_plan(host->context, &actions[1], plan_udp_send) !=
	            SP_OK ||
	    host->add_allocation_classes(host->context, &actions[1],
	                                 send_classes,
	                                 SP_COUNT(send_classes)) != SP_OK ||
	    host->require_class_allocations(host->context, &actions[1]) !=
	            SP_OK ||
	    host->add_memory_plan(host->context, &actions[0],
	                          plan_file_write) != SP_OK ||
	    host->add_allocation_classes(host->context, &actions[0],
	                                 write_classes,
	                                 SP_COUNT(write_classes)) != SP_OK ||
	    host->require_class_allocations(host->context, &actions[0]) !=
	            SP_OK)
		return SP_ERROR;
	return SP_OK;
}
