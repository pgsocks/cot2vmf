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
#define SP_ABI_V5 5u
#define SP_MODULE_ENTRY_V5 "sp_register_v5"
#define SP_SUBCARD_ABI_V1 1u
#define SP_SUBCARD_MODULE_ENTRY_V1 "sp_register_subcards_v1"
#define SP_ALLOCATION_CLASS_LIMIT 32u

/* Default limits used by existing cards, type names, and nesting. */
#define SP_VALUE_MAX_BYTES (8u * 1024u * 1024u)
#define SP_TYPE_MAX_BYTES 31u
#define SP_TYPE_EXPRESSION_MAX_BYTES 1023u
#define SP_VALUE_MAX_DEPTH 512u

/* Immutable, typed value. NULL is absence. An owned reference can outlive
 * a callback. Release every owned reference before unloading its module.
 */
typedef struct sp_value sp_value;

/* Immutable producer-owned data shared by one or more event values. */
typedef struct sp_backing sp_backing;

/* Transfer data to a shared backing on success. On failure the caller
 * retains ownership. The destructor runs once after the final reference is
 * released, which may occur on a different thread. The destructor's loaded
 * shared module is kept resident until it returns. Creation fails if the
 * destructor cannot be associated with the executable or a loaded module.
 * Backing storage itself uses the flow pool when called from a flow callback;
 * data storage remains external to it.
 */
sp_backing *sp_backing_create(void *data, void (*destroy)(void *data));
/* Class variant has the same ownership contract and uses a registered
 * allocation class for its wrapper. */
sp_backing *sp_backing_create_class(void *data, void (*destroy)(void *data),
	size_t class_index);
/* Raw allocation sizes for declaring fixed allocation classes. The backed
 * object size returns zero if adding the payload would overflow. */
size_t sp_backing_allocation_size(void);
size_t sp_backed_object_allocation_size(size_t payload_size);
sp_backing *sp_backing_retain(sp_backing *backing);
/* Test whether the caller holds the only reference to this handle. Pass
 * an owned reference, or NULL (false). A producer that owns the original
 * backing can poll this after publishing to wait for every view and
 * delegate to be released. Safe alongside releases on other threads.
 */
bool sp_backing_is_unique(const sp_backing *backing);
void sp_backing_release(sp_backing *backing);
bool sp_backing_memory_required(size_t count, size_t *required);

/* Allocate framework-owned bytes. Inside a flow callback memory comes
 * from the preallocated flow pool. Exhaustion returns NULL. Outside a flow
 * callback these helpers use the host allocator. Memory aligns to max_align_t.
 * Resize keeps the original allocation on failure. Deallocate accepts NULL.
 * Pointers must come from these helpers. A zero-sized allocation occupies
 * one byte and must be released. A string copy includes its terminating NUL.
 */
void *sp_allocate(size_t size);
/* Allocate from one of this action's registered fixed allocation classes.
 * Returns NULL if no slot is free, the size is too large, or no action
 * callback is active. Release the allocation with sp_deallocate.
 */
void *sp_allocate_class(size_t class_index, size_t size);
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

/* Raw allocation size for a value with extra payload bytes, or zero on
 * overflow. Byte values require one extra byte for their trailing NUL.
 */
size_t sp_value_allocation_size(size_t payload_bytes);
/* These constructors use the given registered fixed allocation class. */
sp_value *sp_make_bool_class(bool value, size_t class_index);
sp_value *sp_make_i64_class(int64_t value, size_t class_index);
sp_value *sp_make_u64_class(uint64_t value, size_t class_index);
sp_value *sp_make_f64_class(double value, size_t class_index);
sp_value *sp_make_text_class(const char *data, size_t size,
	size_t class_index);
sp_value *sp_make_octets_class(const void *data, size_t size,
	size_t class_index);
sp_value *sp_make_bits_class(const void *data, size_t count,
	size_t class_index);

