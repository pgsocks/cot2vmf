#include "internal.h"

#include <tak_gateway/gateway.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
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
	bool read;
};

struct tak_source {
	int fd;
	yyjson_doc *settings;
	tg_runtime *runtime;
};

static sp_status file_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *path =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "path"));
	auto *file = static_cast<file_state *>(calloc(1, sizeof(file_state)));
	*state = file;
	if (file && path && *path)
		file->path = strdup(path);
	yyjson_doc_free(doc);
	return file && file->path ? SP_OK : sp_fail(diag, "invalid file path");
}

static void file_destroy(void *state)
{
	auto *file = static_cast<file_state *>(state);
	free(file->path);
	free(file);
}

static sp_status file_read(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *file = static_cast<file_state *>(state);
	if (file->read)
		return SP_END;
	file->read = true;
	size_t size = 0;
	char *data = sp_read_file(file->path, &size, diag);
	if (!data)
		return SP_ERROR;
	sp_value *value = sp_make_octets(data, size);
	free(data);
	return sp_emit_owned(emit, context, 0, value);
}

static bool write_all(int fd, const uint8_t *bytes, size_t size)
{
	while (size) {
		ssize_t count = write(fd, bytes, size);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			return false;
		bytes += count;
		size -= count;
	}
	return true;
}

