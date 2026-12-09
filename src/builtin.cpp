#include "internal.h"
#include "json_value.h"
#include "xml_plugin.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static sp_status forward(
	sp_emit emit, void *context, size_t port, const sp_value *value)
{
	return value ? emit(context, port, value) : SP_OK;
}

static sp_status constant(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	return forward(emit, context, 0, in[0]);
}

static sp_status condition(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	return forward(emit, context, sp_get_bool(in[0]) ? 0 : 1, in[1]);
}

static sp_status fallback(void *, uint64_t, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *)
{
	for (size_t i = 0; i < count; ++i)
		if (in[i])
			return emit(context, 0, in[i]);
	return SP_OK;
}

static sp_status join(void *, uint64_t, const sp_value *const *in, size_t count,
	sp_emit emit, void *context, sp_diagnostic *)
{
	return sp_emit_owned(
		emit, context, 0, sp_make_sequence("tuple", in, count));
}

static sp_status type_setting(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *type =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "type"));
	if (sp_type(type))
		*state = sp_copy_string(type);
	yyjson_doc_free(doc);
	return *state ? SP_OK : sp_fail(diag, "invalid type");
}

static sp_status array(void *state, uint64_t, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *)
{
	char type[32];
	snprintf(type, sizeof(type), "%s[]", static_cast<const char *>(state));
	return sp_emit_owned(
		emit, context, 0, sp_make_sequence(type, in, count));
}

static sp_status fixed_array(void *state, uint64_t, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	char type[SP_TYPE_MAX_BYTES + 1];
	if (!sp_list_name(type, static_cast<const char *>(state), count))
		return sp_fail(diag, "list type exceeds size limit");
	return sp_emit_owned(
		emit, context, 0, sp_make_sequence(type, in, count));
}

static sp_status index_item(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	uint64_t index = sp_get_u64(in[1]);
	if (index >= sp_get_count(in[0]))
		return SP_OK;
	return forward(emit, context, 0, sp_get_item(in[0], index));
}

static sp_status length(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	return sp_emit_owned(
		emit, context, 0, sp_make_u64(sp_get_count(in[0])));
}

