#include "internal.h"

#include <stdlib.h>
#include <string.h>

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

static bool float_literal(yyjson_val *value)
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

static bool core_literal(const char *type, yyjson_val *value)
{
	if (!strcmp(type, "bool"))
		return yyjson_is_bool(value);
	if (!strcmp(type, "i64"))
		return yyjson_is_sint(value) ||
		       (yyjson_is_uint(value) &&
			       yyjson_get_uint(value) <= INT64_MAX);
	if (!strcmp(type, "u64"))
		return yyjson_is_uint(value);
	if (!strcmp(type, "f64"))
		return float_literal(value);
	if (!strcmp(type, "text"))
		return yyjson_is_str(value);
	if (!strcmp(type, "octets"))
		return hex_valid(value);
	if (!strcmp(type, "bits"))
		return bits_valid(value);
	return !strcmp(type, "tuple") && yyjson_is_arr(value);
}

bool sp_literal(
	const sp_registry *registry, const char *type, yyjson_val *value)
{
	if (!value || !type)
		return false;
	if (!sp_registry_type(registry, type))
		return false;
	if (core_literal(type, value))
		return true;
	char item[32];
	if (sp_item_type(type, item, sizeof(item))) {
		if (!yyjson_is_arr(value))
			return false;
		size_t index, max;
		yyjson_val *child;
		yyjson_arr_foreach(value, index, max, child)
		{
			if (!sp_literal(registry, item, child))
				return false;
		}
		return true;
	}
	sp_value *parsed = sp_from_json(registry, type, value, nullptr);
	bool valid = parsed != nullptr;
	sp_value_release(parsed);
	return valid;
}

static bool unhex(yyjson_val *value, uint8_t **bytes, size_t *size)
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

static sp_value *sequence(const sp_registry *registry, const char *type,
	const char *element_type, yyjson_val *values, sp_diagnostic *diag,
	size_t depth)
{
	if (!yyjson_is_arr(values))
		return nullptr;
	if (element_type && strncmp(element_type, "record<", 7) &&
		!sp_registry_type(registry, element_type))
		return nullptr;
	size_t count = yyjson_arr_size(values);
	if (count > SP_VALUE_LIMIT / sizeof(sp_value *))
		return nullptr;
	auto **items = static_cast<const sp_value **>(
		calloc(count ? count : 1, sizeof(sp_value *)));
	if (!items)
		return nullptr;
	size_t i = 0, end;
	bool valid = true;
	yyjson_val *iterator;
	yyjson_arr_foreach(values, i, end, iterator)
	{
		yyjson_val *item = iterator;
		const char *item_type = element_type;
		if (!element_type) {
			if (yyjson_is_null(item))
				continue;
			item_type = sp_string(yyjson_obj_get(item, "type"));
			item = yyjson_obj_get(item, "value");
		}
		items[i] = sp_from_json(
			registry, item_type, item, diag, depth + 1);
		if (!items[i]) {
			valid = false;
			break;
		}
	}
	sp_value *result =
		valid ? sp_make_sequence(type, items, count) : nullptr;
	for (size_t j = 0; j < count; ++j)
		sp_value_release(items[j]);
	free(items);
	return result;
}

static sp_value *binary(const char *type, yyjson_val *value)
{
	bool bits = !strcmp(type, "bits");
	uint8_t *bytes;
	size_t size;
	if (!unhex(bits ? yyjson_obj_get(value, "hex") : value, &bytes, &size))
		return nullptr;
	sp_value *result =
		bits ? sp_make_bits(bytes,
			       yyjson_get_uint(yyjson_obj_get(value, "count")))
		     : sp_make_octets(bytes, size);
	free(bytes);
	return result;
}

struct literal_context {
	const sp_registry *registry;
	size_t depth;
};

static sp_value *decode_literal(
	void *context, const char *type, sp_settings json, sp_diagnostic *diag)
{
	const auto *literal = static_cast<const literal_context *>(context);
	if (json.size > SP_VALUE_LIMIT) {
		sp_fail(diag, "typed literal exceeds size limit");
		return nullptr;
	}
	yyjson_doc *doc = sp_parse(json);
	sp_value *value = sp_from_json(literal->registry, type,
		yyjson_doc_get_root(doc), diag, literal->depth + 1);
	yyjson_doc_free(doc);
	return value;
}

static sp_value *registered_literal(const sp_registry *registry,
	const sp_type_descriptor *type, yyjson_val *value, sp_diagnostic *diag,
	size_t depth)
{
	if (!type->parse_literal ||
	    (type->literal_form == SP_LITERAL_TEXT && !yyjson_is_str(value)))
		return nullptr;
	size_t size = 0;
	char *json = yyjson_val_write(value, 0, &size);
	if (!json)
		return nullptr;
	literal_context context = {registry, depth};
	sp_literal_reader reader = {&context, decode_literal};
	sp_diagnostic ignored = {};
	sp_value *literal = type->parse_literal(
		{json, size}, &reader, diag ? diag : &ignored);
	free(json);
	if (literal && !sp_matches(type->name, sp_value_type(literal))) {
		sp_value_release(literal);
		sp_fail(diag, "literal parser returned the wrong type for %s",
			type->name);
		return nullptr;
	}
	return literal;
}

sp_value *sp_from_json(const sp_registry *registry, const char *type,
	yyjson_val *value, sp_diagnostic *diag, size_t depth)
{
	if (depth > 128) {
		sp_fail(diag, "typed literal exceeds nesting limit");
		return nullptr;
	}
	if (!value || !sp_type(type))
		return nullptr;
	const sp_type_descriptor *registered =
		sp_registry_find_type(registry, type);
	if (registered)
		return registered_literal(registry, registered, value, diag,
			depth);
	char item[32];
	if (sp_item_type(type, item, sizeof(item)))
		return sequence(registry, type, item, value, diag, depth);
	if (!strcmp(type, "tuple"))
		return sequence(registry, type, nullptr, value, diag, depth);
	if (!core_literal(type, value))
		return nullptr;
	if (!strcmp(type, "bool"))
		return sp_make_bool(yyjson_get_bool(value));
	if (!strcmp(type, "i64"))
		return sp_make_i64(yyjson_get_sint(value));
	if (!strcmp(type, "u64"))
		return sp_make_u64(yyjson_get_uint(value));
	if (!strcmp(type, "f64"))
		return sp_make_f64(yyjson_get_num(value));
	if (!strcmp(type, "text"))
		return sp_make_text(
			yyjson_get_str(value), yyjson_get_len(value));
	if (!strcmp(type, "octets") || !strcmp(type, "bits"))
		return binary(type, value);
	return nullptr;
}
