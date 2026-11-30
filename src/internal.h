#ifndef STREAM_PIPELINE_INTERNAL_H
#define STREAM_PIPELINE_INTERNAL_H

#include <stream_pipeline/plugin.h>
#include <yyjson.h>

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#define SP_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define SP_VALUE_LIMIT (8u * 1024u * 1024u)
#define SP_PORT_LIMIT 64u
#define SP_LABEL_LIMIT 120u

struct sp_registry {
	const sp_action *actions[256];
	size_t count;
	void *modules[32];
	size_t module_count;
};

struct sp_graph;

struct sp_outcome {
	uint64_t id;
	const char *node;
	const char *status;
	const char *diagnostic;
	const char *label; /* Optional snapshot display name. */
};

typedef void (*sp_report)(void *user, const sp_outcome *outcome);
typedef bool (*sp_stopping)(void *user);

sp_status sp_fail(sp_diagnostic *diag, const char *format, ...);
yyjson_doc *sp_parse(sp_value value);
const char *sp_string(yyjson_val *value);
bool sp_type(const char *type);
bool sp_literal(const char *type, yyjson_val *value);
bool sp_matches(const char *type, const char *actual);
bool sp_item_type(const char *array, char *out, size_t capacity);
sp_status sp_emit_json(sp_emit emit, void *context, size_t port,
	const char *type, yyjson_val *value);
sp_status sp_emit_mut(sp_emit emit, void *context, size_t port,
	const char *type, yyjson_mut_doc *doc);
sp_status sp_emit_string(sp_emit emit, void *context, size_t port,
	const char *type, const char *text, size_t size);
yyjson_mut_val *sp_hex(yyjson_mut_doc *doc, const void *data, size_t size);
bool sp_unhex(yyjson_val *value, uint8_t **bytes, size_t *size);
bool sp_unpack(const char *type, yyjson_val *value, uint8_t **bytes,
	size_t *size, size_t *bits);
sp_status sp_register(
	const sp_host_v1 *host, const sp_action *actions, size_t count);
sp_status sp_builtin_register(const sp_host_v1 *host);
sp_status sp_io_register(const sp_host_v1 *host);
sp_status sp_xml_register(const sp_host_v1 *host);
sp_status sp_vmf_register(const sp_host_v1 *host);

sp_status sp_registry_init(
	sp_registry *registry, bool json, sp_diagnostic *diag);
sp_status sp_registry_load(
	sp_registry *registry, const char *path, sp_diagnostic *diag);
void sp_registry_destroy(sp_registry *registry);
char *sp_catalog(const sp_registry *registry);
char *sp_read_file(const char *path, size_t *size, sp_diagnostic *diag);
sp_status sp_write_file(
	const char *path, const void *data, size_t size, sp_diagnostic *diag);
sp_status sp_compile(const sp_registry *registry, const char *data, size_t size,
	sp_graph **out, sp_diagnostic *diag);
void sp_graph_destroy(sp_graph *graph);
sp_status sp_graph_open(sp_graph *graph, sp_diagnostic *diag);
sp_status sp_graph_run(sp_graph *graph, uint64_t maximum, sp_stopping stop,
	sp_report report, void *user, sp_diagnostic *diag);
int sp_serve(const sp_registry *registry, const char *path, unsigned port,
	volatile sig_atomic_t *stop);

#endif
