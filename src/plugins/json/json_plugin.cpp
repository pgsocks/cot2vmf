#include "json_value.h"
#include "plugin_support.h"

#include <stream_pipeline/json_plugin.h>

#include <stdlib.h>
#include <string.h>

static sp_status parse(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	sp_span text = sp_get_span(in[0]);
	yyjson_doc *json =
		text.data
			? yyjson_read(reinterpret_cast<const char *>(text.data),
				  text.size, 0)
			: nullptr;
	if (!json)
		return sp_fail(diag, "invalid JSON");
	return sp_emit_owned(emit, context, 0, sp_json_from_doc(json));
}

static sp_status prepare_pointer(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *ptr =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "pointer"));
	bool valid = ptr && (!*ptr || *ptr == '/');
	for (const char *p = ptr; valid && *p; ++p)
		if (*p == '~')
			valid = *++p == '0' || *p == '1';
	if (valid)
		*state = sp_copy_string(ptr);
	yyjson_doc_free(doc);
	return *state ? SP_OK : sp_fail(diag, "invalid JSON Pointer");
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

static sp_status prepare_scalar(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *type =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "type"));
	bool supported = sp_json_scalar_type(type) != SP_JSON_NOT_SCALAR;
	if (supported)
		*state = sp_copy_string(type);
	yyjson_doc_free(doc);
	if (!supported)
		return sp_fail(diag, "JSON scalar expects bool, text, i64, u64, or f64");
	return *state ? SP_OK : sp_fail(diag, "could not allocate scalar state");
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

static sp_status array_items(void *state, uint64_t, bool first,
	const sp_value *const *in, size_t, sp_event_writer *writer,
	sp_diagnostic *diag)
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
		sp_value *value = sp_json_child(in[0], item);
		sp_value *index = sp_make_u64(cursor->index);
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

static const sp_port json[] = {{"value", "json", 0}};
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
	{"json.select", "Select JSON", json, 1, json, 1, pointer, 1, 0,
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