sp_status sp_write_file(
	const char *path, const void *data, size_t size, sp_diagnostic *diag)
{
	char *temp = nullptr;
	int fd = asprintf(&temp, "%s.stream-XXXXXX", path) < 0
			 ? -1
			 : mkostemp(temp, O_CLOEXEC);
	bool ok = false;
	if (fd >= 0) {
		bool wrote =
			write_all(fd, static_cast<const uint8_t *>(data), size);
		ok = close(fd) == 0 && wrote && rename(temp, path) == 0;
		if (!ok) {
			int reason = errno;
			unlink(temp);
			errno = reason;
		}
	}
	if (!ok)
		sp_fail(diag, "file write: %s", strerror(errno));
	free(temp);
	return ok ? SP_OK : SP_ERROR;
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
	auto *ep = static_cast<endpoint *>(calloc(1, sizeof(endpoint)));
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

static int udp_socket()
{
	return socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
}

static sp_status udp_send_open(void *state, sp_diagnostic *diag)
{
	auto *ep = static_cast<endpoint *>(state);
	ep->fd = udp_socket();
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
	free(ep);
}

static sp_status receive(
	int fd, bool xml, sp_emit emit, void *context, sp_diagnostic *diag)
{
	uint8_t bytes[65507];
	ssize_t size = recv(fd, bytes, sizeof(bytes), MSG_TRUNC);
	if (size < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return SP_IDLE;
		return sp_fail(diag, "UDP receive: %s", strerror(errno));
	}
	if (static_cast<size_t>(size) > sizeof(bytes))
		return sp_fail(diag, "truncated datagram");
	if (!xml)
		return sp_emit_owned(
			emit, context, 0, sp_make_octets(bytes, size));
	sp_value *value =
		sp_make_xml(reinterpret_cast<const char *>(bytes), size);
	return value ? sp_emit_owned(emit, context, 0, value)
		     : sp_fail(diag, "invalid XML in Gateway output");
}

static sp_status udp_receive(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	return receive(
		static_cast<endpoint *>(state)->fd, false, emit, context, diag);
}

static sp_status udp_send(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit, void *, sp_diagnostic *diag)
{
	const auto *ep = static_cast<const endpoint *>(state);
	sp_span bytes = sp_get_span(in[0]);
	if (!bytes.data)
		return sp_fail(diag, "invalid octet data");
	if (bytes.size > 65507)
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

static bool write_toml_text(FILE *file, yyjson_val *settings, const char *key)
{
	yyjson_val *value = yyjson_obj_get(settings, key);
	if (!value)
		return true;
	if (!sp_string(value))
		return false;
	char *text =
		yyjson_val_write(value, YYJSON_WRITE_ESCAPE_UNICODE, nullptr);
	if (!text)
		return false;
	bool written = fprintf(file, "%s = %s\n", key, text) >= 0;
	free(text);
	return written;
}

static sp_status gateway_config(yyjson_doc *settings, unsigned handoff,
	tg_config **config, sp_diagnostic *diag)
{
	char *toml = nullptr;
	size_t size = 0;
	FILE *file = open_memstream(&toml, &size);
	if (!file)
		return sp_fail(diag, "could not build Gateway configuration");
	yyjson_val *root = yyjson_doc_get_root(settings);
	uint64_t port = yyjson_get_uint(yyjson_obj_get(root, "port"));
	const char *protocol = sp_string(yyjson_obj_get(root, "protocol"));
	bool valid = port && port <= 65535 && protocol &&
		     (!strcmp(protocol, "xml-only") ||
			     !strcmp(protocol, "protobuf-only") ||
			     !strcmp(protocol, "negotiated"));
	fprintf(file,
		"version = 1\n[[inputs]]\nid = 'upstream'\nkind = 'tls'\n"
		"port = %llu\n",
		static_cast<unsigned long long>(port));
	static const char *const input[] = {"host", "uid", "protocol"};
	for (const char *key : input)
		valid = write_toml_text(file, root, key) && valid;
	if (protocol && !strcmp(protocol, "protobuf-only"))
		fputs("version = 1\n", file);
	fputs("[inputs.tls]\n", file);
	static const char *const tls[] = {"ca_file", "server_name", "cert_file",
		"key_file", "key_password_file", "key_password_env"};
	for (const char *key : tls)
		valid = write_toml_text(file, root, key) && valid;
	fprintf(file,
		"[[outputs]]\nid = 'runner'\nkind = 'udp'\n"
		"host = '127.0.0.1'\nport = %u\n",
		handoff);
	int closed = fclose(file);
	char *dir = valid && !closed ? getcwd(nullptr, 0) : nullptr;
	tg_diagnostic detail = {};
	tg_status status =
		dir ? tg_config_parse({reinterpret_cast<uint8_t *>(toml), size},
			      dir, config, &detail)
		    : TG_INVALID;
	free(dir);
	free(toml);
	return status == TG_OK ? SP_OK
			       : sp_fail(diag, "invalid Gateway settings%s%s",
					 *detail.key ? " at " : "", detail.key);
}

static sp_status gateway_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *source = static_cast<tak_source *>(calloc(1, sizeof(tak_source)));
	if (!source)
		return sp_fail(diag, "could not allocate Gateway source");
	source->fd = -1;
	source->settings = sp_parse(settings);
	*state = source;
	tg_config *config = nullptr;
	sp_status status = gateway_config(source->settings, 1, &config, diag);
	tg_config_destroy(config);
	return status;
}

static sp_status gateway_open(void *state, sp_diagnostic *diag)
{
	auto *source = static_cast<tak_source *>(state);
	source->fd = udp_socket();
	sockaddr_in local = {};
	local.sin_family = AF_INET;
	local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t size = sizeof(local);
	if (source->fd < 0 ||
		bind(source->fd, reinterpret_cast<sockaddr *>(&local), size) ||
		getsockname(source->fd, reinterpret_cast<sockaddr *>(&local),
			&size))
		return sp_fail(diag, "Gateway handoff: %s", strerror(errno));
	tg_config *config = nullptr;
	if (gateway_config(source->settings, ntohs(local.sin_port), &config,
		    diag) != SP_OK)
		return SP_ERROR;
	tg_diagnostic detail = {};
	tg_status status = tg_runtime_create(config, &source->runtime, &detail);
	tg_config_destroy(config);
	return status == TG_OK
		       ? SP_OK
		       : sp_fail(diag,
				 "Gateway initialization failed (%d) at %s",
				 status, detail.key);
}

static sp_status gateway_receive(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *source = static_cast<tak_source *>(state);
	tg_status status = tg_runtime_poll(source->runtime, 0);
	if (status == TG_BAD_STATE)
		return SP_END;
	if (status != TG_OK)
		return sp_fail(diag, "Gateway poll failed (%d)", status);
	return receive(source->fd, true, emit, context, diag);
}

static void gateway_destroy(void *state)
{
	auto *source = static_cast<tak_source *>(state);
	tg_runtime_destroy(source->runtime);
	if (source->fd >= 0)
		close(source->fd);
	yyjson_doc_free(source->settings);
	free(source);
}

static const sp_port data[] = {{"data", "octets", 0}};
static const sp_port xml[] = {{"xml", "xml", 0}};
static const sp_setting path[] = {{"path", "text", 1}};
static const sp_setting udp[] = {{"address", "text", 1}, {"port", "u64", 1}};
static const sp_setting multicast[] = {
	{"group", "text", 1}, {"port", "u64", 1}, {"interface", "text", 0}};
static const sp_setting gateway[] = {{"host", "text", 1}, {"port", "u64", 1},
	{"uid", "text", 1}, {"protocol", "text", 1}, {"ca_file", "text", 1},
	{"server_name", "text", 0}, {"cert_file", "text", 0},
	{"key_file", "text", 0}, {"key_password_file", "text", 0},
	{"key_password_env", "text", 0}};
static const sp_action actions[] = {
	{"file.read", "Read message file", nullptr, 0, data, 1, path, 1,
		SP_SOURCE, file_prepare, nullptr, file_read, file_destroy},
	{"file.write", "Write message file", data, 1, nullptr, 0, path, 1, 0,
		file_prepare, nullptr, file_write, file_destroy},
	{"udp.receive", "Receive UDP", nullptr, 0, data, 1, udp, 2, SP_SOURCE,
		udp_prepare, udp_receive_open, udp_receive, endpoint_destroy},
	{"udp.send", "Send UDP", data, 1, nullptr, 0, udp, 2, 0, udp_prepare,
		udp_send_open, udp_send, endpoint_destroy},
	{"multicast.receive", "Receive IPv4 multicast", nullptr, 0, data, 1,
		multicast, 3, SP_SOURCE, multicast_prepare, udp_receive_open,
		udp_receive, endpoint_destroy},
	{"tak.server", "TAK server ingress", nullptr, 0, xml, 1, gateway,
		SP_COUNT(gateway), SP_SOURCE, gateway_prepare, gateway_open,
		gateway_receive, gateway_destroy}};

sp_status sp_io_register(const sp_host_v2 *host)
{
	return sp_register(host, actions, SP_COUNT(actions));
}
