#ifndef STREAM_PIPELINE_INTERNAL_H
#define STREAM_PIPELINE_INTERNAL_H

#include <stream_pipeline/plugin.h>
#include <yyjson.h>

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#define SP_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define SP_VALUE_LIMIT SP_VALUE_MAX_BYTES
#define SP_PORT_LIMIT 64u
#define SP_LABEL_LIMIT 120u

struct sp_registry {
	const sp_action *actions[256];
	size_t count;
	const sp_type_descriptor *types[256];
	size_t type_count;
	char legacy_types[256][SP_TYPE_MAX_BYTES + 1];
	size_t legacy_count;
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
	const char *pipeline;
	size_t clause; /* One-based, or zero for entry. */
};

typedef void (*sp_report)(void *user, const sp_outcome *outcome);
typedef bool (*sp_stopping)(void *user);

sp_status sp_fail(sp_diagnostic *diag, const char *format, ...);
yyjson_doc *sp_parse(sp_settings settings);
const char *sp_string(yyjson_val *value);
bool sp_type(const char *type);
bool sp_type_name(const char *type);
bool sp_core_type(const char *type);
bool sp_literal(const sp_registry *registry, const char *type,
	yyjson_val *value);
bool sp_matches(const char *type, const char *actual);
bool sp_item_type(const char *array, char *out, size_t capacity);
bool sp_callable(const sp_action *action);
sp_value *sp_array_tail(const sp_value *value);
sp_status sp_emit_owned(
	sp_emit emit, void *context, size_t port, sp_value *value);
sp_value *sp_make_builtin_object(
	const char *type, void *data, sp_destroy destroy);
sp_value *sp_from_json(const sp_registry *registry, const char *type,
	yyjson_val *value, sp_diagnostic *diag, size_t depth = 0);

struct sp_xml {
	const char *text;
	size_t size;
	void *document;
};
sp_value *sp_make_xml(const char *text, size_t size);
const sp_xml *sp_get_xml(const sp_value *value);

sp_value *sp_json_from_doc(yyjson_doc *doc);
sp_value *sp_json_from_mut(yyjson_mut_doc *doc);
yyjson_val *sp_get_json(const sp_value *value);
sp_value *sp_json_child(const sp_value *parent, yyjson_val *child);

yyjson_mut_val *sp_hex(yyjson_mut_doc *doc, const void *data, size_t size);
sp_status sp_register(
	const sp_host_v2 *host, const sp_action *actions, size_t count);
sp_status sp_register(
	const sp_host_v3 *host, const sp_action *actions, size_t count);
sp_status sp_json_register_type(const sp_host_v3 *host);
sp_status sp_builtin_register(const sp_host_v3 *host);
sp_status sp_io_register(const sp_host_v3 *host);
sp_status sp_xml_register(const sp_host_v3 *host);
bool sp_vmf_requires_layout(const sp_action *action);
sp_status sp_vmf_register(const sp_host_v3 *host);

sp_status sp_registry_init(
	sp_registry *registry, bool json, sp_diagnostic *diag);
sp_status sp_registry_load(
	sp_registry *registry, const char *path, sp_diagnostic *diag);
void sp_registry_destroy(sp_registry *registry);
bool sp_registry_type(const sp_registry *registry, const char *type);
const sp_type_descriptor *sp_registry_find_type(
	const sp_registry *registry, const char *type);
char *sp_catalog(const sp_registry *registry);
char *sp_types_catalog(const sp_registry *registry);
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
