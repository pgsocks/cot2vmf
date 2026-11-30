#include "internal.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static sp_status forward(
	sp_emit emit, void *context, size_t port, sp_value value)
{
	return value.data ? emit(context, port, value) : SP_OK;
}

static sp_status constant(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	return forward(emit, context, 0, in[0]);
}

static sp_status condition(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	bool test = in[0].data[0] == 't';
	return forward(emit, context, test ? 0 : 1, in[1]);
}

static sp_status fallback(void *, uint64_t, const sp_value *in, size_t count,
	sp_emit emit, void *context, sp_diagnostic *)
{
	for (size_t i = 0; i < count; ++i)
		if (in[i].data)
			return forward(emit, context, 0, in[i]);
	return SP_OK;
}

static sp_status collect(const sp_value *in, size_t count, sp_emit emit,
	void *context, const char *type, bool tuple)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return SP_ERROR;
	yyjson_mut_val *array = yyjson_mut_arr(doc);
	yyjson_mut_doc_set_root(doc, array);
	for (size_t i = 0; array && i < count; ++i) {
		yyjson_doc *input = sp_parse(in[i]);
		yyjson_mut_val *value =
			input ? yyjson_val_mut_copy(
					doc, yyjson_doc_get_root(input))
			      : yyjson_mut_null(doc);
		yyjson_doc_free(input);
		bool ok = false;
		if (tuple && in[i].data) {
			yyjson_mut_val *entry = yyjson_mut_obj(doc);
			ok = yyjson_mut_obj_add_str(
				     doc, entry, "type", in[i].type) &&
			     yyjson_mut_obj_add_val(
				     doc, entry, "value", value) &&
			     yyjson_mut_arr_append(array, entry);
		} else {
			ok = yyjson_mut_arr_append(array, value);
		}
		if (!ok) {
			yyjson_mut_doc_free(doc);
			return SP_ERROR;
		}
	}
	return sp_emit_mut(emit, context, 0, type, doc);
}

static sp_status join(void *, uint64_t, const sp_value *in, size_t count,
	sp_emit emit, void *context, sp_diagnostic *)
{
	return collect(in, count, emit, context, "tuple", true);
}

static sp_status type_setting(void **state, sp_value settings, const sp_value *,
	size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *type =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "type"));
	if (sp_type(type))
		*state = strdup(type);
	yyjson_doc_free(doc);
	return *state ? SP_OK : sp_fail(diag, "invalid type");
}

static sp_status array(void *state, uint64_t, const sp_value *in, size_t count,
	sp_emit emit, void *context, sp_diagnostic *)
{
	char type[32];
	snprintf(type, sizeof(type), "%s[]", static_cast<char *>(state));
	return collect(in, count, emit, context, type, false);
}

static sp_status index_item(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	yyjson_doc *values = sp_parse(in[0]);
	yyjson_doc *index = sp_parse(in[1]);
	uint64_t at = yyjson_get_uint(yyjson_doc_get_root(index));
	yyjson_val *value =
		at <= SIZE_MAX ? yyjson_arr_get(yyjson_doc_get_root(values), at)
			       : nullptr;
	sp_status status = value ? sp_emit_json(emit, context, 0,
					   static_cast<char *>(state), value)
				 : SP_OK;
	yyjson_doc_free(index);
	yyjson_doc_free(values);
	return status;
}

static sp_status length(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	yyjson_doc *doc = sp_parse(in[0]);
	size_t count = yyjson_arr_size(yyjson_doc_get_root(doc));
	yyjson_doc_free(doc);
	char text[32];
	int size = snprintf(text, sizeof(text), "%zu", count);
	return emit(context, 0, {"u64", text, static_cast<size_t>(size)});
}

