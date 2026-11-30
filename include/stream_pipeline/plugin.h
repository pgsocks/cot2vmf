#ifndef STREAM_PIPELINE_PLUGIN_H
#define STREAM_PIPELINE_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SP_ABI_V1 1u
#define SP_MODULE_ENTRY_V1 "sp_register_v1"

/* A borrowed type name and UTF-8 JSON span. Null data denotes absence.
 * Bits contain {"hex":"...","count":N}, with the first bit in the low
 * position of the first octet. Octets use a hex string. Arrays are T[].
 */
typedef struct sp_value {
	const char *type;
	const char *data;
	size_t size;
} sp_value;

typedef enum sp_status {
	SP_OK = 0,
	SP_ERROR = 1,
	SP_IDLE = 2,
	SP_END = 3
} sp_status;

/* A diagnostic is copied immediately. A callback may omit a diagnostic. */
typedef struct sp_diagnostic {
	char text[256];
} sp_diagnostic;

/* An optional input receives a typed absence. An omitted output is absent.
 * An indexed port expands to name.0, name.1, ... in ascending order.
 * "$type" and "$type[]" resolve using the action's string setting "type".
 * "any" inputs accept any concrete type. Only input ports can be indexed.
 */
enum sp_port_flag { SP_OPTIONAL = 1, SP_INDEXED = 2 };
typedef struct sp_port {
	const char *name;
	const char *type;
	unsigned flags;
} sp_port;

/* Settings have concrete types. Required settings must appear in the flow. */
typedef struct sp_setting {
	const char *name;
	const char *type;
	int required;
} sp_setting;

enum sp_action_flag { SP_SOURCE = 1, SP_STARTUP = 2 };

/* Parse settings and inspect startup inputs here. Perform no external I/O.
 * The runner calls destroy on any state returned, including after failure.
 * Settings and startup inputs are borrowed until the call returns. A dynamic
 * binding appears as typed absence. SP_STARTUP cards have only startup inputs.
 */
typedef sp_status (*sp_prepare)(void **state, sp_value settings,
	const sp_value *inputs, size_t count, sp_diagnostic *diagnostic);

/* Acquire external resources after all graph validation has succeeded. */
typedef sp_status (*sp_open)(void *state, sp_diagnostic *diagnostic);

/* The runner copies emitted values synchronously. Return SP_ERROR if emit
 * rejects a value. Push each output at most once. An error discards all
 * outputs from the invocation. Emit and its context expire on return.
 */
typedef sp_status (*sp_emit)(void *context, size_t port, sp_value value);

/* Borrow inputs for this call. A source polls without blocking indefinitely,
 * returning SP_IDLE with no event or SP_END when permanently exhausted.
 * SP_OK from a source publishes one complete event. Other cards return
 * SP_OK or SP_ERROR. event_id is zero at startup and positive during a run.
 */
typedef sp_status (*sp_invoke)(void *state, uint64_t event_id,
	const sp_value *inputs, size_t count, sp_emit emit, void *context,
	sp_diagnostic *diagnostic);

/* Release prepared state and any resources opened by it. */
typedef void (*sp_destroy)(void *state);

typedef struct sp_action {
	const char *name;
	const char *label;
	const sp_port *inputs;
	size_t input_count;
	const sp_port *outputs;
	size_t output_count;
	const sp_setting *settings;
	size_t setting_count;
	unsigned flags;
	sp_prepare prepare;
	sp_open open;
	sp_invoke invoke;
	sp_destroy destroy;
} sp_action;

/* Registration borrows immutable descriptors until shutdown. A module must
 * return an error if any descriptor is rejected. Registration and callbacks
 * for a run are serialized. The host never calls across a destroyed module.
 */
typedef struct sp_host_v1 {
	uint32_t abi_version;
	void *context;
	sp_status (*add_action)(void *context, const sp_action *action);
} sp_host_v1;

typedef sp_status (*sp_register_fn)(const sp_host_v1 *host);

/* Required entry point provided by each shared module. */
sp_status sp_register_v1(const sp_host_v1 *host);

#ifdef __cplusplus
}
#endif
#endif
