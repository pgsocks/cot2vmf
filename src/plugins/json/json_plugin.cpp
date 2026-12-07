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
		*state = strdup(ptr);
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
		*state = strdup(type);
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

static const sp_port json[] = {{"value", "json", 0}};
static const sp_port text[] = {{"text", "text", 0}};
static const sp_port scalar[] = {{"value", "$type", 0}};
static const sp_setting pointer[] = {{"pointer", "text", 1}};
static const sp_setting scalar_type[] = {{"type", "text", 1}};
static const sp_action actions[] = {
	{"json.parse", "Parse JSON", text, 1, json, 1, nullptr, 0, 0, nullptr,
		nullptr, parse, nullptr},
	{"json.select", "Select JSON", json, 1, json, 1, pointer, 1, 0,
		prepare_pointer, nullptr, select_value, free},
	{"json.scalar", "Extract JSON Scalar", json, 1, scalar, 1,
		scalar_type, 1, 0, prepare_scalar, nullptr, extract_scalar, free},
	{"json.serialize", "Serialize JSON", json, 1, text, 1, nullptr, 0, 0,
		nullptr, nullptr, serialize, nullptr}};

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
