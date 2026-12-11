#ifndef STREAM_PIPELINE_RUNTIME_H
#define STREAM_PIPELINE_RUNTIME_H

#include <stream_pipeline/plugin.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SP_RUNTIME_ABI 1u
#define SP_OUTCOME_LABEL_MAX_BYTES 120u

typedef struct sp_runtime sp_runtime;
typedef struct sp_flow sp_flow;

/* Reports borrow strings until the callback returns. label and pipeline can
 * be NULL. clause is one-based, or zero for an entry graph card.
 */
typedef struct sp_outcome {
	uint64_t id;
	const char *node;
	const char *status;
	const char *diagnostic;
	const char *label;
	const char *pipeline;
	size_t clause;
} sp_outcome;

typedef void (*sp_report)(void *user, const sp_outcome *outcome);
typedef bool (*sp_stopping)(void *user);

typedef enum sp_pump_status {
	SP_PUMP_EVENT = 0,
	SP_PUMP_IDLE,
	SP_PUMP_END,
	SP_PUMP_CANCELLED,
	SP_PUMP_ERROR
} sp_pump_status;

/* Only SP_PUMP_EVENT populates this result. failed means an unhandled
 * card failure reached a branch endpoint. Other events can still run.
 */
typedef struct sp_pump_event {
	uint64_t id;
	bool failed;
} sp_pump_event;

/* All output handles are set to NULL on failure. Diagnostics are optional
 * and describe failures.
 * register_json enables built-in JSON actions. The JSON value type is
 * always available. XML and TAK actions are provided by shared modules.
 * The caller owns the returned runtime.
 */
sp_status sp_runtime_create(
	bool register_json, sp_runtime **out, sp_diagnostic *diagnostic);

/* Register trusted native modules before the first compilation attempt.
 * Serialize registration and loading with all use of the runtime. The host
 * borrows static descriptors and their code for the runtime's lifetime.
 * Shared modules are loaded by explicit path with
 * sp_runtime_load_module.
 */
sp_status sp_runtime_register(sp_runtime *runtime, sp_register_fn_v3 entry,
	sp_diagnostic *diagnostic);

/* Register a statically linked ABI v4 module before compiling a flow. */
sp_status sp_runtime_register_v4(sp_runtime *runtime, sp_register_fn_v4 entry,
	sp_diagnostic *diagnostic);
sp_status sp_runtime_register_v5(sp_runtime *runtime, sp_register_fn_v5 entry,
	sp_diagnostic *diagnostic);

/* Register an ABI v5 static module and its editor views atomically.
 * Both entry points are required. The registration lifetime and ordering
 * rules are the same as for sp_runtime_register_v5.
 */
sp_status sp_runtime_register_v5_with_subcards(sp_runtime *runtime,
	sp_register_fn_v5 entry, sp_register_subcards_fn_v1 subcards,
	sp_diagnostic *diagnostic);
sp_status sp_runtime_load_module(sp_runtime *runtime, const char *path,
	sp_diagnostic *diagnostic);

/* Owned UTF-8 JSON arrays of action descriptors or registered type metadata.
 * Actions with editor views include a subcards array with id, label, editor,
 * settings and inputs. An editor is form or vmf-layout.
 * NULL indicates failure. Release them with sp_runtime_free.
 */
char *sp_runtime_catalog(const sp_runtime *runtime);
char *sp_runtime_types(const sp_runtime *runtime);
void sp_runtime_free(char *json);

/* Release the owning runtime handle. Compiled flows keep modules loaded.
 * Release separately retained plug-in values before releasing the final
 * runtime or flow that keeps their module loaded. NULL is allowed.
 */
void sp_runtime_destroy(sp_runtime *runtime);

/* Validate and prepare a one-use flow from a byte span borrowed for this call.
 * The runtime registry becomes read-only. After registration is complete,
 * queries and compilation of independent flows can run on different threads.
 * Serialize operations on each flow. Callbacks run on the driving thread
 * and must not reenter operations on the same flow.
 */
sp_status sp_flow_compile(sp_runtime *runtime, const char *json, size_t size,
	sp_flow **out, sp_diagnostic *diagnostic);

/* Bytes reserved for the compiled flow's allocation pool, including its
 * control header and block metadata. This excludes graph storage and
 * allocations owned by SDKs. The reservation is made during compilation.
 * NULL returns zero.
 */
size_t sp_flow_memory_bytes(const sp_flow *flow);
/* Shared text and octet budget included in the total above. Zero when the
 * flow does not use buffered outputs or flow is NULL. */
size_t sp_flow_buffer_pool_bytes(const sp_flow *flow);

/* Open resources and stage any one-shot file input. Destroy the flow after
 * an open failure. A successful open permits pump or run.
 */
sp_status sp_flow_open(sp_flow *flow, sp_diagnostic *diagnostic);

/* Poll producers in round-robin order and dispatch at most one event. Polls
 * do not wait for source data. Downstream actions run synchronously and
 * may perform I/O. stop returns true to request cancellation. stop, report,
 * user, and event may be NULL. Callbacks and user are borrowed for this call.
 * Exhaustion and cancellation are terminal. On non-event results, event is
 * zeroed if supplied.
 */
sp_pump_status sp_flow_pump(sp_flow *flow, sp_stopping stop, sp_report report,
	void *user, sp_pump_event *event, sp_diagnostic *diagnostic);

/* Drive an opened flow to exhaustion, cancellation, or maximum events
 * (zero means unlimited), waiting briefly when idle. A run is terminal
 * and reports SP_ERROR if any event it dispatched had an unhandled failure.
 */
sp_status sp_flow_run(sp_flow *flow, uint64_t maximum, sp_stopping stop,
	sp_report report, void *user, sp_diagnostic *diagnostic);

/* Release flow state, acquired resources and the retained runtime. */
void sp_flow_destroy(sp_flow *flow);

#ifdef __cplusplus
}
#endif

#endif
