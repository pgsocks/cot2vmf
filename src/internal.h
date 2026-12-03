#ifndef STREAM_PIPELINE_INTERNAL_H
#define STREAM_PIPELINE_INTERNAL_H

#include "plugin_support.h"

#include <stream_pipeline/runtime.h>

#define SP_LABEL_LIMIT SP_OUTCOME_LABEL_MAX_BYTES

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

bool sp_type(const char *type);
bool sp_type_name(const char *type);
bool sp_core_type(const char *type);
bool sp_literal(const sp_registry *registry, const char *type,
	yyjson_val *value);
bool sp_matches(const char *type, const char *actual);
bool sp_item_type(const char *array, char *out, size_t capacity);
bool sp_callable(const sp_action *action);
sp_value *sp_array_tail(const sp_value *value);
sp_value *sp_make_builtin_object(
	const char *type, void *data, sp_destroy destroy);
sp_value *sp_from_json(const sp_registry *registry, const char *type,
	yyjson_val *value, sp_diagnostic *diag, size_t depth = 0);

sp_status sp_builtin_register(const sp_host_v3 *host);

sp_status sp_registry_init(
	sp_registry *registry, bool json, sp_diagnostic *diag);
sp_status sp_registry_register(sp_registry *registry, sp_register_fn_v3 entry,
	sp_diagnostic *diag);
sp_status sp_registry_load(
	sp_registry *registry, const char *path, sp_diagnostic *diag);
void sp_registry_destroy(sp_registry *registry);
bool sp_registry_type(const sp_registry *registry, const char *type);
const sp_type_descriptor *sp_registry_find_type(
	const sp_registry *registry, const char *type);
char *sp_catalog(const sp_registry *registry);
char *sp_types_catalog(const sp_registry *registry);
sp_status sp_compile(const sp_registry *registry, const char *data, size_t size,
	sp_graph **out, sp_diagnostic *diag);
void sp_graph_destroy(sp_graph *graph);
sp_status sp_graph_open(sp_graph *graph, sp_diagnostic *diag);
sp_pump_status sp_graph_pump(sp_graph *graph, sp_stopping stop,
	sp_report report, void *user, sp_pump_event *event,
	sp_diagnostic *diag);
sp_status sp_graph_run(sp_graph *graph, uint64_t maximum, sp_stopping stop,
	sp_report report, void *user, sp_diagnostic *diag);

#endif