static bool decimal_text(const char *text)
{
	if (!text)
		return false;
	if (*text == '+' || *text == '-')
		++text;
	bool digits = false;
	while (isdigit(static_cast<unsigned char>(*text))) {
		digits = true;
		++text;
	}
	if (*text == '.') {
		++text;
		while (isdigit(static_cast<unsigned char>(*text))) {
			digits = true;
			++text;
		}
	}
	if (!digits)
		return false;
	if (*text == 'e' || *text == 'E') {
		++text;
		if (*text == '+' || *text == '-')
			++text;
		if (!isdigit(static_cast<unsigned char>(*text)))
			return false;
		while (isdigit(static_cast<unsigned char>(*text)))
			++text;
	}
	return !*text;
}

static yyjson_mut_val *to_number(
	yyjson_mut_doc *out, yyjson_val *value, const char *to)
{
	bool real = !strcmp(to, "f64");
	bool sign = !strcmp(to, "i64");
	if (yyjson_is_str(value)) {
		const char *text = sp_string(value);
		if (!decimal_text(text))
			return nullptr;
		char *end = nullptr;
		errno = 0;
		if (real) {
			double number = strtod(text, &end);
			return !errno && !*end && isfinite(number)
				       ? yyjson_mut_real(out, number)
				       : nullptr;
		}
		if (sign) {
			int64_t number = strtoll(text, &end, 10);
			return !errno && !*end ? yyjson_mut_sint(out, number)
					       : nullptr;
		}
		if (*text == '-')
			return nullptr;
		uint64_t number = strtoull(text, &end, 10);
		return !errno && !*end ? yyjson_mut_uint(out, number) : nullptr;
	}
	if (!yyjson_is_num(value) && !yyjson_is_bool(value))
		return nullptr;
	long double number =
		yyjson_is_uint(value)
			? static_cast<long double>(yyjson_get_uint(value))
		: yyjson_is_sint(value)
			? static_cast<long double>(yyjson_get_sint(value))
		: yyjson_is_real(value) ? yyjson_get_real(value)
					: yyjson_get_bool(value);
	if (real) {
		double narrowed = number;
		return static_cast<long double>(narrowed) == number
			       ? yyjson_mut_real(out, narrowed)
			       : nullptr;
	}
	if (truncl(number) != number)
		return nullptr;
	if (sign)
		return number >= -0x1p63L && number < 0x1p63L
			       ? yyjson_mut_sint(
					 out, static_cast<int64_t>(number))
			       : nullptr;
	return number >= 0 && number < 0x1p64L
		       ? yyjson_mut_uint(out, static_cast<uint64_t>(number))
		       : nullptr;
}

static yyjson_mut_val *cast_value(yyjson_mut_doc *out, yyjson_val *value,
	const char *from, const char *to)
{
	if (!strcmp(from, to))
		return yyjson_val_mut_copy(out, value);
	if (!strcmp(to, "text") &&
		(yyjson_is_num(value) || yyjson_is_bool(value) ||
			!strcmp(from, "xml"))) {
		if (yyjson_is_str(value))
			return yyjson_val_mut_copy(out, value);
		size_t size;
		char *text = yyjson_val_write(value, 0, &size);
		yyjson_mut_val *result =
			text ? yyjson_mut_strncpy(out, text, size) : nullptr;
		free(text);
		return result;
	}
	if (!strcmp(to, "bool") && !strcmp(from, "text")) {
		const char *text = sp_string(value);
		if (text && (!strcmp(text, "true") || !strcmp(text, "false")))
			return yyjson_mut_bool(out, text[0] == 't');
	}
	if (!strcmp(to, "i64") || !strcmp(to, "u64") || !strcmp(to, "f64")) {
		if (strcmp(from, "text") && strcmp(from, "bool") &&
			strcmp(from, "i64") && strcmp(from, "u64") &&
			strcmp(from, "f64"))
			return nullptr;
		return to_number(out, value, to);
	}
	if (!strcmp(to, "octets") && !strcmp(from, "text"))
		return sp_hex(
			out, yyjson_get_str(value), yyjson_get_len(value));
	if (strcmp(from, "octets") && strcmp(from, "bits"))
		return nullptr;
	uint8_t *bytes = nullptr;
	size_t size, bits;
	if (!sp_unpack(from, value, &bytes, &size, &bits))
		return nullptr;
	yyjson_mut_val *result = nullptr;
	if (!strcmp(to, "bits")) {
		result = yyjson_mut_obj(out);
		if (!yyjson_mut_obj_add_uint(out, result, "count", bits) ||
			!yyjson_mut_obj_add_val(
				out, result, "hex", sp_hex(out, bytes, size)))
			result = nullptr;
	} else if (!(bits % 8)) {
		if (!strcmp(to, "octets"))
			result = sp_hex(out, bytes, size);
		if (!strcmp(to, "text"))
			result = yyjson_mut_strncpy(out,
				reinterpret_cast<const char *>(bytes), size);
	}
	free(bytes);
	return result;
}

