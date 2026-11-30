#include "internal.h"

#include <stream_pipeline/json_plugin.h>

#include <stdlib.h>
#include <string.h>

static sp_status parse(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	yyjson_doc *text = sp_parse(in[0]);
	yyjson_val *string = yyjson_doc_get_root(text);
	const char *data = yyjson_get_str(string);
	yyjson_doc *json =
		data ? yyjson_read(data, yyjson_get_len(string), 0) : nullptr;
	sp_status status = json ? sp_emit_json(emit, context, 0, "json",
					  yyjson_doc_get_root(json))
				: sp_fail(diag, "invalid JSON");
	yyjson_doc_free(json);
	yyjson_doc_free(text);
	return status;
}

static sp_status prepare_pointer(void **state, sp_value settings,
	const sp_value *, size_t, sp_diagnostic *diag)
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

static sp_status select_value(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	yyjson_doc *doc = sp_parse(in[0]);
	yyjson_val *value = yyjson_ptr_get(
		yyjson_doc_get_root(doc), static_cast<const char *>(state));
	sp_status status =
		value ? sp_emit_json(emit, context, 0, "json", value) : SP_OK;
	yyjson_doc_free(doc);
	return status;
}

static sp_status serialize(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	return sp_emit_string(emit, context, 0, "text", in[0].data, in[0].size);
}

static const sp_port json[] = {{"value", "json", 0}};
static const sp_port text[] = {{"text", "text", 0}};
static const sp_setting pointer[] = {{"pointer", "text", 1}};
static const sp_action actions[] = {
	{"json.parse", "Parse JSON", text, 1, json, 1, nullptr, 0, 0, nullptr,
		nullptr, parse, nullptr},
	{"json.select", "Select JSON", json, 1, json, 1, pointer, 1, 0,
		prepare_pointer, nullptr, select_value, free},
	{"json.serialize", "Serialize JSON", json, 1, text, 1, nullptr, 0, 0,
		nullptr, nullptr, serialize, nullptr}};

#ifdef SP_SHARED_MODULE
extern "C" __attribute__((visibility("default"))) sp_status sp_register_v1(
	const sp_host_v1 *host)
#else
sp_status sp_json_register_v1(const sp_host_v1 *host)
#endif
{
	return sp_register(host, actions, SP_COUNT(actions));
}
