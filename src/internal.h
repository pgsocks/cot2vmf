#ifndef STREAM_PIPELINE_INTERNAL_H
#define STREAM_PIPELINE_INTERNAL_H

#include "plugin_support.h"

#include <stream_pipeline/runtime.h>

#define SP_LABEL_LIMIT SP_OUTCOME_LABEL_MAX_BYTES

struct sp_backing_lease;
struct sp_lattice_compiler;
struct sp_vmf_compiler;

struct sp_registry {
	const sp_action *actions[256];
	const sp_producer *producers[256];
	sp_action_memory action_memory[256];
	bool has_action_memory[256];
	sp_plan_memory memory_plans[256];
	const sp_allocation_class *allocation_classes[256];
	size_t allocation_class_count[256];
	bool class_outputs[256];
	bool class_allocations[256];
	unsigned action_abi[256];
	size_t count;
	const sp_type_descriptor *types[256];
	sp_type_memory type_memory[256];
	bool has_type_memory[256];
	size_t type_count;
	char legacy_types[256][SP_TYPE_MAX_BYTES + 1];
	size_t legacy_count;
	void *modules[32];
	size_t module_count;
	sp_backing_lease *backing_leases[256];
	size_t backing_lease_count;
	const sp_subcard *subcards[256];
	size_t subcard_count;
	const sp_lattice_compiler *lattice;
	const sp_vmf_compiler *vmf;
};

struct sp_graph;

bool sp_type(const char *type);
bool sp_type_name(const char *type);
bool sp_core_type(const char *type);
bool sp_literal(const sp_registry *registry, const char *type,
	yyjson_val *value);
bool sp_matches(const char *type, const char *actual);
#define SP_LIST_DYNAMIC SIZE_MAX
#define SP_LIST_VARIABLE (SIZE_MAX - 1)
#define SP_LIST_TAIL (SIZE_MAX - 2)
bool sp_list_type(const char *type, char *item, size_t capacity,
	size_t *length);
bool sp_list_name(char *out, const char *item, size_t length,
	size_t capacity = SP_TYPE_MAX_BYTES + 1);
bool sp_fixed_type(const char *type);
bool sp_item_type(const char *array, char *out, size_t capacity);
bool sp_callable(const sp_action *action);
const char *sp_invocation_output_type(void *context, size_t port);
sp_value *sp_array_tail_class(const sp_value *value, size_t class_index);
sp_value *sp_make_builtin_object(
	const char *type, void *data, sp_destroy destroy);
sp_value *sp_make_builtin_object_class(
	const char *type, void *data, sp_destroy destroy, size_t class_index);
sp_value *sp_from_json(const sp_registry *registry, const char *type,
	yyjson_val *value, sp_diagnostic *diag, size_t depth = 0,
	bool fixed_lists = false);

sp_status sp_register_new_core(const sp_host_v5 *host);
sp_status sp_register_comment(const sp_host_v5 *host);
sp_status sp_register_timer(const sp_host_v5 *host);
sp_status sp_register_arithmetic(const sp_host_v5 *host);
sp_status sp_register_utc(const sp_host_v5 *host);
sp_status sp_register_burtle(const sp_host_v5 *host);
sp_status sp_register_array_each(const sp_host_v5 *host);
sp_status sp_register_wire(const sp_host_v5 *host);
sp_status sp_builtin_register(const sp_host_v3 *host);
sp_status sp_builtin_cast_plan(sp_settings settings,
	const char *const *input_types, const sp_value_bound *inputs,
	size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diagnostic);
const sp_allocation_class *sp_builtin_cast_class();
const sp_action *sp_fixed_array_action();

sp_status sp_registry_init(
	sp_registry *registry, bool json, sp_diagnostic *diag);
sp_status sp_registry_register(sp_registry *registry, sp_register_fn_v3 entry,
	sp_diagnostic *diag);
sp_status sp_registry_register_v4(
	sp_registry *registry, sp_register_fn_v4 entry, sp_diagnostic *diag);
sp_status sp_registry_register_v5(
	sp_registry *registry, sp_register_fn_v5 entry, sp_diagnostic *diag);
sp_status sp_registry_register_v5_with_subcards(sp_registry *registry,
	sp_register_fn_v5 entry, sp_register_subcards_fn_v1 subcards,
	sp_diagnostic *diag);
sp_status sp_registry_load(
	sp_registry *registry, const char *path, sp_diagnostic *diag);
void sp_registry_destroy(sp_registry *registry);
bool sp_registry_type(const sp_registry *registry, const char *type);
const sp_type_descriptor *sp_registry_find_type(
	const sp_registry *registry, const char *type);
const sp_producer *sp_registry_producer(
	const sp_registry *registry, const sp_action *action);
const sp_action_memory *sp_registry_action_memory(
	const sp_registry *registry, const sp_action *action);
sp_plan_memory sp_registry_memory_plan(
	const sp_registry *registry, const sp_action *action);
const sp_allocation_class *sp_registry_allocation_classes(
	const sp_registry *registry, const sp_action *action, size_t *count);
bool sp_registry_class_outputs(const sp_registry *registry,
	const sp_action *action);
bool sp_registry_class_allocations(const sp_registry *registry,
	const sp_action *action);
unsigned sp_registry_action_abi(
	const sp_registry *registry, const sp_action *action);
const sp_type_memory *sp_registry_type_memory(
	const sp_registry *registry, const char *name);
bool sp_value_inline_size(const sp_value *value, size_t *size);
/* Return an owned current-pool value, copying foreign v5 values when safe. */
const sp_value *sp_value_copy_to_current_pool(const sp_value *value);
char *sp_catalog(const sp_registry *registry);
char *sp_types_catalog(const sp_registry *registry);
sp_status sp_compile(const sp_registry *registry, const char *data, size_t size,
	sp_graph **out, sp_diagnostic *diag);
size_t sp_graph_live_allocations(const sp_graph *graph);
void sp_graph_destroy(sp_graph *graph);
size_t sp_graph_memory_bytes(const sp_graph *graph);
size_t sp_graph_buffer_pool_bytes(const sp_graph *graph);
sp_status sp_graph_open(sp_graph *graph, sp_diagnostic *diag);
sp_pump_status sp_graph_pump(sp_graph *graph, sp_stopping stop,
	sp_report report, void *user, sp_pump_event *event,
	sp_diagnostic *diag);
sp_status sp_graph_run(sp_graph *graph, uint64_t maximum, sp_stopping stop,
	sp_report report, void *user, sp_diagnostic *diag);

#endif