/* Tuple and Optional constructors retain immutable members on success.
 * The supplied type is the full concrete signature, e.g. "tuple<u64,text>"
 * or "optional<u64>". All tuple positions require a matching present value.
 * For an Optional, pass NULL for None. sp_get_count returns zero for None
 * and one for Some; sp_get_item borrows the item. Failure returns NULL
 * without changing ownership. Class constructors accept in-pool members.
 */
sp_value *sp_make_tuple(const char *type, const sp_value *const *items,
	size_t count);
sp_value *sp_make_tuple_class(const char *type, const sp_value *const *items,
	size_t count, size_t class_index);
sp_value *sp_make_optional(const char *type, const sp_value *item);
sp_value *sp_make_optional_class(const char *type, const sp_value *item,
	size_t class_index);
/* Wrapper allocation class size for a concrete tuple or optional type.
 * Member storage is reserved separately. Invalid types return zero. */
size_t sp_composite_allocation_size(const char *type);

/* Copy a typed list and its members. T[N] requires exactly N matching
 * members. Legacy T[] accepts any count. items may be NULL for count zero.
 * Copies live in host storage; unsupported backed members cause failure.
 */
sp_value *sp_make_sequence(
	const char *type, const sp_value *const *items, size_t count);

/* Deep-copy a sequence and its members into fixed classes of the current
 * action. Nested sequences use sequence_class; scalar, byte and inline
 * members use value_class; each active sequence uses scratch_class for its
 * temporary pointer table. Register enough slots and capacity for the full
 * bounded tree. Backed and opaque members are unsupported and fail. */
sp_value *sp_make_sequence_class_copy(const char *type,
	const sp_value *const *items, size_t count, size_t sequence_class,
	size_t value_class, size_t scratch_class);
/* Publish a non-NULL immutable object under a type shared by producer and
 * consumer. Type names must have at least two dot-separated components,
 * each starting with a lowercase ASCII letter and containing lowercase
 * ASCII letters, digits, hyphens, and underscores.
 * Copies type and transfers data ownership only on success. destroy is
 * required and runs once when the last reference is released.
 */
sp_value *sp_make_object(
	const char *type, void *data, void (*destroy)(void *data));

/* Release one owned value. The final release invokes any object destructor
 * on the releasing thread. NULL is harmless. */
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

/* Return an independent host-allocated copy of a scalar, byte value,
 * sequence, or copyable object. Backed objects, unsupported objects, invalid
 * values, and allocation failure return NULL. Release the result with
 * sp_value_release. The input must remain valid for the duration of the call.
 */
sp_value *sp_value_copy(const sp_value *value);

/* Copy the bytes of a text, octets, or bits value into caller-owned storage.
 * On success, *size receives the number of bytes copied. If capacity is too
 * small, return false and set *size to the required capacity without writing
 * the buffer. Passing NULL with zero capacity queries the required capacity.
 * The value must remain valid during the call. A wrong type or NULL size
 * pointer returns false.
 */
bool sp_copy_span(const sp_value *value, void *buffer, size_t capacity,
	size_t *size);

/* Borrow the value's byte storage without copying. The pointer becomes
 * invalid when the value or its underlying pipeline storage is reclaimed.
 * The caller is responsible for keeping the value alive during access.
 */
sp_span sp_unsafe_get_span(const sp_value *value);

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

/* Build one contiguous text or octets value using the flow's shared byte
 * budget. The builder and finished value use one slot from class_index,
 * sized with sp_buffer_value_allocation_size(). Build from the opted-in
 * action's event invocation or producer poll. A builder may survive
 * between polls of the same action. Abort it on reset or destruction.
 */
typedef struct sp_buffer_builder sp_buffer_builder;
size_t sp_buffer_value_allocation_size(void);
/* Returns SP_IDLE if another action is building a value or a previous root
 * still owns shared bytes. On SP_OK the caller owns *out. A single action
 * may have one unfinished builder. */
sp_status sp_buffer_begin(const char *type, size_t class_index,
	sp_buffer_builder **out, sp_diagnostic *diag);