static bool decimal_text(const char *text)
{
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

enum number_type { NOT_NUMBER, SIGNED, UNSIGNED, REAL };

static number_type numeric_type(const char *type)
{
	if (!strcmp(type, "i64"))
		return SIGNED;
	if (!strcmp(type, "u64"))
		return UNSIGNED;
	if (!strcmp(type, "f64"))
		return REAL;
	return NOT_NUMBER;
}

static sp_value *cast_string(const sp_value *in, const char *to)
{
	sp_span span = sp_get_span(in);
	const char *text = reinterpret_cast<const char *>(span.data);
	if (!strcmp(to, "octets"))
		return sp_make_octets(span.data, span.size);
	if (!text || memchr(text, 0, span.size))
		return nullptr;
	if (!strcmp(to, "bool")) {
		if (!strcmp(text, "true") || !strcmp(text, "false"))
			return sp_make_bool(text[0] == 't');
		return nullptr;
	}
	if (!decimal_text(text))
		return nullptr;
	char *end = nullptr;
	errno = 0;
	switch (numeric_type(to)) {
	case REAL: {
		double number = strtod(text, &end);
		return !errno && !*end && isfinite(number) ? sp_make_f64(number)
							: nullptr;
	}
	case SIGNED: {
		int64_t number = strtoll(text, &end, 10);
		return !errno && !*end ? sp_make_i64(number) : nullptr;
	}
	case UNSIGNED: {
		if (*text == '-')
			return nullptr;
		uint64_t number = strtoull(text, &end, 10);
		return !errno && !*end ? sp_make_u64(number) : nullptr;
	}
	default:
		return nullptr;
	}
}

static sp_value *cast_signed(int64_t number, number_type to)
{
	if (to == UNSIGNED)
		return number >= 0 ? sp_make_u64(number) : nullptr;
	double exact = number;
	return exact < 0x1p63 && static_cast<int64_t>(exact) == number
		       ? sp_make_f64(exact)
		       : nullptr;
}

static sp_value *cast_unsigned(uint64_t number, number_type to)
{
	if (to == SIGNED)
		return number <= INT64_MAX ? sp_make_i64(number) : nullptr;
	if (to == UNSIGNED)
		return sp_make_u64(number);
	double exact = number;
	return exact < 0x1p64 && static_cast<uint64_t>(exact) == number
		       ? sp_make_f64(exact)
		       : nullptr;
}

static sp_value *cast_real(double number, number_type to)
{
	if (trunc(number) != number)
		return nullptr;
	if (to == SIGNED)
		return number >= -0x1p63 && number < 0x1p63
			       ? sp_make_i64(static_cast<int64_t>(number))
			       : nullptr;
	return number >= 0 && number < 0x1p64
		       ? sp_make_u64(static_cast<uint64_t>(number))
		       : nullptr;
}

static sp_value *cast_number(const sp_value *in, const char *from,
	number_type to)
{
	if (!strcmp(from, "bool"))
		return cast_unsigned(sp_get_bool(in), to);
	switch (numeric_type(from)) {
	case SIGNED:
		return cast_signed(sp_get_i64(in), to);
	case UNSIGNED:
		return cast_unsigned(sp_get_u64(in), to);
	case REAL:
		return cast_real(sp_get_f64(in), to);
	default:
		return nullptr;
	}
}

static sp_value *format_scalar(const yyjson_val *value)
{
	size_t size;
	char *text = yyjson_val_write(value, 0, &size);
	if (!text)
		return nullptr;
	sp_value *result = sp_make_text(text, size);
	free(text);
	return result;
}

static sp_value *cast_text(const sp_value *in, const char *from)
{
	if (!strcmp(from, "xml")) {
		sp_span xml = sp_xml_text(in);
		return xml.data ? sp_make_text(
			reinterpret_cast<const char *>(xml.data), xml.size) :
			nullptr;
	}
	if (!strcmp(from, "octets") ||
		(!strcmp(from, "bits") && !(sp_get_bit_count(in) % 8))) {
		sp_span span = sp_get_span(in);
		return sp_make_text(
			reinterpret_cast<const char *>(span.data), span.size);
	}
	if (!strcmp(from, "json")) {
		yyjson_val *value = sp_get_json(in);
		return yyjson_is_num(value) || yyjson_is_bool(value)
			       ? format_scalar(value)
			       : nullptr;
	}

	yyjson_val scalar = {};
	if (!strcmp(from, "bool")) {
		yyjson_set_bool(&scalar, sp_get_bool(in));
	} else {
		switch (numeric_type(from)) {
		case SIGNED:
			yyjson_set_sint(&scalar, sp_get_i64(in));
			break;
		case UNSIGNED:
			yyjson_set_uint(&scalar, sp_get_u64(in));
			break;
		case REAL:
			yyjson_set_real(&scalar, sp_get_f64(in));
			break;
		default:
			return nullptr;
		}
	}
	return format_scalar(&scalar);
}

static sp_value *cast_value(const sp_value *in, const char *from,
	const char *to)
{
	if (!strcmp(to, "text"))
		return cast_text(in, from);
	if (!strcmp(from, "text"))
		return cast_string(in, to);
	number_type target = numeric_type(to);
	if (target != NOT_NUMBER)
		return cast_number(in, from, target);
	if (!strcmp(from, "octets") && !strcmp(to, "bits")) {
		sp_span span = sp_get_span(in);
		return sp_make_bits(span.data, span.size * 8);
	}
	if (!strcmp(from, "bits") && !strcmp(to, "octets") &&
		!(sp_get_bit_count(in) % 8)) {
		sp_span span = sp_get_span(in);
		return sp_make_octets(span.data, span.size);
	}
	return nullptr;
}

static sp_status cast(void *state, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	const char *to = static_cast<const char *>(state);
	const char *from = sp_value_type(in[0]);
	if (!strcmp(from, to))
		return forward(emit, context, 0, in[0]);
	if (sp_emit_owned(emit, context, 0, cast_value(in[0], from, to)) ==
		SP_OK)
		return SP_OK;
	return sp_fail(diag, "cannot cast %s to %s", from, to);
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
		nullptr, cast, sp_deallocate},
	{"array.make", "Build array", items, 1, arrays, 1, types, 1, 0,
		type_setting, nullptr, array, sp_deallocate},
	{"array.index", "Array index", indexed, 2, one, 1, types, 1, 0,
		nullptr, nullptr, index_item, nullptr},
	{"array.length", "Array length", arrays, 1, lengths, 1, types, 1, 0,
		nullptr, nullptr, length, nullptr}};

const sp_action *sp_fixed_array_action()
{
	static const sp_action action = {"array.make", "Build array", items, 1,
		arrays, 1, types, 1, 0, type_setting, nullptr, fixed_array,
		sp_deallocate};
	return &action;
}

sp_status sp_builtin_register(const sp_host_v3 *host)
{
	return sp_register(host, actions, SP_COUNT(actions));
}
