#include "json_value.h"
#include "plugin_support.h"

#include <stream_pipeline/json_plugin.h>

#include <stdlib.h>
#include <string.h>

static sp_status parse_json(const sp_value *const *in, sp_emit emit,
	void *context, sp_diagnostic *diag, bool fixed_class)
{
	sp_span text = sp_get_span(in[0]);
	yyjson_doc *json =
		text.data
			? yyjson_read(reinterpret_cast<const char *>(text.data),
				  text.size, 0)
			: nullptr;
	if (!json)
		return sp_fail(diag, "invalid JSON");
	sp_value *value = fixed_class ? sp_json_from_doc_class(json, 0, 1) :
		sp_json_from_doc(json);
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status parse(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return parse_json(in, emit, context, diag, false);
}

static sp_status parse_v5(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return parse_json(in, emit, context, diag, true);
}

static char *copy_setting(const char *text, bool fixed_class)
{
	if (!fixed_class)
		return sp_copy_string(text);
	size_t size = strlen(text) + 1;
	auto *copy = static_cast<char *>(sp_allocate_class(1, size));
	if (copy)
		memcpy(copy, text, size);
	return copy;
}

static sp_status prepare_pointer_value(void **state, sp_settings settings,
	sp_diagnostic *diag, bool fixed_class)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *ptr =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "pointer"));
	bool valid = ptr && (!*ptr || *ptr == '/');
	for (const char *p = ptr; valid && *p; ++p)
		if (*p == '~')
			valid = *++p == '0' || *p == '1';
	if (valid)
		*state = copy_setting(ptr, fixed_class);
	yyjson_doc_free(doc);
	return *state ? SP_OK : sp_fail(diag, "invalid JSON Pointer");
}

static sp_status prepare_pointer(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return prepare_pointer_value(state, settings, diag, false);
}

static sp_status prepare_pointer_v5(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return prepare_pointer_value(state, settings, diag, true);
}

static sp_status select_value(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	yyjson_val *value = yyjson_ptr_get(
		sp_get_json(in[0]), static_cast<const char *>(state));
	return value ? sp_emit_owned(
			       emit, context, 0, sp_json_child(in[0], value))
		     : SP_OK;
}

static sp_status select_value_v5(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *)
{
	yyjson_val *value = yyjson_ptr_get(
		sp_get_json(in[0]), static_cast<const char *>(state));
	return value ? sp_emit_owned(emit, context, 0,
		sp_json_child_class(in[0], value, 0)) : SP_OK;
}

static sp_status prepare_scalar_value(void **state, sp_settings settings,
	sp_diagnostic *diag, bool fixed_class)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *type =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "type"));
	bool supported = sp_json_scalar_type(type) != SP_JSON_NOT_SCALAR;
	if (supported)
		*state = copy_setting(type, fixed_class);
	yyjson_doc_free(doc);
	if (!supported)
		return sp_fail(diag, "JSON scalar expects bool, text, i64, u64, or f64");
	return *state ? SP_OK : sp_fail(diag, "could not allocate scalar state");
}

static sp_status prepare_scalar(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return prepare_scalar_value(state, settings, diag, false);
}

static sp_status prepare_scalar_v5(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	return prepare_scalar_value(state, settings, diag, true);
}

