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
	size_t index;
	size_t content_bytes;
};

static void destroy_document(void *data)
{
	yyjson_doc_free(static_cast<yyjson_doc *>(data));
}

sp_status sp_json_register_backing(const sp_host_v5 *host)
{
	return host && host->add_backing_destructor ?
		host->add_backing_destructor(host->context, destroy_document) :
		SP_ERROR;
}

static sp_value *make_json(sp_backing *backing, size_t index,
	size_t content_bytes, bool fixed_class, size_t class_index)
{
	const json_view view = {index, content_bytes};
	const sp_type_memory memory = {sizeof(view), alignof(json_view)};
	return fixed_class ?
		sp_make_backed_object_class(&json_type, &memory, &view, backing,
			class_index) :
		sp_make_backed_object(&json_type, &memory, &view, backing);
}

static sp_value *json_from_doc(yyjson_doc *doc, bool fixed_class,
	size_t backing_class, size_t value_class)
{
	if (!yyjson_doc_get_root(doc)) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	size_t read_size = yyjson_doc_get_read_size(doc);
	size_t count = yyjson_doc_get_val_count(doc);
	if (read_size > SIZE_MAX - count) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	sp_backing *backing = fixed_class ?
		sp_backing_create_class(doc, destroy_document, backing_class) :
		sp_backing_create(doc, destroy_document);
	if (!backing) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	sp_value *value = make_json(backing, 0, read_size + count,
		fixed_class, value_class);
	sp_backing_release(backing);
	return value;
}

sp_value *sp_json_from_doc(yyjson_doc *doc)
{
	return json_from_doc(doc, false, 0, 0);
}

sp_value *sp_json_from_doc_class(yyjson_doc *doc, size_t backing_class,
	size_t value_class)
{
	return json_from_doc(doc, true, backing_class, value_class);
}

sp_value *sp_json_from_mut(yyjson_mut_doc *doc)
{
	yyjson_doc *copy =
		doc ? yyjson_mut_doc_imut_copy(doc, nullptr) : nullptr;
	yyjson_mut_doc_free(doc);
	return sp_json_from_doc(copy);
}

sp_value *sp_json_from_mut_class(yyjson_mut_doc *doc, size_t backing_class,
	size_t value_class)
{
	yyjson_doc *copy =
	        doc ? yyjson_mut_doc_imut_copy(doc, nullptr) : nullptr;
	yyjson_mut_doc_free(doc);
	return sp_json_from_doc_class(copy, backing_class, value_class);
}

yyjson_val *sp_get_json(const sp_value *value)
{
	auto *view =
		static_cast<const json_view *>(sp_get_object(value, "json"));
	auto *doc = const_cast<yyjson_doc *>(static_cast<const yyjson_doc *>(
		sp_unsafe_get_backing(value, "json")));
	if (!view || !doc || view->index >= yyjson_doc_get_val_count(doc))
		return nullptr;
	return yyjson_doc_get_root(doc) + view->index;
}

static sp_value *json_child(const sp_value *parent, yyjson_val *child,
	bool fixed_class, size_t class_index)
{
	sp_backing *backing = sp_unsafe_get_backing_handle(parent, "json");
	const auto *view = static_cast<const json_view *>(
		sp_get_object(parent, "json"));
	const auto *doc = static_cast<const yyjson_doc *>(
		sp_unsafe_get_backing(parent, "json"));
	if (!backing || !view || !doc || !child)
		return nullptr;
	auto *mutable_doc = const_cast<yyjson_doc *>(doc);
	uintptr_t start = reinterpret_cast<uintptr_t>(
		yyjson_doc_get_root(mutable_doc));
	uintptr_t address = reinterpret_cast<uintptr_t>(child);
	if (address < start || (address - start) % sizeof(yyjson_val))
		return nullptr;
	size_t index = (address - start) / sizeof(yyjson_val);
	return index < yyjson_doc_get_val_count(mutable_doc) ?
		make_json(backing, index, view->content_bytes, fixed_class,
			class_index) : nullptr;
}

sp_value *sp_json_child(const sp_value *parent, yyjson_val *child)
{
	return json_child(parent, child, false, 0);
}

sp_value *sp_json_child_class(const sp_value *parent, yyjson_val *child,
	size_t value_class)
{
	return json_child(parent, child, true, value_class);
}

bool sp_json_content_bound(const sp_value *value, size_t *size)
{
	const auto *view = static_cast<const json_view *>(
		sp_get_object(value, "json"));
	if (!size || !view || !sp_get_json(value))
		return false;
	*size = view->content_bytes;
	return true;
}

size_t sp_json_view_allocation_size()
{
	return sp_backed_object_allocation_size(sizeof(json_view));
}

size_t sp_json_view_size()
{
	return sizeof(json_view);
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

sp_value *sp_json_to_scalar_class(sp_json_scalar_kind kind, yyjson_val *value,
	size_t class_index)
{
	if (!sp_json_scalar_matches(kind, value))
		return nullptr;
	switch (kind) {
	case SP_JSON_BOOL:
		return sp_make_bool_class(yyjson_get_bool(value), class_index);
	case SP_JSON_TEXT:
		return sp_make_text_class(yyjson_get_str(value),
			yyjson_get_len(value), class_index);
	case SP_JSON_I64:
		return sp_make_i64_class(yyjson_get_sint(value), class_index);
	case SP_JSON_U64:
		return sp_make_u64_class(yyjson_get_uint(value), class_index);
	case SP_JSON_F64:
		return sp_make_f64_class(yyjson_get_num(value), class_index);
	case SP_JSON_NOT_SCALAR:
		return nullptr;
	}
	return nullptr;
}
