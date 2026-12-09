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
#define SP_ABI_V4 4u
#define SP_MODULE_ENTRY_V4 "sp_register_v4"

/* Limits for byte payloads, type names, and nested sequences. */
#define SP_VALUE_MAX_BYTES (8u * 1024u * 1024u)
#define SP_TYPE_MAX_BYTES 31u
#define SP_VALUE_MAX_DEPTH 512u

/* Immutable, typed value. NULL is absence. An owned reference can outlive
 * a callback. Release every owned reference before unloading its module.
 */
typedef struct sp_value sp_value;

/* Allocate framework-owned bytes. Inside a flow callback memory comes
 * from the preallocated flow pool. Exhaustion returns NULL. Outside a flow
 * callback these helpers use the host allocator. Memory aligns to max_align_t.
 * Resize keeps the original allocation on failure. Deallocate accepts NULL.
 * Pointers must come from these helpers. A zero-sized allocation occupies
 * one byte and must be released. A string copy includes its terminating NUL.
 */
void *sp_allocate(size_t size);
void *sp_allocate_zeroed(size_t count, size_t size);
void *sp_resize(void *data, size_t size);
void sp_deallocate(void *data);
char *sp_copy_string(const char *text);

/* Calculate a worst-case arena bound for concurrently live allocations with
 * the stated total size and count, including headers and alignment padding.
 * Count zero-sized allocations as one byte. Returns false on overflow.
 */
bool sp_memory_required(size_t bytes, size_t allocations, size_t *required);

/* Worst-case framework-managed memory by action instance. Persistent bytes
 * cover allocations retained across callbacks. Scratch covers concurrent
 * allocations released within a callback. Output covers native storage
 * beyond the output type bounds, per invocation or per produced event.
 * Include allocator bookkeeping in each field (see sp_memory_required).
 */
typedef struct sp_action_memory {
	size_t persistent_bytes;
	size_t scratch_bytes;
	size_t output_bytes;
} sp_action_memory;

/* Size and alignment of one pool-backed object, excluding the value header.
 * Alignment is a power of two no greater than the alignment of max_align_t.
 */
typedef struct sp_type_memory {
	size_t size;
	size_t alignment;
} sp_type_memory;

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
 * items and NULL slots. T[N] uses a decimal length N matching count and
 * requires a present value of type T at every position. The legacy T[]
 * form accepts any count. items may be NULL for count zero. The item pointer
 * list must fit within SP_VALUE_MAX_BYTES. Nesting counts this sequence and
 * is bounded by SP_VALUE_MAX_DEPTH.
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
 * A T[] input descriptor accepts exact T[N] lengths in version 3 flows.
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

/* A permit reserves one pending event slot. Its fields are opaque. Permits
 * are valid only during the poll that granted them. */
typedef struct sp_event_permit {
	size_t slot;
	uint64_t serial;
} sp_event_permit;

/* The callback borrows this writer. Use the functions below to access it. */
typedef struct sp_event_writer {
	void *context;
	bool (*reserve)(void *context, sp_event_permit *permit);
	sp_status (*push)(void *context, sp_event_permit permit,
		const sp_value *const *values, size_t count);
} sp_event_writer;

/* Reserve before obtaining or constructing the next event. A false result
 * leaves permit invalid and signals that no slot is available. */
static inline bool sp_event_try_reserve(
	sp_event_writer *writer, sp_event_permit *permit)
{
	if (!permit)
		return false;
	permit->slot = 0;
	permit->serial = 0;
	return writer && writer->reserve(writer->context, permit);
}

/* Transfer one event to the queue by retaining its output values. Supply
 * one slot per declared output in declaration order, with NULL for absence.
 * A successful push consumes the permit. The caller keeps its references.
 * Push with a stale/reused permit or an invalid output returns SP_ERROR.
 * Unused permits are returned automatically when the poll returns. */
static inline sp_status sp_event_push(sp_event_writer *writer,
	sp_event_permit permit, const sp_value *const *values, size_t count)
{
	return writer ? writer->push(writer->context, permit, values, count)
		      : SP_ERROR;
}

/* Bound work, scratch memory, and the number of events per poll independently
 * of the backlog and queue capacity. Save partial progress and yield when
 * the budget or available queue space is exhausted. Use nonblocking I/O.
 * Root producers have no inputs and parent_event is zero.
 * Child producers receive one parent's inputs on every poll. first is true
 * on the first call for that activation. SP_OK requires a nonempty batch.
 * SP_END closes this activation and can publish its final batch. SP_IDLE
 * publishes nothing and permits another poll. SP_ERROR discards the batch,
 * reports a failed event and closes a child activation. A root remains live.
 */
typedef sp_status (*sp_produce)(void *state, uint64_t parent_event, bool first,
	const sp_value *const *inputs, size_t count, sp_event_writer *writer,
	sp_diagnostic *diagnostic);

/* Release per-activation resources after a terminal result or cancellation.
 * Prepared state remains valid until action.destroy. */
typedef void (*sp_producer_reset)(void *state);

/* The action metadata declares the output tuple. Leave action.invoke NULL.
 * SP_SOURCE marks a root producer. Other producers start on a parent event
 * and send outputs to a child event domain. poll and outputs are required. */
typedef struct sp_producer {
	sp_action action;
	sp_produce poll;
	sp_producer_reset reset;
} sp_producer;

/* Registration borrows descriptors for the lifetime of the module. Check
 * abi_version before using any callback. */
typedef struct sp_host_v4 {
	uint32_t abi_version;
	void *context;
	sp_status (*add_action)(void *context, const sp_action *action);
	sp_status (*add_type)(void *context, const sp_type_descriptor *type);
	sp_status (*add_producer)(void *context, const sp_producer *producer);
	sp_status (*add_action_memory)(void *context, const sp_action *action,
		const sp_action_memory *memory);
	sp_status (*add_type_memory)(void *context,
		const sp_type_descriptor *type, const sp_type_memory *memory);
} sp_host_v4;

typedef sp_status (*sp_register_fn_v4)(const sp_host_v4 *host);

/* Entry point provided by an ABI v4 shared module. */
sp_status sp_register_v4(const sp_host_v4 *host);

#ifdef __cplusplus
}
#endif
#endif