/* A missing required input is skipped by the runner. JSON null is a value. */
static sp_status extract_scalar(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	const char *type = static_cast<const char *>(state);
	sp_value *value = sp_json_to_scalar(sp_json_scalar_type(type),
		sp_get_json(in[0]));
	if (!value)
		return sp_fail(diag, "cannot extract JSON scalar as %s", type);
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status extract_scalar_v5(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	const char *type = static_cast<const char *>(state);
	yyjson_val *scalar = sp_get_json(in[0]);
	if (sp_output_is_buffered(0) && yyjson_is_str(scalar)) {
		sp_value *value = sp_buffer_copy_bytes("text",
			yyjson_get_str(scalar), yyjson_get_len(scalar), 0, diag);
		return sp_emit_owned(emit, context, 0, value);
	}
	sp_value *value = sp_json_to_scalar_class(sp_json_scalar_type(type),
		scalar, 0);
	if (!value)
		return sp_fail(diag, "cannot extract JSON scalar as %s", type);
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status serialize(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	size_t size;
	char *json = yyjson_val_write(sp_get_json(in[0]), 0, &size);
	if (!json)
		return SP_ERROR;
	sp_value *text = sp_make_text(json, size);
	free(json);
	return sp_emit_owned(emit, context, 0, text);
}

static bool serialize_limit(sp_settings settings, size_t *limit, bool *present)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *value =
	        yyjson_obj_get(yyjson_doc_get_root(doc), "max_bytes");
	*present = value != nullptr;
	bool valid = !value || (yyjson_is_uint(value) &&
		yyjson_get_uint(value) < SIZE_MAX);
	*limit = value && valid ? static_cast<size_t>(yyjson_get_uint(value))
	                        : SIZE_MAX;
	yyjson_doc_free(doc);
	return valid;
}

static sp_status prepare_serialize_v5(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	size_t limit = 0;
	bool present = false;
	if (!serialize_limit(settings, &limit, &present))
		return sp_fail(diag, "invalid JSON serialization max_bytes");
	auto *stored =
	        static_cast<size_t *>(sp_allocate_class(1, sizeof(size_t)));
	if (!stored)
		return sp_fail(diag,
		               "could not allocate JSON serialization state");
	*stored = limit;
	*state = stored;
	return SP_OK;
}

static sp_status serialize_v5(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	size_t size;
	char *json = yyjson_val_write(sp_get_json(in[0]), 0, &size);
	if (!json)
		return SP_ERROR;
	if (size > *static_cast<size_t *>(state)) {
		free(json);
		return sp_fail(diag, "JSON serialization exceeds max_bytes");
	}
	sp_value *text = sp_output_is_buffered(0) ?
		sp_buffer_copy_bytes("text", json, size, 0, diag) :
		sp_make_text_class(json, size, 0);
	free(json);
	return sp_emit_owned(emit, context, 0, text);
}

struct array_cursor {
	yyjson_arr_iter iterator;
	uint64_t index;
};

static sp_status prepare_array(void **state, sp_settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	*state = sp_allocate_zeroed(1, sizeof(array_cursor));
	return *state ? SP_OK
		      : sp_fail(diag, "could not allocate array cursor");
}

static sp_status prepare_array_v5(void **state, sp_settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	*state = sp_allocate_class(2, sizeof(array_cursor));
	if (!*state)
		return sp_fail(diag, "could not allocate array cursor");
	memset(*state, 0, sizeof(array_cursor));
	return SP_OK;
}

static sp_status produce_array_items(void *state, bool first,
	const sp_value *const *in, size_t, sp_event_writer *writer,
	sp_diagnostic *diag, bool fixed_class)
{
	static constexpr size_t items_per_poll = 16;
	auto *cursor = static_cast<array_cursor *>(state);
	if (first) {
		yyjson_val *array = sp_get_json(in[0]);
		if (!yyjson_arr_iter_init(array, &cursor->iterator))
			return sp_fail(diag, "expected JSON array");
		cursor->index = 0;
	}
	for (size_t emitted = 0; emitted < items_per_poll &&
	     yyjson_arr_iter_has_next(&cursor->iterator); ++emitted) {
		sp_event_permit permit;
		if (!sp_event_try_reserve(writer, &permit))
			return emitted ? SP_OK : SP_IDLE;
		yyjson_val *item = yyjson_arr_iter_next(&cursor->iterator);
		sp_value *value = fixed_class ?
			sp_json_child_class(in[0], item, 0) :
			sp_json_child(in[0], item);
		sp_value *index = fixed_class ?
			sp_make_u64_class(cursor->index, 1) :
			sp_make_u64(cursor->index);
		const sp_value *outputs[] = {value, index};
		bool sent = value && index && sp_event_push(writer, permit,
			outputs, SP_COUNT(outputs)) == SP_OK;
		sp_value_release(index);
		sp_value_release(value);
		if (!sent)
			return sp_fail(diag, "could not publish array item");
		++cursor->index;
	}
	return yyjson_arr_iter_has_next(&cursor->iterator) ? SP_OK : SP_END;
}

static sp_status array_items(void *state, uint64_t, bool first,
	const sp_value *const *in, size_t count, sp_event_writer *writer,
	sp_diagnostic *diag)
{
	return produce_array_items(state, first, in, count, writer, diag,
	                           false);
}

static sp_status array_items_v5(void *state, uint64_t, bool first,
	const sp_value *const *in, size_t count, sp_event_writer *writer,
	sp_diagnostic *diag)
{
	return produce_array_items(state, first, in, count, writer, diag, true);
}

static const sp_port json[] = {{"value", "json", 0}};
static const sp_port selected[] = {{"value", "json", SP_OPTIONAL}};
static const sp_port text[] = {{"text", "text", 0}};
static const sp_port scalar[] = {{"value", "$type", 0}};
static const sp_setting pointer[] = {{"pointer", "text", 1}};
static const sp_setting scalar_type[] = {{"type", "text", 1}};
static const sp_port array_item[] = {
	{"value", "json", 0}, {"index", "u64", 0}};
static const sp_producer array_producer = {
	{"json.array-items", "JSON Array Items", json, 1, array_item,
		SP_COUNT(array_item), nullptr, 0, 0, prepare_array, nullptr,
		nullptr, sp_deallocate},
	array_items, nullptr};
static const sp_action actions[] = {
	{"json.parse", "Parse JSON", text, 1, json, 1, nullptr, 0, 0, nullptr,
		nullptr, parse, nullptr},
	{"json.select", "Select JSON", json, 1, selected, 1, pointer, 1, 0,
		prepare_pointer, nullptr, select_value, sp_deallocate},
	{"json.scalar", "Extract JSON Scalar", json, 1, scalar, 1,
		scalar_type, 1, 0, prepare_scalar, nullptr, extract_scalar,
		sp_deallocate},
	{"json.serialize", "Serialize JSON", json, 1, text, 1, nullptr, 0, 0,
		nullptr, nullptr, serialize, nullptr}};

#ifdef SP_SHARED_MODULE
extern "C" __attribute__((visibility("default"))) sp_status sp_register_v4(
	const sp_host_v4 *host)
#else
sp_status sp_json_register_v4(const sp_host_v4 *host)
#endif
{
	if (sp_json_register_type_v4(host) != SP_OK)
		return SP_ERROR;
	static const sp_action_memory memory[] = {
		{0, 0, 1024}, {SP_VALUE_MAX_BYTES + 1u, 0, 1024},
		{64, 0, SP_VALUE_MAX_BYTES + 1024u},
		{0, 0, SP_VALUE_MAX_BYTES + 1024u}};
	static const sp_action_memory cursor = {sizeof(array_cursor), 0, 1024};
	for (size_t i = 0; i < SP_COUNT(actions); ++i) {
		const sp_action *action = actions + i;
		if (host->add_action(host->context, action) != SP_OK)
			return SP_ERROR;
		if (host->add_action_memory(host->context, action, memory + i)
			!= SP_OK)
			return SP_ERROR;
	}
	return host->add_producer(host->context, &array_producer) == SP_OK
		? host->add_action_memory(
			host->context, &array_producer.action, &cursor)
		: SP_ERROR;
}

#ifdef SP_SHARED_MODULE
extern "C" __attribute__((visibility("default"))) sp_status sp_register_v3(
	const sp_host_v3 *host)
#else
sp_status sp_json_register_v3(const sp_host_v3 *host)
#endif
{
	if (sp_json_register_type(host) != SP_OK)
		return SP_ERROR;
	return sp_register(host, actions, SP_COUNT(actions));
}

#ifdef SP_SHARED_MODULE
extern "C" __attribute__((visibility("default"))) sp_status sp_register_v2(
	const sp_host_v2 *host)
#else
sp_status sp_json_register_v2(const sp_host_v2 *host)
#endif
{
	return sp_register(host, actions, SP_COUNT(actions));
}

static const sp_producer array_producer_v5 = {
	{"json.array-items", "JSON Array Items", json, 1, array_item,
		SP_COUNT(array_item), nullptr, 0, 0, prepare_array_v5, nullptr,
		nullptr, sp_deallocate},
	array_items_v5, nullptr};
static const sp_setting serialization_settings[] = {{"max_bytes", "u64", 0}};
static const sp_action actions_v5[] = {
	{"json.parse", "Parse JSON", text, 1, json, 1, nullptr, 0, 0, nullptr,
		nullptr, parse_v5, nullptr},
	{"json.select", "Select JSON", json, 1, selected, 1, pointer, 1, 0,
		prepare_pointer_v5, nullptr, select_value_v5, sp_deallocate},
	{"json.scalar", "Extract JSON Scalar", json, 1, scalar, 1, scalar_type,
		1, 0, prepare_scalar_v5, nullptr, extract_scalar_v5,
		sp_deallocate},
	{"json.serialize", "Serialize JSON", json, 1, text, 1,
		serialization_settings, 1, 0, prepare_serialize_v5, nullptr,
		serialize_v5, sp_deallocate}};

static sp_status plan_json_parse(sp_settings, const char *const *,
	const sp_value_bound *inputs, size_t count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (count != 1 || output_count != 1)
		return sp_fail(diag, "invalid JSON parse ports");
	if ((!inputs[0].bounded || sp_plan_input_buffered(0)) &&
		!sp_plan_buffered_output(0))
		return sp_fail(diag, "JSON parse requires a finite text bound");
	if (inputs[0].bytes > SIZE_MAX / 2u)
		return sp_fail(diag, "JSON document bound exceeds limits");
	*memory = {};
	outputs[0] = {true, sp_json_view_size(), inputs[0].bounded,
		inputs[0].bytes * 2u};
	return SP_OK;
}

static sp_status plan_json_view(sp_settings settings, const char *const *,
	const sp_value_bound *inputs, size_t count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (count != 1 || (output_count != 1 && output_count != 2))
		return sp_fail(diag, "invalid JSON view ports");
	if ((!inputs[0].content_bounded || sp_plan_input_buffered(0)) &&
		!sp_plan_buffered_output(0))
		return sp_fail(diag,
		               "JSON view requires a finite document bound");
	*memory = {};
	if (output_count == 1) {
		if (settings.size == SIZE_MAX ||
			!sp_memory_required(settings.size + 1, 1,
				&memory->persistent_bytes))
			return sp_fail(diag,
			               "JSON pointer state exceeds limits");
	} else {
		if (!sp_memory_required(sizeof(array_cursor), 1,
			&memory->persistent_bytes))
			return sp_fail(diag,
			               "JSON cursor state exceeds limits");
		outputs[1] = {true, 0, false, 0};
	}
	outputs[0] = {true, sp_json_view_size(), inputs[0].content_bounded,
		inputs[0].content_bytes};
	return SP_OK;
}

static sp_status plan_json_scalar(sp_settings settings, const char *const *,
	const sp_value_bound *inputs, size_t count,
	const char *const *out_types, sp_value_bound *outputs,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	if (count != 1 || output_count != 1)
		return sp_fail(diag, "invalid JSON scalar ports");
	*memory = {};
	if (settings.size == SIZE_MAX ||
		!sp_memory_required(settings.size + 1, 1,
			&memory->persistent_bytes))
		return sp_fail(diag, "JSON scalar state exceeds limits");
	size_t bytes = 0;
	if (!strcmp(out_types[0], "text")) {
		bytes = inputs[0].content_bytes;
		if (!inputs[0].content_bounded || sp_plan_input_buffered(0)) {
			bytes = sp_plan_buffered_output(0);
			if (!bytes)
				return sp_fail(diag, "JSON text scalar "
					"requires a finite document bound");
		}
	}
	outputs[0] = {true, bytes};
	return SP_OK;
}

static sp_status plan_json_serialize(sp_settings settings, const char *const *,
	const sp_value_bound *inputs, size_t count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	size_t limit = 0;
	bool present = false;
	if (count != 1 || output_count != 1 ||
		!serialize_limit(settings, &limit, &present))
		return sp_fail(diag,
		               "JSON serialization requires a finite bound");
	*memory = {};
	if (!sp_memory_required(sizeof(size_t), 1, &memory->persistent_bytes))
		return sp_fail(diag, "JSON serialization state exceeds limits");
	if (!present &&
		(!inputs[0].content_bounded || sp_plan_input_buffered(0))) {
		limit = sp_plan_buffered_output(0);
		if (!limit)
			return sp_fail(diag,
				"JSON serialization requires a finite bound");
		outputs[0] = {true, limit};
		return SP_OK;
	}
	/* A value uses at most 32 output bytes beyond escaped string bytes.
	 * An escaped input byte uses at most six output bytes. The content
	 * bound counts both source bytes and immutable document values.
	 */
	if (!present && inputs[0].content_bytes > (SIZE_MAX - 32u) / 32u)
		return sp_fail(diag, "JSON serialization bound exceeds limits");
	outputs[0] = {true,
	              present ? limit : inputs[0].content_bytes * 32u + 32u,
	              false, 0};
	return SP_OK;
}

#ifdef SP_SHARED_MODULE
extern "C" __attribute__((visibility("default"))) sp_status sp_register_v5(
	const sp_host_v5 *host)
#else
sp_status sp_json_register_v5(const sp_host_v5 *host)
#endif
{
	if (!host || host->abi_version != SP_ABI_V5)
		return SP_ERROR;
	if (sp_json_register_backing(host) != SP_OK)
		return SP_ERROR;
	const sp_host_v4 types = {SP_ABI_V4, host->context, host->add_action,
		host->add_type, host->add_producer, host->add_action_memory,
		host->add_type_memory};
	if (sp_json_register_type_v4(&types) != SP_OK)
		return SP_ERROR;
	static const sp_allocation_class parse_classes[] = {
		{sp_backing_allocation_size(), 0, 1},
		{sp_json_view_allocation_size(), 0, 1}};
	static const sp_allocation_class view_classes[] = {
		{sp_json_view_allocation_size(), 0, 1},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	static const sp_allocation_class scalar_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	static const sp_allocation_class text_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	const sp_plan_memory plans[] = {plan_json_parse, plan_json_view,
		plan_json_scalar, plan_json_serialize};
	const sp_allocation_class *classes[] = {parse_classes, view_classes,
		scalar_classes, text_classes};
	const size_t class_counts[] = {SP_COUNT(parse_classes),
		SP_COUNT(view_classes), SP_COUNT(scalar_classes),
		SP_COUNT(text_classes)};
	for (size_t i = 0; i < SP_COUNT(actions_v5); ++i) {
		const sp_action *action = actions_v5 + i;
		if (host->add_action(host->context, action) != SP_OK ||
		    host->add_memory_plan(host->context, action, plans[i]) !=
		            SP_OK ||
		    host->add_allocation_classes(host->context, action,
		                                 classes[i],
		                                 class_counts[i]) != SP_OK ||
		    host->require_class_outputs(host->context, action) !=
		            SP_OK ||
		    host->require_class_allocations(host->context, action) !=
		            SP_OK)
			return SP_ERROR;
	}
	static const sp_allocation_class array_classes[] = {
		{sp_json_view_allocation_size(), 0, 1},
		{sp_value_allocation_size(0), 0, 1},
		{sizeof(array_cursor), 1, 0}};
	const sp_action *array = &array_producer_v5.action;
	if (host->add_producer(host->context, &array_producer_v5) != SP_OK ||
	    host->add_memory_plan(host->context, array, plan_json_view) !=
	            SP_OK ||
	    host->add_allocation_classes(host->context, array, array_classes,
	                                 SP_COUNT(array_classes)) != SP_OK ||
	    host->require_class_outputs(host->context, array) != SP_OK ||
	    host->require_class_allocations(host->context, array) != SP_OK)
		return SP_ERROR;
	return SP_OK;
}
