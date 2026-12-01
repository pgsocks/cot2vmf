#include "internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

sp_status sp_fail(sp_diagnostic *diag, const char *format, ...)
{
	if (diag) {
		va_list args;
		va_start(args, format);
		vsnprintf(diag->text, sizeof(diag->text), format, args);
		va_end(args);
	}
	return SP_ERROR;
}

yyjson_doc *sp_parse(sp_settings value)
{
	return value.data ? yyjson_read(value.data, value.size, 0) : nullptr;
}

const char *sp_string(yyjson_val *value)
{
	const char *text = yyjson_get_str(value);
	return text && strlen(text) == yyjson_get_len(value) ? text : nullptr;
}

sp_status sp_emit_owned(
	sp_emit emit, void *context, size_t port, sp_value *value)
{
	if (!value)
		return SP_ERROR;
	sp_status status = emit(context, port, value);
	sp_value_release(value);
	return status;
}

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
	free(view);
}

static sp_value *make_json(
	yyjson_val *root, yyjson_doc *doc, const sp_value *parent)
{
	auto *view = root ? static_cast<json_view *>(malloc(sizeof(json_view)))
			  : nullptr;
	if (!view) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	*view = {root, doc, sp_value_retain(parent)};
	sp_value *value = sp_make_builtin_object("json", view, destroy_json);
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

yyjson_mut_val *sp_hex(yyjson_mut_doc *doc, const void *data, size_t size)
{
	if (size > SP_VALUE_LIMIT / 2)
		return nullptr;
	static const char digits[] = "0123456789abcdef";
	char *hex = static_cast<char *>(malloc(size * 2 + 1));
	if (!hex)
		return nullptr;
	const uint8_t *bytes = static_cast<const uint8_t *>(data);
	for (size_t i = 0; i < size; ++i) {
		hex[i * 2] = digits[bytes[i] >> 4];
		hex[i * 2 + 1] = digits[bytes[i] & 15];
	}
	hex[size * 2] = 0;
	yyjson_mut_val *result = yyjson_mut_strncpy(doc, hex, size * 2);
	free(hex);
	return result;
}

sp_status sp_register(
	const sp_host_v2 *host, const sp_action *actions, size_t count)
{
	if (!host || host->abi_version != SP_ABI_V2 || !host->add_action)
		return SP_ERROR;
	for (size_t i = 0; i < count; ++i)
		if (host->add_action(host->context, actions + i) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}
