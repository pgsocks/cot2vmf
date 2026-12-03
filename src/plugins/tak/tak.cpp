#include "datagram.h"
#include "plugin_support.h"
#include "tak_plugin.h"
#include "xml_plugin.h"

#include <tak_gateway/gateway.h>

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct tak_source {
	int fd;
	yyjson_doc *settings;
	tg_runtime *runtime;
};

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
	source->fd = sp_udp_socket();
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
	uint8_t bytes[SP_UDP_PAYLOAD_LIMIT];
	sp_span datagram = {};
	sp_status received = sp_udp_receive(
		source->fd, bytes, sizeof(bytes), &datagram, diag);
	if (received != SP_OK)
		return received;
	sp_value *value = sp_make_xml(
		reinterpret_cast<const char *>(datagram.data), datagram.size);
	return value ? sp_emit_owned(emit, context, 0, value)
		     : sp_fail(diag, "invalid XML in Gateway output");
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

static sp_status tak_datagram(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	sp_span bytes = sp_get_span(in[0]);
	if (!bytes.data)
		return sp_fail(diag, "invalid datagram octets");
	tg_message message = {};
	tg_status code = tg_datagram_decode(TG_DATAGRAM_AUTO,
		{bytes.data, bytes.size}, 0, nullptr, &message);
	tg_buffer xml = {};
	tg_normalize_report report = {};
	if (code == TG_OK)
		code = tg_normalize(message.encoding,
			{message.bytes.data, message.bytes.size},
			TG_PRESERVE_OPAQUE, nullptr, &xml, &report);
	sp_status status = SP_OK;
	if (code == TG_OK)
		status = sp_emit_xml(emit, context,
			reinterpret_cast<const char *>(xml.data), xml.size,
			diag);
	else if (code != TG_NO_EVENT)
		status = sp_fail(
			diag, "TAK datagram normalization failed (%d)", code);
	tg_buffer_release(&xml);
	tg_buffer_release(&message.bytes);
	return status;
}

static const sp_port data[] = {{"data", "octets", 0}};
static const sp_port xml[] = {{"xml", "xml", 0}};
static const sp_setting gateway[] = {{"host", "text", 1}, {"port", "u64", 1},
	{"uid", "text", 1}, {"protocol", "text", 1}, {"ca_file", "text", 1},
	{"server_name", "text", 0}, {"cert_file", "text", 0},
	{"key_file", "text", 0}, {"key_password_file", "text", 0},
	{"key_password_env", "text", 0}};
static const sp_action actions[] = {
	{"tak.server", "TAK server ingress", nullptr, 0, xml, 1, gateway,
		SP_COUNT(gateway), SP_SOURCE, gateway_prepare, gateway_open,
		gateway_receive, gateway_destroy},
	{"tak.datagram", "Normalize TAK datagram", data, 1, xml, 1, nullptr, 0,
		0, nullptr, nullptr, tak_datagram, nullptr}};

sp_status sp_tak_register(const sp_host_v3 *host)
{
	return sp_register(host, actions, SP_COUNT(actions));
}