/* Reserve an exact writable capacity before consuming input, then commit
 * the number of bytes actually written (possibly zero). Only one reserve
 * may be outstanding. The returned pointer expires upon commit or abort.
 * Invalid UTF-8 and capacity exhaustion are event errors. Abort after error.
 */
sp_status sp_buffer_reserve(sp_buffer_builder *builder, size_t bytes,
	uint8_t **out, sp_diagnostic *diag);
/* For input whose remaining size is unknown, grant up to maximum bytes.
 * On success commit at most *capacity. If requesting bytes returns zero
 * capacity, a source that sees EOF commits zero and finishes. If it sees
 * another byte, it aborts and fails the oversized event. */
sp_status sp_buffer_reserve_up_to(sp_buffer_builder *builder, size_t maximum,
	uint8_t **out, size_t *capacity, sp_diagnostic *diag);
sp_status sp_buffer_commit(sp_buffer_builder *builder, size_t used,
	sp_diagnostic *diag);
/* On success finish consumes the builder and returns one owned value.
 * On failure the caller still owns the builder. */
sp_status sp_buffer_finish(sp_buffer_builder *builder, sp_value **out,
	sp_diagnostic *diag);
void sp_buffer_abort(sp_buffer_builder *builder);
bool sp_value_is_buffered(const sp_value *value);
/* One-shot copy for an already available span. Cast reuses immutable
 * buffered storage, or copies ordinary byte values to the shared buffer.
 * Return one owned value or NULL with a diagnostic. */
sp_value *sp_buffer_copy_bytes(const char *type, const void *data, size_t size,
	size_t class_index, sp_diagnostic *diag);
sp_value *sp_buffer_cast_class(const sp_value *input, const char *type,
	size_t class_index, sp_diagnostic *diag);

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

/* Copy one self-contained, pointer-free object into framework-owned storage.
 * memory describes this instance's complete payload and alignment. Its
 * payload must include at least the registered type's fixed-size portion
 * and fit the producing card's planned output bound. The bytes require no
 * destructor. Returns an owned value or NULL. Object access borrows the
 * copied bytes.
 */
sp_value *sp_make_inline_object(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data);
/* Class variant allocates the inline object in a fixed allocation class. */
sp_value *sp_make_inline_object_class(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data, size_t class_index);

/* Copy bounded event data inline and retain shared immutable backing. On
 * failure no reference is acquired. The caller releases its own backing
 * reference after creating its events. The inline data must be pointer-free.
 */
sp_value *sp_make_backed_object(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data, sp_backing *backing);
/* Class variant allocates the event value from a registered fixed class. */
sp_value *sp_make_backed_object_class(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data, sp_backing *backing,
	size_t class_index);

/* Borrow external backing data while value remains valid. The producer must
 * treat the returned object as immutable. Do not retain the pointer after
 * the value is released or the framework reclaims its event storage.
 */
const void *sp_unsafe_get_backing(const sp_value *value, const char *type);
/* Borrow the backing handle while value remains valid. Retaining it can pin
 * pipeline storage and exhaust fixed slots. Do not release this borrowed
 * reference; copy needed fields to independent storage instead. */
sp_backing *sp_unsafe_get_backing_handle(
	const sp_value *value, const char *type);

/* Create a typed object with an independent-copy callback. The callback
 * returns newly owned object data or NULL. Its result must be independent
 * of the original and compatible with destroy. Copying runs outside the
 * pipeline pool. Both callbacks must remain loaded while values exist.
 * On constructor failure the caller retains ownership of data.
 */
sp_value *sp_make_copyable_object(const sp_type_descriptor *type, void *data,
	void (*destroy)(void *data), void *(*copy)(const void *data));

