#include "internal.h"
#include "memory.h"

#include <stdlib.h>

struct sp_runtime {
	sp_registry registry;
	size_t references;
	bool frozen;
};

struct sp_flow {
	sp_runtime *runtime;
	sp_graph *graph;
};

sp_status sp_runtime_create(
	bool register_json, sp_runtime **out, sp_diagnostic *diag)
{
	if (!out)
		return sp_fail(diag, "runtime output handle is required");
	*out = nullptr;
	auto *runtime = static_cast<sp_runtime *>(
		calloc(1, sizeof(sp_runtime)));
	if (!runtime)
		return sp_fail(diag, "could not allocate runtime");
	if (sp_registry_init(&runtime->registry, register_json, diag) !=
		SP_OK) {
		free(runtime);
		return SP_ERROR;
	}
	runtime->references = 1;
	*out = runtime;
	return SP_OK;
}

static bool registration_open(const sp_runtime *runtime)
{
	return runtime && !__atomic_load_n(&runtime->frozen, __ATOMIC_RELAXED);
}

sp_status sp_runtime_register(sp_runtime *runtime, sp_register_fn_v3 entry,
	sp_diagnostic *diag)
{
	if (!registration_open(runtime))
		return sp_fail(diag, "runtime registration is closed");
	return sp_registry_register(&runtime->registry, entry, diag);
}

sp_status sp_runtime_register_v4(sp_runtime *runtime, sp_register_fn_v4 entry,
	sp_diagnostic *diag)
{
	if (!registration_open(runtime))
		return sp_fail(diag, "runtime registration is closed");
	return sp_registry_register_v4(&runtime->registry, entry, diag);
}

sp_status sp_runtime_register_v5(sp_runtime *runtime, sp_register_fn_v5 entry,
	sp_diagnostic *diag)
{
	if (!registration_open(runtime))
		return sp_fail(diag, "runtime registration is closed");
	return sp_registry_register_v5(&runtime->registry, entry, diag);
}

sp_status sp_runtime_register_v5_with_subcards(sp_runtime *runtime,
	sp_register_fn_v5 entry, sp_register_subcards_fn_v1 subcards,
	sp_diagnostic *diag)
{
	if (!registration_open(runtime))
		return sp_fail(diag, "runtime registration is closed");
	if (!subcards)
		return sp_fail(diag, "sub-card registration callback required");
	return sp_registry_register_v5_with_subcards(&runtime->registry, entry,
		subcards, diag);
}

sp_status sp_runtime_load_module(
	sp_runtime *runtime, const char *path, sp_diagnostic *diag)
{
	if (!registration_open(runtime))
		return sp_fail(diag, "runtime registration is closed");
	if (!path || !*path)
		return sp_fail(diag, "module path is required");
	return sp_registry_load(&runtime->registry, path, diag);
}

char *sp_runtime_catalog(const sp_runtime *runtime)
{
	return runtime ? sp_catalog(&runtime->registry) : nullptr;
}

char *sp_runtime_types(const sp_runtime *runtime)
{
	return runtime ? sp_types_catalog(&runtime->registry) : nullptr;
}

void sp_runtime_free(char *json)
{
	free(json);
}

void sp_runtime_destroy(sp_runtime *runtime)
{
	if (runtime &&
	    !__atomic_sub_fetch(&runtime->references, 1, __ATOMIC_ACQ_REL)) {
		sp_registry_destroy(&runtime->registry);
		free(runtime);
		if (!sp_memory_has_current())
			sp_backing_leases_drain();
	}
}

sp_status sp_flow_compile(sp_runtime *runtime, const char *json, size_t size,
	sp_flow **out, sp_diagnostic *diag)
{
	if (!out)
		return sp_fail(diag, "flow output handle is required");
	*out = nullptr;
	if (!runtime || !json)
		return sp_fail(diag, "runtime and flow JSON are required");
	__atomic_store_n(&runtime->frozen, true, __ATOMIC_RELAXED);
	auto *flow = static_cast<sp_flow *>(malloc(sizeof(sp_flow)));
	if (!flow)
		return sp_fail(diag, "could not allocate flow");
	sp_graph *graph = nullptr;
	if (sp_compile(&runtime->registry, json, size, &graph, diag) != SP_OK) {
		free(flow);
		return SP_ERROR;
	}
	__atomic_add_fetch(&runtime->references, 1, __ATOMIC_RELAXED);
	*flow = {runtime, graph};
	*out = flow;
	return SP_OK;
}

size_t sp_flow_memory_bytes(const sp_flow *flow)
{
	return flow ? sp_graph_memory_bytes(flow->graph) : 0;
}

size_t sp_flow_buffer_pool_bytes(const sp_flow *flow)
{
	return flow ? sp_graph_buffer_pool_bytes(flow->graph) : 0;
}

sp_status sp_flow_open(sp_flow *flow, sp_diagnostic *diag)
{
	return flow ? sp_graph_open(flow->graph, diag)
		    : sp_fail(diag, "flow handle is required");
}

sp_pump_status sp_flow_pump(sp_flow *flow, sp_stopping stop, sp_report report,
	void *user, sp_pump_event *event, sp_diagnostic *diag)
{
	if (flow)
		return sp_graph_pump(
			flow->graph, stop, report, user, event, diag);
	if (event)
		*event = {};
	sp_fail(diag, "flow handle is required");
	return SP_PUMP_ERROR;
}

sp_status sp_flow_run(sp_flow *flow, uint64_t maximum, sp_stopping stop,
	sp_report report, void *user, sp_diagnostic *diag)
{
	if (!flow)
		return sp_fail(diag, "flow handle is required");
	return sp_graph_run(flow->graph, maximum, stop, report, user, diag);
}

void sp_flow_destroy(sp_flow *flow)
{
	if (!flow)
		return;
	sp_graph_destroy(flow->graph);
	sp_runtime_destroy(flow->runtime);
	free(flow);
}
