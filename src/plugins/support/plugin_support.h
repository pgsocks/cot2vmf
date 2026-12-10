#ifndef STREAM_PIPELINE_PLUGIN_SUPPORT_H
#define STREAM_PIPELINE_PLUGIN_SUPPORT_H

#include <stream_pipeline/plugin.h>
#include <yyjson.h>

#define SP_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define SP_VALUE_LIMIT SP_VALUE_MAX_BYTES
#define SP_PORT_LIMIT 64u

/* Internal reference retention for framework-managed in-flow ownership. */
const sp_value *sp_internal_value_retain(const sp_value *value);
sp_value *sp_internal_make_sequence(const char *type,
	const sp_value *const *items, size_t count);
sp_value *sp_internal_make_sequence_class(const char *type,
	const sp_value *const *items, size_t count, size_t class_index);
size_t sp_internal_output_buffer_capacity(size_t port);
sp_value *sp_internal_octets_buffer_class(size_t capacity, size_t class_index,
	void **data);
bool sp_internal_octets_buffer_finish(sp_value *value, size_t size);
bool sp_literal_memory_required(const sp_value *value, size_t *total);
sp_value *sp_literal_copy_to_current_pool(const sp_value *value);
struct sp_literal_handlers {
	bool (*memory)(const sp_value *, size_t *);
	sp_value *(*copy)(const sp_value *);
};
sp_literal_handlers sp_literal_use_handlers(sp_literal_handlers handlers);

/* Helpers shared by the in-tree plug-in targets. */
sp_status sp_fail(sp_diagnostic *diag, const char *format, ...);
yyjson_doc *sp_parse(sp_settings settings);
const char *sp_string(yyjson_val *value);
sp_status sp_emit_owned(
	sp_emit emit, void *context, size_t port, sp_value *value);
yyjson_mut_val *sp_hex(yyjson_mut_doc *doc, const void *data, size_t size);
sp_status sp_register(
	const sp_host_v2 *host, const sp_action *actions, size_t count);
sp_status sp_register(
	const sp_host_v3 *host, const sp_action *actions, size_t count);

/* Adapt an existing one-output receive step. Reserve before reading. */
inline sp_status sp_produce_one(sp_invoke invoke, void *state,
	sp_event_writer *writer, sp_diagnostic *diag)
{
	struct publication {
		sp_event_writer *writer;
		sp_event_permit permit;
	} event = {writer, {}};
	if (!sp_event_try_reserve(writer, &event.permit))
		return SP_IDLE;
	auto emit = [](void *context, size_t port, const sp_value *value) {
		auto *event = static_cast<publication *>(context);
		return port == 0
			? sp_event_push(event->writer, event->permit, &value, 1)
			: SP_ERROR;
	};
	return invoke(state, 0, nullptr, 0, emit, &event, diag);
}

#endif
