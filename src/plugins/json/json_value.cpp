#include "json_value.h"
#include "plugin_support.h"

#include <stdlib.h>
#include <string.h>

static sp_value *parse_json_literal(
	sp_settings json, const sp_literal_reader *, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(json);
	if (!doc) {
		sp_fail(diag, "invalid JSON literal");
		return nullptr;
	}
	return sp_json_from_doc(doc);
}

static const sp_type_descriptor json_type = {
	"json", SP_LITERAL_JSON, parse_json_literal};

struct json_view {
	yyjson_val *root;
	yyjson_doc *document;
	const sp_value *parent;
};

static void destroy_json(void *data)
{
	auto *view = static_cast<json_view *>(data);
	yyjson_doc_free(view->document);
	sp_value_release(view->parent);
	sp_deallocate(view);
}

static sp_value *make_json(
	yyjson_val *root, yyjson_doc *doc, const sp_value *parent)
{
	auto *view = root ?
		static_cast<json_view *>(sp_allocate(sizeof(json_view)))
			  : nullptr;
	if (!view) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	*view = {root, doc, sp_value_retain(parent)};
	sp_value *value = sp_make_typed_object(&json_type, view, destroy_json);
	if (!value)
		destroy_json(view);
	return value;
}

sp_value *sp_json_from_doc(yyjson_doc *doc)
{
	return make_json(yyjson_doc_get_root(doc), doc, nullptr);
}

sp_value *sp_json_from_mut(yyjson_mut_doc *doc)
{
	yyjson_doc *copy =
		doc ? yyjson_mut_doc_imut_copy(doc, nullptr) : nullptr;
	yyjson_mut_doc_free(doc);
	return sp_json_from_doc(copy);
}

yyjson_val *sp_get_json(const sp_value *value)
{
	auto *view =
		static_cast<const json_view *>(sp_get_object(value, "json"));
	return view ? view->root : nullptr;
}

sp_value *sp_json_child(const sp_value *parent, yyjson_val *child)
{
	return make_json(child, nullptr, parent);
}

sp_status sp_json_register_type(const sp_host_v3 *host)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_type)
		return SP_ERROR;
	return host->add_type(host->context, &json_type);
}

sp_status sp_json_register_type_v4(const sp_host_v4 *host)
{
	if (!host || host->abi_version != SP_ABI_V4)
		return SP_ERROR;
	static const sp_type_memory memory = {
		sizeof(json_view), alignof(json_view)};
	return host->add_type(host->context, &json_type) == SP_OK
		? host->add_type_memory(host->context, &json_type, &memory)
		: SP_ERROR;
}

sp_json_scalar_kind sp_json_scalar_type(const char *type)
{
	if (!type)
		return SP_JSON_NOT_SCALAR;
	if (!strcmp(type, "bool"))
		return SP_JSON_BOOL;
	if (!strcmp(type, "text"))
		return SP_JSON_TEXT;
	if (!strcmp(type, "i64"))
		return SP_JSON_I64;
	if (!strcmp(type, "u64"))
		return SP_JSON_U64;
	if (!strcmp(type, "f64"))
		return SP_JSON_F64;
	return SP_JSON_NOT_SCALAR;
}

static bool float_matches(yyjson_val *value)
{
	double rounded = yyjson_get_num(value);
	if (yyjson_is_uint(value))
		return rounded < 0x1p64 &&
		       static_cast<uint64_t>(rounded) == yyjson_get_uint(value);
	if (yyjson_is_sint(value))
		return rounded >= -0x1p63 && rounded < 0x1p63 &&
		       static_cast<int64_t>(rounded) == yyjson_get_sint(value);
	return yyjson_is_real(value);
}

bool sp_json_scalar_matches(sp_json_scalar_kind kind, yyjson_val *value)
{
	switch (kind) {
	case SP_JSON_BOOL:
		return yyjson_is_bool(value);
	case SP_JSON_TEXT:
		return yyjson_is_str(value);
	case SP_JSON_I64:
		return yyjson_is_sint(value) ||
		       (yyjson_is_uint(value) &&
			yyjson_get_uint(value) <= INT64_MAX);
	case SP_JSON_U64:
		return yyjson_is_uint(value);
	case SP_JSON_F64:
		return float_matches(value);
	case SP_JSON_NOT_SCALAR:
		return false;
	}
	return false;
}

sp_value *sp_json_to_scalar(sp_json_scalar_kind kind, yyjson_val *value)
{
	if (!sp_json_scalar_matches(kind, value))
		return nullptr;
	switch (kind) {
	case SP_JSON_BOOL:
		return sp_make_bool(yyjson_get_bool(value));
	case SP_JSON_TEXT:
		return sp_make_text(
			yyjson_get_str(value), yyjson_get_len(value));
	case SP_JSON_I64:
		return sp_make_i64(yyjson_get_sint(value));
	case SP_JSON_U64:
		return sp_make_u64(yyjson_get_uint(value));
	case SP_JSON_F64:
		return sp_make_f64(yyjson_get_num(value));
	case SP_JSON_NOT_SCALAR:
		return nullptr;
	}
	return nullptr;
}
