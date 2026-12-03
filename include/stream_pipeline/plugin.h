#ifndef STREAM_PIPELINE_PLUGIN_H
#define STREAM_PIPELINE_PLUGIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SP_ABI_V2 2u
#define SP_MODULE_ENTRY_V2 "sp_register_v2"
#define SP_ABI_V3 3u
#define SP_MODULE_ENTRY_V3 "sp_register_v3"

/* Limits for byte payloads, type names, and nested sequences. */
#define SP_VALUE_MAX_BYTES (8u * 1024u * 1024u)
#define SP_TYPE_MAX_BYTES 31u
#define SP_VALUE_MAX_DEPTH 512u

/* Immutable, typed value. NULL is absence. An owned reference can outlive
 * a callback. Release every owned reference before unloading its module.
 */
typedef struct sp_value sp_value;

/* Borrowed bytes. An empty valid span has non-NULL data. */
typedef struct sp_span {
	const uint8_t *data;
	size_t size;
} sp_span;

/* Borrowed UTF-8 JSON, available only for the duration of a callback. */
typedef struct sp_settings {
	const char *data;
	size_t size;
} sp_settings;

/* Constructors return one owned reference or NULL on failure. Text copies
 * valid UTF-8, preserves embedded NULs, and appends a trailing NUL. Octets
 * copy size bytes. Bits copy ceil(count/8) bytes, low bit first with zero
 * unused high bits. Input data may be NULL for an empty span. f64 is finite.
 */
sp_value *sp_make_bool(bool value);
sp_value *sp_make_i64(int64_t value);
sp_value *sp_make_u64(uint64_t value);
sp_value *sp_make_f64(double value);
sp_value *sp_make_text(const char *data, size_t size);
sp_value *sp_make_octets(const void *data, size_t size);
sp_value *sp_make_bits(const void *data, size_t count);

/* Copy the type string and retain each item. "tuple" permits heterogeneous
 * items and NULL slots. T[] requires a present value of type T at every
 * position. items may be NULL for count zero. The item pointer list must fit
 * within SP_VALUE_MAX_BYTES. Nesting counts this sequence and is bounded by
 * SP_VALUE_MAX_DEPTH.
 */
sp_value *sp_make_sequence(
	const char *type, const sp_value *const *items, size_t count);

/* Publish a non-NULL immutable object under a type shared by producer and
 * consumer. Type names must have at least two dot-separated components,
 * each starting with a lowercase ASCII letter and containing lowercase
 * ASCII letters, digits, hyphens, and underscores.
 * Copies type and transfers data ownership only on success. destroy is
 * required and runs once when the last reference is released.
 */
sp_value *sp_make_object(
	const char *type, void *data, void (*destroy)(void *data));

/* Retain yields the same pointer and one owned reference. NULL is harmless.
 * Independent owners may retain and release concurrently. The final owner
 * invokes any object destructor on its thread.
 */
const sp_value *sp_value_retain(const sp_value *value);
void sp_value_release(const sp_value *value);

/* Accessors borrow until the last owned reference is released. On absence,
 * a wrong representation, or an out-of-range index they return NULL, zero,
 * or an empty span with NULL data as appropriate. A span's size is in bytes.
 */
const char *sp_value_type(const sp_value *value);
bool sp_get_bool(const sp_value *value);
int64_t sp_get_i64(const sp_value *value);
uint64_t sp_get_u64(const sp_value *value);
double sp_get_f64(const sp_value *value);
sp_span sp_get_span(const sp_value *value);
size_t sp_get_bit_count(const sp_value *value);
size_t sp_get_count(const sp_value *value);
const sp_value *sp_get_item(const sp_value *value, size_t index);
const void *sp_get_object(const sp_value *value, const char *type);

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

/* Decode a complete nested literal using the host's concrete types. The
 * reader and its context expire when the enclosing parse_literal returns.
 * decode borrows type and json and returns one owned value or NULL.
 */
typedef struct sp_literal_reader {
	void *context;
	sp_value *(*decode)(void *context, const char *type, sp_settings json,
		sp_diagnostic *diagnostic);
} sp_literal_reader;

/* NONE accepts only values from other cards. JSON accepts a JSON value.
 * TEXT accepts a JSON string and is shown as text in the editor.
 */