static sp_status cast(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	const char *to = static_cast<const char *>(state);
	yyjson_doc *input = sp_parse(in[0]);
	yyjson_mut_doc *output = yyjson_mut_doc_new(nullptr);
	yyjson_mut_val *value =
		output ? cast_value(output, yyjson_doc_get_root(input),
				 in[0].type, to)
		       : nullptr;
	yyjson_doc_free(input);
	if (value) {
		yyjson_mut_doc_set_root(output, value);
		if (sp_emit_mut(emit, context, 0, to, output) == SP_OK)
			return SP_OK;
	} else {
		yyjson_mut_doc_free(output);
	}
	return sp_fail(diag, "cannot cast %s to %s", in[0].type, to);
}

static const sp_setting types[] = {{"type", "text", 1}};
static const sp_port one[] = {{"value", "$type", 0}};
static const sp_port any[] = {{"value", "any", 0}};
static const sp_port branches[] = {{"true", "$type", 0}, {"false", "$type", 0}};
static const sp_port tested[] = {{"test", "bool", 0}, {"value", "$type", 0}};
static const sp_port options[] = {{"item", "$type", SP_OPTIONAL | SP_INDEXED}};
static const sp_port joined[] = {{"item", "any", SP_OPTIONAL | SP_INDEXED}};
static const sp_port tuple[] = {{"values", "tuple", 0}};
static const sp_port items[] = {{"item", "$type", SP_INDEXED}};
static const sp_port arrays[] = {{"array", "$type[]", 0}};
static const sp_port indexed[] = {{"array", "$type[]", 0}, {"index", "u64", 0}};
static const sp_port lengths[] = {{"length", "u64", 0}};

static const sp_action actions[] = {
	{"core.constant", "Constant", one, 1, one, 1, types, 1, SP_STARTUP,
		nullptr, nullptr, constant, nullptr},
	{"core.condition", "Condition", tested, 2, branches, 2, types, 1, 0,
		nullptr, nullptr, condition, nullptr},
	{"core.fallback", "Ordered fallback", options, 1, one, 1, types, 1, 0,
		nullptr, nullptr, fallback, nullptr},
	{"core.join", "Join", joined, 1, tuple, 1, nullptr, 0, 0, nullptr,
		nullptr, join, nullptr},
	{"core.cast", "Checked cast", any, 1, one, 1, types, 1, 0, type_setting,
		nullptr, cast, free},
	{"array.make", "Build array", items, 1, arrays, 1, types, 1, 0,
		type_setting, nullptr, array, free},
	{"array.index", "Array index", indexed, 2, one, 1, types, 1, 0,
		type_setting, nullptr, index_item, free},
	{"array.length", "Array length", arrays, 1, lengths, 1, types, 1, 0,
		nullptr, nullptr, length, nullptr}};

sp_status sp_builtin_register(const sp_host_v1 *host)
{
	return sp_register(host, actions, SP_COUNT(actions));
}