/* An SP_OPTIONAL input of type T receives a borrowed T or NULL.
 * An SP_OPTIONAL output of type T publishes optional<T>. Omitting that
 * output produces None. To publish an optional<T> explicitly, declare
 * that type without the SP_OPTIONAL flag.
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
 * of its reference. Emit each required output once on success and each
 * optional output at most once. Return SP_ERROR if emit rejects a value.
 * An error discards all outputs from the invocation. Emit and its context
 * expire on return.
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
 * one value per declared output in declaration order. For a legacy
 * SP_OPTIONAL output, NULL publishes None and a T publishes Some(T).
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

/* A finite bound counts value payload bytes, excluding the value header.
 * An unbounded value has bounded set to false and bytes set to zero.
 */
typedef struct sp_value_bound {
	bool bounded;
	size_t bytes;
	/* Optional bound on the logical content of a backed value. */
	bool content_bounded;
	size_t content_bytes;
} sp_value_bound;

/* Use these functions inside a v5 memory plan. A buffered text or octets
 * output shares one byte budget with other live values in this flow.
 * Declare the output and use the returned capacity as its maximum size.
 * A JSON view may propagate the buffered policy to downstream plans while
 * retaining its normal finite descriptor and logical content bounds.
 * Calling these functions outside a plan returns false or zero.
 */
bool sp_plan_input_buffered(size_t port);
size_t sp_plan_buffered_output(size_t port);
/* During an action callback, test whether this text or octets output was
 * planned to use the shared buffer. Returns false outside such a callback.
 */
bool sp_output_is_buffered(size_t port);

/* Optional lifetime declarations for a v5 memory plan. An invalid index
 * or conflicting declaration returns false and invalidates the plan.
 * Repeating the same declaration succeeds. Outside a plan these helpers
 * return false.
 *
 * Scratch allocations must be released before the allocating callback
 * returns, including on failure. The class's per_event_count bounds the
 * number of allocations live together in one callback.
 */
bool sp_plan_callback_scratch(size_t class_index);
/* This class serves only a fresh value on one output port per invocation.
 * The action releases its own references before returning. It must never
 * retain or publish the class storage through another value or port.
 */
bool sp_plan_fresh_output(size_t class_index, size_t port);
/* Every use of this input ends when the callback returns. Neither the
 * value nor data reachable through it can be retained, forwarded in an
 * output, or kept by an SDK or by the action's state.
 */
bool sp_plan_borrowed_input(size_t port);
/* The output at output_path comes from the input at input_path. Paths
 * contain zero-based tuple/optional member digits (0..2), '*' for any
 * list element, or are empty for the whole value. A list element bound
 * covers every element that may appear there. Declare every possible
 * forwarding route for this input. All other references to it must
 * expire with the callback.
 * Multiple possible sources for a single output path are permitted.
 * Both paths must resolve to the same concrete type. */
bool sp_plan_forward_member(size_t output, const char *output_path,
	size_t input, const char *input_path);

/* Plan memory without external I/O or side effects. Types and bounds are
 * borrowed for the call. Write one bound per resolved output and the
 * complete action memory requirement. Return SP_ERROR on invalid settings
 * or arithmetic overflow. */
typedef sp_status (*sp_plan_memory)(sp_settings settings,
	const char *const *input_types, const sp_value_bound *inputs,
	size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diagnostic);

/* Use the sole output's bound to size a value allocation, including its
 * header and trailing byte. Requires one output with a finite bound.
 */
#define SP_ALLOCATION_CLASS_OUTPUT SIZE_MAX
/* Use the action's planned persistent byte bound as the class capacity. */
#define SP_ALLOCATION_CLASS_PERSISTENT (SIZE_MAX - 1)
/* Use a specific output's bound; index must be less than 64. */
#define SP_ALLOCATION_CLASS_OUTPUT_AT(index) (SIZE_MAX - 2 - (index))
/* Use the action's planned output byte bound as the class capacity. */
#define SP_ALLOCATION_CLASS_OUTPUT_MEMORY (SIZE_MAX - 66)
/* Use the action's planned scratch byte bound as the class capacity. */
#define SP_ALLOCATION_CLASS_SCRATCH (SIZE_MAX - 67)
/* Supply this class's raw byte capacity in the action's memory plan.
 * Each planned class requires one positive size. Repeating the same
 * declaration succeeds. Conflicting or invalid declarations fail the plan.
 */