typedef enum sp_literal_form {
	SP_LITERAL_NONE = 0,
	SP_LITERAL_JSON = 1,
	SP_LITERAL_TEXT = 2
} sp_literal_form;

/* Type names are composed of lowercase ASCII components separated by dots.
 * Each component starts with a letter and may contain digits, hyphens, and
 * underscores. The host rejects reserved names and conflicting descriptors.
 * parse_literal is NULL for NONE and required otherwise. It borrows the
 * encoded JSON and reader, performs no external I/O, and returns an owned
 * value of this type or NULL. It may report an error in diagnostic.
 */
typedef struct sp_type_descriptor {
	const char *name;
	sp_literal_form literal_form;
	sp_value *(*parse_literal)(sp_settings json,
		const sp_literal_reader *reader, sp_diagnostic *diagnostic);
} sp_type_descriptor;

/* Publish a non-NULL immutable object under a descriptor registered by
 * your module. Copies the name and transfers data ownership on success.
 * destroy is required and runs once when the last reference is released.
 * On failure, the caller retains ownership and NULL is returned.
 */
sp_value *sp_make_typed_object(const sp_type_descriptor *type, void *data,
	void (*destroy)(void *data));

/* An optional input receives NULL on absence. An omitted output is absent.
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

/* Action callbacks run synchronously on the thread calling the flow
 * operation. An action must not start threads, including through dependencies.
 */

/* Parse settings and inspect startup inputs here. Perform no external I/O.
 * The runner calls destroy on any state returned, including after failure.
 * Settings and startup inputs are borrowed until the call returns. A dynamic
 * binding appears as NULL. SP_STARTUP cards have only startup inputs.
 */
typedef sp_status (*sp_prepare)(void **state, sp_settings settings,
	const sp_value *const *inputs, size_t count, sp_diagnostic *diagnostic);

/* Acquire external resources after all graph validation has succeeded. */
typedef sp_status (*sp_open)(void *state, sp_diagnostic *diagnostic);

/* The runner retains emitted values on success. The caller keeps ownership
 * of its reference. Emit one non-NULL value per output at most once. Return
 * SP_ERROR if emit rejects a value. An error discards all
 * outputs from the invocation. Emit and its context expire on return.
 */
typedef sp_status (*sp_emit)(void *context, size_t port, const sp_value *value);

/* Borrow inputs for this call. Prefer simple algorithms and nonblocking
 * operations. Keep work and scratch space independent of backlog size.
 * A source poll must return promptly using available input. Never sleep
 * or wait for new input. Use small steps and bounded buffers.
 * SP_OK publishes one complete event. SP_IDLE emits nothing and may preserve
 * partial input in state. SP_END permanently exhausts the source. SP_ERROR
 * reports one source failure event. Other cards return SP_OK or SP_ERROR.
 * event_id is zero at startup and positive during a run.
 */
typedef sp_status (*sp_invoke)(void *state, uint64_t event_id,
	const sp_value *const *inputs, size_t count, sp_emit emit,
	void *context, sp_diagnostic *diagnostic);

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
typedef struct sp_host_v2 {
	uint32_t abi_version;
	void *context;
	sp_status (*add_action)(void *context, const sp_action *action);
} sp_host_v2;

typedef sp_status (*sp_register_fn)(const sp_host_v2 *host);

/* Entry point provided by an ABI v2 shared module. */
sp_status sp_register_v2(const sp_host_v2 *host);

/* The host borrows registered type and action descriptors until shutdown.
 * Adding the same type descriptor again succeeds. Return an error if any
 * descriptor is rejected. The table and its context expire on return.
 * The host discards a failed registration.
 */
typedef struct sp_host_v3 {
	uint32_t abi_version;
	void *context;
	sp_status (*add_action)(void *context, const sp_action *action);
	sp_status (*add_type)(void *context, const sp_type_descriptor *type);
} sp_host_v3;

typedef sp_status (*sp_register_fn_v3)(const sp_host_v3 *host);

/* Entry point provided by an ABI v3 shared module. */
sp_status sp_register_v3(const sp_host_v3 *host);

#ifdef __cplusplus
}
#endif
#endif
