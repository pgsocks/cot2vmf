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

yyjson_doc *sp_parse(sp_value value)
{
	return value.data ? yyjson_read(value.data, value.size, 0) : nullptr;
}

const char *sp_string(yyjson_val *value)
{
	const char *text = yyjson_get_str(value);
	return text && strlen(text) == yyjson_get_len(value) ? text : nullptr;
}

bool sp_item_type(const char *array, char *out, size_t capacity)
{
	size_t len = strlen(array);
	if (len < 3 || strcmp(array + len - 2, "[]") || len - 2 >= capacity)
		return false;
	memcpy(out, array, len - 2);
	out[len - 2] = 0;
	return true;
}

bool sp_type(const char *type)
{
	static const char *const names[] = {"bool", "i64", "u64", "f64", "text",
		"octets", "bits", "xml", "json", "tuple", "layout", "field",
		"payload"};
	if (!type || strlen(type) > 31)
		return false;
	for (const char *name : names)
		if (!strcmp(type, name))
			return true;
	char item[32];
	return sp_item_type(type, item, sizeof(item)) && sp_type(item);
}

bool sp_matches(const char *type, const char *actual)
{
	return !strcmp(type, "any") || !strcmp(type, actual);
}

static int nibble(char digit)
{
	if (digit >= '0' && digit <= '9')
		return digit - '0';
	if (digit >= 'a' && digit <= 'f')
		return digit - 'a' + 10;
	if (digit >= 'A' && digit <= 'F')
		return digit - 'A' + 10;
	return -1;
}

static bool hex_valid(yyjson_val *value)
{
	const char *text = yyjson_get_str(value);
	size_t len = yyjson_get_len(value);
	if (!text || len % 2)
		return false;
	for (size_t i = 0; i < len; ++i)
		if (nibble(text[i]) < 0)
			return false;
	return true;
}

static bool bits_valid(yyjson_val *value)
{
	yyjson_val *hex = yyjson_obj_get(value, "hex");
	yyjson_val *count = yyjson_obj_get(value, "count");
	if (yyjson_obj_size(value) != 2 || !yyjson_is_uint(count) ||
		!hex_valid(hex))
		return false;
	uint64_t bits = yyjson_get_uint(count);
	size_t size = yyjson_get_len(hex) / 2;
	if (bits > size * 8 || (size && bits <= (size - 1) * 8))
		return false;
	if (bits % 8) {
		const char *text = yyjson_get_str(hex) + 2 * (size - 1);
		unsigned byte = nibble(text[0]) * 16 + nibble(text[1]);
		if (byte >> (bits % 8))
			return false;
	}
	return true;
}

bool sp_literal(const char *type, yyjson_val *value)
{
	if (!value)
		return false;
	if (!strcmp(type, "json"))
		return true;
	if (!strcmp(type, "bool"))
		return yyjson_is_bool(value);
	if (!strcmp(type, "i64"))
		return yyjson_is_sint(value) ||
		       (yyjson_is_uint(value) &&
			       yyjson_get_uint(value) <= INT64_MAX);
	if (!strcmp(type, "u64"))
		return yyjson_is_uint(value);
	if (!strcmp(type, "f64"))
		return yyjson_is_num(value);
	if (!strcmp(type, "text") || !strcmp(type, "xml"))
		return yyjson_is_str(value);
	if (!strcmp(type, "octets"))
		return hex_valid(value);
	if (!strcmp(type, "bits"))
		return bits_valid(value);
	if (!strcmp(type, "layout") || !strcmp(type, "field") ||
		!strcmp(type, "payload"))
		return yyjson_is_obj(value);
	if (!strcmp(type, "tuple"))
		return yyjson_is_arr(value);
	char item[32];
	if (!sp_item_type(type, item, sizeof(item)) || !yyjson_is_arr(value))
		return false;
	size_t index, max;
	yyjson_val *child;
	yyjson_arr_foreach(value, index, max,
		child) if (!sp_literal(item, child)) return false;
	return true;
}

sp_status sp_emit_json(sp_emit emit, void *context, size_t port,
	const char *type, yyjson_val *value)
{
	size_t size;
	char *data = yyjson_val_write(value, 0, &size);
	if (!data)
		return SP_ERROR;
	sp_status status = emit(context, port, {type, data, size});
	free(data);
	return status;
}

sp_status sp_emit_mut(sp_emit emit, void *context, size_t port,
	const char *type, yyjson_mut_doc *doc)
{
	size_t size;
	char *data = yyjson_mut_write(doc, 0, &size);
	yyjson_mut_doc_free(doc);
	if (!data)
		return SP_ERROR;
	sp_status status = emit(context, port, {type, data, size});
	free(data);
	return status;
}

sp_status sp_emit_string(sp_emit emit, void *context, size_t port,
	const char *type, const char *text, size_t size)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return SP_ERROR;
	yyjson_mut_doc_set_root(doc, yyjson_mut_strn(doc, text, size));
	return sp_emit_mut(emit, context, port, type, doc);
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

bool sp_unhex(yyjson_val *value, uint8_t **bytes, size_t *size)
{
	*bytes = nullptr;
	*size = 0;
	if (!hex_valid(value))
		return false;
	size_t len = yyjson_get_len(value) / 2;
	const char *text = yyjson_get_str(value);
	uint8_t *data = static_cast<uint8_t *>(malloc(len ? len : 1));
	if (!data)
		return false;
	for (size_t i = 0; i < len; ++i)
		data[i] = nibble(text[i * 2]) * 16 + nibble(text[i * 2 + 1]);
	*size = len;
	*bytes = data;
	return true;
}

bool sp_unpack(const char *type, yyjson_val *value, uint8_t **bytes,
	size_t *size, size_t *bits)
{
	if (!strcmp(type, "octets")) {
		if (!sp_unhex(value, bytes, size))
			return false;
		*bits = *size * 8;
		return true;
	}
	if (!strcmp(type, "bits") && bits_valid(value) &&
		sp_unhex(yyjson_obj_get(value, "hex"), bytes, size)) {
		*bits = yyjson_get_uint(yyjson_obj_get(value, "count"));
		return true;
	}
	return false;
}

sp_status sp_register(
	const sp_host_v1 *host, const sp_action *actions, size_t count)
{
	if (!host || host->abi_version != SP_ABI_V1 || !host->add_action)
		return SP_ERROR;
	for (size_t i = 0; i < count; ++i)
		if (host->add_action(host->context, actions + i) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}