#define SP_ALLOCATION_CLASS_PLANNED (SIZE_MAX - 68)
bool sp_plan_class_size(size_t class_index, size_t bytes);
/* Derive per_event_count from a bounded pointer-array output. */
#define SP_ALLOCATION_COUNT_OUTPUT_ITEMS SIZE_MAX

/* Fixed-size allocations for one action. `persistent_count` reserves slots
 * for state; `per_event_count` reserves slots for each potentially active
 * event. Classes and their order must stay valid for the module lifetime.
 */
typedef struct sp_allocation_class {
	size_t size;
	size_t persistent_count;
	size_t per_event_count;
} sp_allocation_class;

typedef struct sp_host_v5 {
	uint32_t abi_version;
	void *context;
	sp_status (*add_action)(void *context, const sp_action *action);
	sp_status (*add_type)(void *context, const sp_type_descriptor *type);
	sp_status (*add_producer)(void *context, const sp_producer *producer);
	sp_status (*add_action_memory)(void *context, const sp_action *action,
		const sp_action_memory *memory);
	sp_status (*add_type_memory)(void *context,
		const sp_type_descriptor *type, const sp_type_memory *memory);
	sp_status (*add_memory_plan)(void *context, const sp_action *action,
		sp_plan_memory plan);
	sp_status (*add_allocation_classes)(void *context,
		const sp_action *action, const sp_allocation_class *classes,
		size_t count);
	/* Require every published output to use this action's fixed classes.
	 * Foreign values are rejected; copy them with class constructors before
	 * publication. */
	sp_status (*require_class_outputs)(void *context,
		const sp_action *action);
	/* Pin a backing destructor's module during registration so producers
	 * can create and release backing values without dynamic-loader work. */
	sp_status (*add_backing_destructor)(void *context,
		void (*destroy)(void *data));
	/* Reject non-class pool allocations during every action callback.
	 * Forwarding an existing in-pool input is permitted when class outputs
	 * are not required. A foreign value that needs copying is rejected. */
	sp_status (*require_class_allocations)(void *context,
		const sp_action *action);
} sp_host_v5;

typedef sp_status (*sp_register_fn_v5)(const sp_host_v5 *host);
sp_status sp_register_v5(const sp_host_v5 *host);

/* FORM presents declared settings and inputs. VMF_LAYOUT is the host's
 * schema editor for the built-in VMF Message action.
 */
typedef enum sp_subcard_editor {
	SP_SUBCARD_FORM,
	SP_SUBCARD_VMF_LAYOUT
} sp_subcard_editor;

/* An editor view of an action registered in the same transaction. An id
 * is unique within the action and matches [a-z][a-z0-9_-]{0,62}. The
 * label is nonempty. Settings and inputs are ordered arrays of declared
 * names. A setting or input can belong to only one view. A NULL array
 * must have a zero count. The descriptor and referenced data must remain
 * valid for the lifetime of the runtime, including its compiled flows.
 */
typedef struct sp_subcard {
	const char *action;
	const char *id;
	const char *label;
	sp_subcard_editor editor;
	const char *const *settings;
	size_t setting_count;
	const char *const *inputs;
	size_t input_count;
} sp_subcard;

/* Check abi_version before use. The host and context expire when the
 * entry returns. The runtime rolls back the entire module registration
 * if the entry fails or the host rejects any sub-card descriptor.
 */
typedef struct sp_host_subcards_v1 {
	uint32_t abi_version;
	void *context;
	sp_status (*add_subcard)(void *context, const sp_subcard *subcard);
} sp_host_subcards_v1;

typedef sp_status (*sp_register_subcards_fn_v1)(
	const sp_host_subcards_v1 *host);

/* Optional shared module entry point, called after action registration. */
sp_status sp_register_subcards_v1(const sp_host_subcards_v1 *host);

#ifdef __cplusplus
}
#endif
#endif
