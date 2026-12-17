#include "internal.h"
#include "json_value.h"
#include "memory.h"
#include "plugins/xml/xml_plugin.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

static sp_status comment(void *, uint64_t, const sp_value *const *, size_t,
	sp_emit, void *, sp_diagnostic *)
{
	return SP_OK;
}

static sp_status type_setting(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *type =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "type"));
	if (sp_type(type)) {
		if (sp_memory_has_class(1)) {
			size_t size = strlen(type) + 1;
			*state = sp_allocate_class(1, size);
			if (*state)
				memcpy(*state, type, size);
		} else {
			*state = sp_copy_string(type);
		}
	}
	yyjson_doc_free(doc);
	return *state ? SP_OK : sp_fail(diag, "invalid type");
}

static sp_status array(void *state, uint64_t, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *)
{
	char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	snprintf(type, sizeof(type), "%s[]", static_cast<const char *>(state));
	sp_value *value = sp_memory_has_class(0) ?
		sp_internal_make_sequence_class(type, in, count, 0) :
		sp_internal_make_sequence(type, in, count);
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status fixed_array(void *state, uint64_t, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	if (!sp_list_name(type, static_cast<const char *>(state), count,
			sizeof(type)))
		return sp_fail(diag, "list type exceeds size limit");
	sp_value *value = sp_memory_has_class(0) ?
		sp_internal_make_sequence_class(type, in, count, 0) :
		sp_internal_make_sequence(type, in, count);
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status index_item(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	uint64_t index = sp_get_u64(in[1]);
	if (index >= sp_get_count(in[0]))
		return SP_OK;
	return forward(emit, context, 0, sp_get_item(in[0], index));
}

static sp_status prepare_array_each(void **state, sp_settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	*state = sp_allocate_class(2, sizeof(size_t));
	return *state ? SP_OK : sp_fail(diag, "cannot allocate array cursor");
}

static sp_status each_array_item(void *state, uint64_t, bool first,
	const sp_value *const *in, size_t, sp_event_writer *writer,
	sp_diagnostic *diag)
{
	size_t &next = *static_cast<size_t *>(state);
	if (first)
		next = 0;
	size_t count = sp_get_count(in[0]);
	if (next == count)
		return SP_END;
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	const sp_value *item = sp_get_item(in[0], next);
	char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	int len = snprintf(type, sizeof(type), "tuple<u64,%s>",
		sp_value_type(item));
	if (len < 0 || static_cast<size_t>(len) >= sizeof(type))
		return sp_fail(diag, "array item tuple type exceeds limit");
	sp_value *index = sp_make_u64_class(next, 1);
	const sp_value *members[] = {index, item};
	const sp_value *pair = sp_make_tuple_class(type, members, 2, 0);
	sp_value_release(index);
	if (!pair)
		return sp_fail(diag, "cannot construct array item tuple");
	sp_status status = sp_event_push(writer, permit, &pair, 1);
	sp_value_release(pair);
	if (status != SP_OK)
		return status;
	return ++next == count ? SP_END : SP_OK;
}

static sp_status plan_array_each(sp_settings, const char *const *types,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *, sp_diagnostic *diag)
{
	if (!sp_fixed_type(types[0]))
		return sp_fail(diag, "array.each requires an exact list");
	outputs[0] = {true, 2 * sizeof(sp_value *)};
	return sp_plan_forward_member(0, "1", 0, "*") ? SP_OK : SP_ERROR;
}

sp_status sp_register_array_each(const sp_host_v5 *host)
{
	static const sp_port array_input[] = {{"array", "$A[]", 0}};
	static const sp_port item_output[] = {{"value", "tuple<u64,$A>", 0}};
	static const sp_producer producer = {
		{"array.each", "Each Array Item", array_input, 1,
			item_output, 1, nullptr, 0, 0, prepare_array_each,
			nullptr, nullptr, sp_deallocate},
		each_array_item, nullptr};
	static const sp_allocation_class classes[] = {
		{sp_composite_allocation_size("tuple<u64,bool>"), 0, 1},
		{sp_value_allocation_size(0), 0, 1},
		{sizeof(size_t), 1, 0}};
	const sp_action *action = &producer.action;
	if (host->add_producer(host->context, &producer) != SP_OK ||
	    host->add_memory_plan(host->context, action, plan_array_each) ||
	    host->add_allocation_classes(host->context, action, classes, 3) ||
	    host->require_class_outputs(host->context, action) != SP_OK)
		return SP_ERROR;
	return host->require_class_allocations(host->context, action);
}

static sp_status length(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	sp_value *value = sp_memory_has_class(0) ?
		sp_make_u64_class(sp_get_count(in[0]), 0) :
		sp_make_u64(sp_get_count(in[0]));
	return sp_emit_owned(emit, context, 0, value);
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

static sp_value *cast_bool_value(bool value, bool fixed)
{
	return fixed ? sp_make_bool_class(value, 0) : sp_make_bool(value);
}

static sp_value *cast_i64_value(int64_t value, bool fixed)
{
	return fixed ? sp_make_i64_class(value, 0) : sp_make_i64(value);
}

static sp_value *cast_u64_value(uint64_t value, bool fixed)
{
	return fixed ? sp_make_u64_class(value, 0) : sp_make_u64(value);
}

static sp_value *cast_f64_value(double value, bool fixed)
{
	return fixed ? sp_make_f64_class(value, 0) : sp_make_f64(value);
}

static sp_value *cast_text_value(const char *data, size_t size, bool fixed)
{
	return fixed ? sp_make_text_class(data, size, 0) :
		sp_make_text(data, size);
}

static sp_value *cast_octets_value(const void *data, size_t size, bool fixed)
{
	return fixed ? sp_make_octets_class(data, size, 0) :
		sp_make_octets(data, size);
}

static sp_value *cast_bits_value(const void *data, size_t count, bool fixed)
{
	return fixed ? sp_make_bits_class(data, count, 0) :
		sp_make_bits(data, count);
}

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

static sp_status round_type_setting(void **state, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag)
{
	sp_status status = type_setting(state, settings, in, count, diag);
	if (status != SP_OK)
		return status;
	const char *type = static_cast<const char *>(*state);
	if (!strcmp(type, "i64") || !strcmp(type, "u64"))
		return SP_OK;
	sp_deallocate(*state);
	*state = nullptr;
	return sp_fail(diag, "round requires i64 or u64 output");
}

static sp_value *cast_string(const sp_value *in, const char *to, bool fixed)
{
	sp_span span = sp_get_span(in);
	const char *text = reinterpret_cast<const char *>(span.data);
	if (!strcmp(to, "octets"))
		return cast_octets_value(span.data, span.size, fixed);
	if (!text || memchr(text, 0, span.size))
		return nullptr;
	if (!strcmp(to, "bool")) {
		if (!strcmp(text, "true") || !strcmp(text, "false"))
			return cast_bool_value(text[0] == 't', fixed);
		return nullptr;
	}
	if (!decimal_text(text))
		return nullptr;
	char *end = nullptr;
	errno = 0;
	switch (numeric_type(to)) {
	case REAL: {
		double number = strtod(text, &end);
		return !errno && !*end && isfinite(number) ?
			cast_f64_value(number, fixed) : nullptr;
	}
	case SIGNED: {
		int64_t number = strtoll(text, &end, 10);
		return !errno && !*end ? cast_i64_value(number, fixed)
		                       : nullptr;
	}
	case UNSIGNED: {
		if (*text == '-')
			return nullptr;
		uint64_t number = strtoull(text, &end, 10);
		return !errno && !*end ? cast_u64_value(number, fixed)
		                       : nullptr;
	}
	default:
		return nullptr;
	}
}

static sp_value *cast_signed(int64_t number, number_type to, bool fixed)
{
	if (to == UNSIGNED)
		return number >= 0 ? cast_u64_value(number, fixed) : nullptr;
	double exact = number;
	return exact < 0x1p63 && static_cast<int64_t>(exact) == number
		       ? cast_f64_value(exact, fixed)
		       : nullptr;
}

static sp_value *cast_unsigned(uint64_t number, number_type to, bool fixed)
{
	if (to == SIGNED)
		return number <= INT64_MAX ? cast_i64_value(number, fixed)
		                           : nullptr;
	if (to == UNSIGNED)
		return cast_u64_value(number, fixed);
	double exact = number;
	return exact < 0x1p64 && static_cast<uint64_t>(exact) == number
		       ? cast_f64_value(exact, fixed)
		       : nullptr;
}

static sp_value *cast_real(double number, number_type to, bool fixed)
{
	if (trunc(number) != number)
		return nullptr;
	if (to == SIGNED)
		return number >= -0x1p63 && number < 0x1p63
		               ? cast_i64_value(static_cast<int64_t>(number),
		                                fixed)
		               : nullptr;
	return number >= 0 && number < 0x1p64
		       ? cast_u64_value(static_cast<uint64_t>(number), fixed)
		       : nullptr;
}

static sp_value *cast_number(const sp_value *in, const char *from,
	number_type to, bool fixed)
{
	if (!strcmp(from, "bool"))
		return cast_unsigned(sp_get_bool(in), to, fixed);
	switch (numeric_type(from)) {
	case SIGNED:
		return cast_signed(sp_get_i64(in), to, fixed);
	case UNSIGNED:
		return cast_unsigned(sp_get_u64(in), to, fixed);
	case REAL:
		return cast_real(sp_get_f64(in), to, fixed);
	default:
		return nullptr;
	}
}

static sp_value *format_scalar(const yyjson_val *value, bool fixed)
{
	size_t size;
	char *text = yyjson_val_write(value, 0, &size);
	if (!text)
		return nullptr;
	sp_value *result = cast_text_value(text, size, fixed);
	free(text);
	return result;
}

static sp_value *cast_text(const sp_value *in, const char *from, bool fixed)
{
	if (!strcmp(from, "xml")) {
		sp_span xml = sp_xml_text(in);
		return xml.data
		               ? cast_text_value(reinterpret_cast<const char *>(
		                                         xml.data),
		                                 xml.size, fixed)
		               : nullptr;
	}
	if (!strcmp(from, "octets") ||
		(!strcmp(from, "bits") && !(sp_get_bit_count(in) % 8))) {
		sp_span span = sp_get_span(in);
		return cast_text_value(
		        reinterpret_cast<const char *>(span.data), span.size,
		        fixed);
	}
	if (!strcmp(from, "json")) {
		yyjson_val *value = sp_get_json(in);
		return yyjson_is_num(value) || yyjson_is_bool(value)
			       ? format_scalar(value, fixed)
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
	return format_scalar(&scalar, fixed);
}

static sp_value *cast_value(const sp_value *in, const char *from,
	const char *to, bool fixed)
{
	if (!strcmp(to, "text"))
		return cast_text(in, from, fixed);
	if (!strcmp(from, "text"))
		return cast_string(in, to, fixed);
	number_type target = numeric_type(to);
	if (target != NOT_NUMBER)
		return cast_number(in, from, target, fixed);
	if (!strcmp(from, "octets") && !strcmp(to, "bits")) {
		sp_span span = sp_get_span(in);
		if (span.size > SIZE_MAX / 8)
			return nullptr;
		return cast_bits_value(span.data, span.size * 8, fixed);
	}
	if (!strcmp(from, "bits") && !strcmp(to, "octets") &&
		!(sp_get_bit_count(in) % 8)) {
		sp_span span = sp_get_span(in);
		return cast_octets_value(span.data, span.size, fixed);
	}
	return nullptr;
}

static sp_status round_to_integer(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	double value = round(sp_get_f64(in[0]));
	const char *type = static_cast<const char *>(state);
	sp_value *result = nullptr;
	if (!isfinite(value))
		return sp_fail(diag, "rounded value is not finite");
	if (!strcmp(type, "i64")) {
		if (value < -0x1p63 || value >= 0x1p63)
			return sp_fail(diag, "rounded value exceeds i64 range");
		result = sp_make_i64_class(static_cast<int64_t>(value), 0);
	} else {
		if (value < 0 || value >= 0x1p64)
			return sp_fail(diag, "rounded value exceeds u64 range");
		result = sp_make_u64_class(static_cast<uint64_t>(value), 0);
	}
	return sp_emit_owned(emit, context, 0, result);
}

static sp_status cast(void *state, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	const char *to = static_cast<const char *>(state);
	const char *from = sp_value_type(in[0]);
	bool fixed = sp_memory_has_class(0);
	if (sp_output_is_buffered(0)) {
		sp_value *value = sp_buffer_cast_class(in[0], to, 0, diag);
		return sp_emit_owned(emit, context, 0, value);
	}
	if (!strcmp(from, to)) {
		if (!fixed)
			return forward(emit, context, 0, in[0]);
		sp_value *copy = nullptr;
		if (!strcmp(to, "bool"))
			copy = cast_bool_value(sp_get_bool(in[0]), true);
		else if (!strcmp(to, "i64"))
			copy = cast_i64_value(sp_get_i64(in[0]), true);
		else if (!strcmp(to, "u64"))
			copy = cast_u64_value(sp_get_u64(in[0]), true);
		else if (!strcmp(to, "f64"))
			copy = cast_f64_value(sp_get_f64(in[0]), true);
		else {
			sp_span span = sp_get_span(in[0]);
			if (!strcmp(to, "text"))
				copy = cast_text_value(
				        reinterpret_cast<const char *>(
				                span.data),
				        span.size, true);
			else if (!strcmp(to, "octets"))
				copy = cast_octets_value(span.data, span.size,
				                         true);
			else if (!strcmp(to, "bits"))
				copy = cast_bits_value(span.data,
					sp_get_bit_count(in[0]), true);
		}
		return sp_emit_owned(emit, context, 0, copy);
	}
	if (sp_emit_owned(emit, context, 0,
	                  cast_value(in[0], from, to, fixed)) == SP_OK)
		return SP_OK;
	return sp_fail(diag, "cannot cast %s to %s", from, to);
}

static bool cast_scalar_type(const char *type)
{
	return !strcmp(type, "bool") || !strcmp(type, "i64") ||
		!strcmp(type, "u64") || !strcmp(type, "f64");
}

static bool cast_buffer_type(const char *type)
{
	return !strcmp(type, "text") || !strcmp(type, "octets");
}

static bool cast_byte_type(const char *type)
{
	return cast_buffer_type(type) || !strcmp(type, "bits");
}

sp_status sp_builtin_cast_plan(sp_settings, const char *const *input_types,
	const sp_value_bound *inputs, size_t input_count,
	const char *const *output_types, sp_value_bound *outputs,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	if (input_count != 1 || output_count != 1)
		return sp_fail(diag, "invalid cast memory plan");
	*memory = {};
	if (!sp_memory_required(SP_TYPE_MAX_BYTES + 1u, 1,
		&memory->persistent_bytes))
		return sp_fail(diag, "cast memory plan exceeds limits");
	outputs[0] = {};
	const char *from = input_types[0];
	const char *to = output_types[0];
	if (cast_scalar_type(to) &&
		(cast_scalar_type(from) || !strcmp(from, "text"))) {
		sp_plan_borrowed_input(0);
		sp_plan_fresh_output(0, 0);
		outputs[0] = {true, 0};
	} else if (!strcmp(to, "text") &&
		(cast_scalar_type(from) || !strcmp(from, "json"))) {
		/* yyjson formats an IEEE double in at most 64 bytes. */
		sp_plan_borrowed_input(0);
		outputs[0] = {true, 64};
	} else if (cast_buffer_type(to) && cast_buffer_type(from) &&
		(!inputs[0].bounded || sp_plan_input_buffered(0))) {
		size_t capacity = sp_plan_buffered_output(0);
		outputs[0] = {capacity != 0, capacity};
	} else if (cast_byte_type(to) && cast_byte_type(from) &&
		inputs[0].bounded &&
		(strcmp(to, "bits") || strcmp(from, "octets") ||
		 inputs[0].bytes <= SIZE_MAX / 8)) {
		outputs[0] = {true, inputs[0].bytes};
	}
	return SP_OK;
}

const sp_allocation_class *sp_builtin_cast_class()
{
	static const sp_allocation_class allocations[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{SP_TYPE_MAX_BYTES + 1u, 1, 0}};
	return allocations;
}

static const sp_setting types[] = {{"type", "text", 1}};
static const sp_port one[] = {{"value", "$type", 0}};
static const sp_port any[] = {{"value", "any", 0}};
static const sp_port real[] = {{"value", "f64", 0}};
static const sp_port branches[] = {
	{"true", "$type", SP_OPTIONAL}, {"false", "$type", SP_OPTIONAL}};
static const sp_port optional_one[] = {{"value", "$type", SP_OPTIONAL}};
static const sp_port tested[] = {{"test", "bool", 0}, {"value", "$type", 0}};
static const sp_port options[] = {{"item", "$type", SP_OPTIONAL | SP_INDEXED}};
static const sp_port items[] = {{"item", "$type", SP_INDEXED}};
static const sp_port arrays[] = {{"array", "$type[]", 0}};
static const sp_port indexed[] = {{"array", "$type[]", 0}, {"index", "u64", 0}};
static const sp_port lengths[] = {{"length", "u64", 0}};

enum arithmetic_operation { ADD, SUBTRACT, MULTIPLY, DIVIDE };

static sp_status arithmetic(arithmetic_operation op, const sp_value *const *in,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	const char *type = sp_value_type(in[0]);
	auto integer = [&](auto left, auto right, auto make_value) {
		decltype(left) result = 0;
		bool overflow = false;
		switch (op) {
		case ADD:
			overflow = __builtin_add_overflow(left, right, &result);
			break;
		case SUBTRACT:
			overflow = __builtin_sub_overflow(left, right, &result);
			break;
		case MULTIPLY:
			overflow = __builtin_mul_overflow(left, right, &result);
			break;
		case DIVIDE:
			if (!right)
				return sp_fail(diag, "division by zero");
			result = left / right;
			break;
		}
		if (overflow)
			return sp_fail(diag, "%s arithmetic overflow", type);
		return sp_emit_owned(emit, context, 0, make_value(result, 0));
	};

	switch (numeric_type(type)) {
	case SIGNED: {
		int64_t left = sp_get_i64(in[0]), right = sp_get_i64(in[1]);
		if (op == DIVIDE && left == INT64_MIN && right == -1)
			return sp_fail(diag, "i64 division overflow");
		return integer(left, right, sp_make_i64_class);
	}
	case UNSIGNED:
		return integer(sp_get_u64(in[0]), sp_get_u64(in[1]),
			sp_make_u64_class);
	case REAL:
		break;
	default:
		return sp_fail(diag, "invalid arithmetic type %s", type);
	}

	double left = sp_get_f64(in[0]), right = sp_get_f64(in[1]);
	double result = 0;
	switch (op) {
	case ADD:
		result = left + right;
		break;
	case SUBTRACT:
		result = left - right;
		break;
	case MULTIPLY:
		result = left * right;
		break;
	case DIVIDE:
		if (right == 0)
			return sp_fail(diag, "division by zero");
		result = left / right;
		break;
	}
	if (!isfinite(result))
		return sp_fail(diag, "f64 arithmetic overflow");
	return sp_emit_owned(emit, context, 0, sp_make_f64_class(result, 0));
}

static sp_status add(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return arithmetic(ADD, in, emit, context, diag);
}

static sp_status subtract(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return arithmetic(SUBTRACT, in, emit, context, diag);
}

static sp_status multiply(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return arithmetic(MULTIPLY, in, emit, context, diag);
}

static sp_status divide(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return arithmetic(DIVIDE, in, emit, context, diag);
}

static sp_status equal(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const char *type = sp_value_type(in[0]);
	bool result;
	switch (numeric_type(type)) {
	case SIGNED:
		result = sp_get_i64(in[0]) == sp_get_i64(in[1]);
		break;
	case UNSIGNED:
		result = sp_get_u64(in[0]) == sp_get_u64(in[1]);
		break;
	case REAL:
		result = sp_get_f64(in[0]) == sp_get_f64(in[1]);
		break;
	default:
		return sp_fail(diag, "invalid equality type %s", type);
	}
	return sp_emit_owned(emit, context, 0, sp_make_bool_class(result, 0));
}

static sp_status utc(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	if (!in[0])
		return SP_OK;
	int64_t epoch = sp_get_i64(in[0]);
	time_t seconds = static_cast<time_t>(epoch);
	if (static_cast<int64_t>(seconds) != epoch)
		return sp_fail(diag, "UTC time is outside the platform range");
	tm calendar = {};
	if (!gmtime_r(&seconds, &calendar) || calendar.tm_year < -1900)
		return sp_fail(diag, "UTC time cannot be converted");
	const uint64_t fields[] = {
		static_cast<uint64_t>(calendar.tm_year + 1900),
		static_cast<uint64_t>(calendar.tm_mon + 1),
		static_cast<uint64_t>(calendar.tm_mday),
		static_cast<uint64_t>(calendar.tm_hour),
		static_cast<uint64_t>(calendar.tm_min),
		static_cast<uint64_t>(calendar.tm_sec),
	};
	for (size_t i = 0; i < SP_COUNT(fields); ++i)
		if (sp_emit_owned(emit, context, i,
			sp_make_u64_class(fields[i], i)) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}

static sp_status plan_arithmetic(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *output_types,
	sp_value_bound *outputs, size_t, sp_action_memory *,
	sp_diagnostic *diag)
{
	if (numeric_type(output_types[0]) == NOT_NUMBER)
		return sp_fail(diag, "arithmetic requires i64, u64, or f64");
	outputs[0] = {true, 0};
	return sp_plan_borrowed_input(0) && sp_plan_borrowed_input(1) &&
		sp_plan_fresh_output(0, 0) ? SP_OK : SP_ERROR;
}

static sp_status plan_round(sp_settings settings,
	const char *const *input_types, const sp_value_bound *inputs,
	size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count != 1 || output_count != 1 ||
		strcmp(input_types[0], "f64") ||
		(strcmp(output_types[0], "i64") &&
		 strcmp(output_types[0], "u64")))
		return sp_fail(diag, "round requires f64 input and i64 or u64 output");
	return sp_builtin_cast_plan(settings, input_types, inputs, input_count,
		output_types, outputs, output_count, memory, diag);
}

static sp_status plan_equal(sp_settings, const char *const *input_types,
	const sp_value_bound *, size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *,
	sp_diagnostic *diag)
{
	if (input_count != 2 || output_count != 1 ||
		strcmp(input_types[0], input_types[1]) ||
		numeric_type(input_types[0]) == NOT_NUMBER ||
		strcmp(output_types[0], "bool"))
		return sp_fail(diag, "equal requires matching numeric inputs");
	outputs[0] = {true, 0};
	return sp_plan_borrowed_input(0) && sp_plan_borrowed_input(1) &&
		sp_plan_fresh_output(0, 0) ? SP_OK : SP_ERROR;
}

static sp_status plan_utc(sp_settings, const char *const *input_types,
	const sp_value_bound *, size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *,
	sp_diagnostic *diag)
{
	if (input_count != 1 || output_count != 6 ||
		strcmp(input_types[0], "i64"))
		return sp_fail(diag, "UTC calendar requires an i64 epoch");
	for (size_t i = 0; i < output_count; ++i) {
		if (strcmp(output_types[i], "u64"))
			return sp_fail(diag, "UTC calendar produces u64 fields");
		outputs[i] = {true, 0};
	}
	return sp_plan_borrowed_input(0) && sp_plan_fresh_output(0, 0) &&
		sp_plan_fresh_output(1, 1) && sp_plan_fresh_output(2, 2) &&
		sp_plan_fresh_output(3, 3) && sp_plan_fresh_output(4, 4) &&
		sp_plan_fresh_output(5, 5) ? SP_OK : SP_ERROR;
}

sp_status sp_register_arithmetic(const sp_host_v5 *host)
{
	static const sp_port operands[] = {
		{"left", "$type", 0}, {"right", "$type", 0}};
	static const sp_port bool_result[] = {{"value", "bool", 0}};
	static const sp_action cards[] = {
		{"core.add", "Add", operands, 2, one, 1, types, 1, 0,
		 nullptr, nullptr, add, nullptr},
		{"core.subtract", "Subtract", operands, 2, one, 1, types, 1, 0,
		 nullptr, nullptr, subtract, nullptr},
		{"core.multiply", "Multiply", operands, 2, one, 1, types, 1, 0,
		 nullptr, nullptr, multiply, nullptr},
		{"core.divide", "Divide", operands, 2, one, 1, types, 1, 0,
		 nullptr, nullptr, divide, nullptr}
	};
	static const sp_action equal_card = {
		"core.equal", "Equal", operands, 2, bool_result, 1, types, 1, 0,
		nullptr, nullptr, equal, nullptr};
	static const sp_action round_card = {
		"core.round", "Round", real, 1, one, 1, types, 1, 0,
		round_type_setting, nullptr, round_to_integer, sp_deallocate};
	static const sp_allocation_class scalar = {
		sp_value_allocation_size(0), 0, 1};
	for (const auto &card : cards) {
		if (host->add_action(host->context, &card) ||
		    host->add_memory_plan(host->context, &card,
					  plan_arithmetic) ||
		    host->add_allocation_classes(host->context, &card,
						 &scalar, 1) ||
		    host->require_class_outputs(host->context, &card) ||
		    host->require_class_allocations(host->context, &card))
			return SP_ERROR;
	}
	if (host->add_action(host->context, &equal_card) ||
	    host->add_memory_plan(host->context, &equal_card, plan_equal) ||
	    host->add_allocation_classes(host->context, &equal_card, &scalar, 1) ||
	    host->require_class_outputs(host->context, &equal_card) ||
	    host->require_class_allocations(host->context, &equal_card))
		return SP_ERROR;
	const sp_allocation_class *classes = sp_builtin_cast_class();
	if (host->add_action(host->context, &round_card) ||
	    host->add_memory_plan(host->context, &round_card, plan_round) ||
	    host->add_allocation_classes(host->context, &round_card, classes, 2) ||
	    host->require_class_outputs(host->context, &round_card) ||
	    host->require_class_allocations(host->context, &round_card))
		return SP_ERROR;
	return SP_OK;
}

static uint32_t burtle_rotate(uint32_t value, unsigned shift)
{
	return (value << shift) | (value >> (32 - shift));
}

static void burtle_mix(uint32_t *a, uint32_t *b, uint32_t *c)
{
	*a -= *c;
	*a ^= burtle_rotate(*c, 4);
	*c += *b;
	*b -= *a;
	*b ^= burtle_rotate(*a, 6);
	*a += *c;
	*c -= *b;
	*c ^= burtle_rotate(*b, 8);
	*b += *a;
	*a -= *c;
	*a ^= burtle_rotate(*c, 16);
	*c += *b;
	*b -= *a;
	*b ^= burtle_rotate(*a, 19);
	*a += *c;
	*c -= *b;
	*c ^= burtle_rotate(*b, 4);
	*b += *a;
}

static void burtle_final(uint32_t *a, uint32_t *b, uint32_t *c)
{
	*c ^= *b;
	*c -= burtle_rotate(*b, 14);
	*a ^= *c;
	*a -= burtle_rotate(*c, 11);
	*b ^= *a;
	*b -= burtle_rotate(*a, 25);
	*c ^= *b;
	*c -= burtle_rotate(*b, 16);
	*a ^= *c;
	*a -= burtle_rotate(*c, 4);
	*b ^= *a;
	*b -= burtle_rotate(*a, 14);
	*c ^= *b;
	*c -= burtle_rotate(*b, 24);
}

static uint32_t burtle_word(const uint8_t *data)
{
	return static_cast<uint32_t>(data[0]) |
		static_cast<uint32_t>(data[1]) << 8 |
		static_cast<uint32_t>(data[2]) << 16 |
		static_cast<uint32_t>(data[3]) << 24;
}

/* Bob Jenkins' lookup3 hashlittle algorithm, with an initial value of zero. */
static uint32_t burtle_hash(const uint8_t *data, size_t size)
{
	uint32_t a = UINT32_C(0xdeadbeef) + static_cast<uint32_t>(size);
	uint32_t b = a;
	uint32_t c = a;
	while (size > 12) {
		a += burtle_word(data);
		b += burtle_word(data + 4);
		c += burtle_word(data + 8);
		burtle_mix(&a, &b, &c);
		size -= 12;
		data += 12;
	}
	switch (size) {
	case 12:
		c += static_cast<uint32_t>(data[11]) << 24;
		[[fallthrough]];
	case 11:
		c += static_cast<uint32_t>(data[10]) << 16;
		[[fallthrough]];
	case 10:
		c += static_cast<uint32_t>(data[9]) << 8;
		[[fallthrough]];
	case 9:
		c += data[8];
		[[fallthrough]];
	case 8:
		b += static_cast<uint32_t>(data[7]) << 24;
		[[fallthrough]];
	case 7:
		b += static_cast<uint32_t>(data[6]) << 16;
		[[fallthrough]];
	case 6:
		b += static_cast<uint32_t>(data[5]) << 8;
		[[fallthrough]];
	case 5:
		b += data[4];
		[[fallthrough]];
	case 4:
		a += static_cast<uint32_t>(data[3]) << 24;
		[[fallthrough]];
	case 3:
		a += static_cast<uint32_t>(data[2]) << 16;
		[[fallthrough]];
	case 2:
		a += static_cast<uint32_t>(data[1]) << 8;
		[[fallthrough]];
	case 1:
		a += data[0];
		break;
	case 0:
		return c;
	}
	burtle_final(&a, &b, &c);
	return c;
}

static bool burtle_bits_setting(sp_settings settings, uint32_t *out)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	yyjson_val *bits = yyjson_obj_get(root, "bits");
	bool valid = yyjson_is_obj(root) && yyjson_is_uint(bits) &&
		yyjson_get_uint(bits) > 0 && yyjson_get_uint(bits) <= 32;
	if (valid)
		*out = static_cast<uint32_t>(yyjson_get_uint(bits));
	yyjson_doc_free(doc);
	return valid;
}

static sp_status burtle_bits(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	uint32_t value = 0;
	if (!burtle_bits_setting(settings, &value))
		return sp_fail(diag, "Burtle hash requires bits between 1 and 32");
	*state = sp_allocate_class(1, sizeof(value));
	if (!*state)
		return sp_fail(diag, "could not allocate Burtle hash state");
	*static_cast<uint32_t *>(*state) = value;
	return SP_OK;
}

static sp_status burtle_hash_value(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	sp_span text = sp_get_span(in[0]);
	uint32_t value = burtle_hash(text.data, text.size);
	uint32_t bits = *static_cast<uint32_t *>(state);
	if (bits < 32)
		value &= (UINT32_C(1) << bits) - 1;
	sp_value *result = sp_make_u64_class(value, 0);
	return result ? sp_emit_owned(emit, context, 0, result) :
		sp_fail(diag, "could not publish Burtle hash");
}

static sp_status plan_burtle(sp_settings settings, const char *const *types,
	const sp_value_bound *, size_t input_count, const char *const *out_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	uint32_t bits = 0;
	if (!burtle_bits_setting(settings, &bits))
		return sp_fail(diag, "Burtle hash requires bits between 1 and 32");
	if (input_count != 1 || output_count != 1 || !outputs || !memory ||
		strcmp(types[0], "text") || strcmp(out_types[0], "u64"))
		return sp_fail(diag, "Burtle hash requires text input and u64 output");
	*memory = {};
	outputs[0] = {true, 0};
	return sp_plan_borrowed_input(0) && sp_plan_fresh_output(0, 0) ?
		SP_OK : SP_ERROR;
}

sp_status sp_register_burtle(const sp_host_v5 *host)
{
	static const sp_port text[] = {{"value", "text", 0}};
	static const sp_port output[] = {{"value", "u64", 0}};
	static const sp_setting settings[] = {{"bits", "u64", 1}};
	static const sp_action card = {"core.burtle-hash", "Burtle Hash", text,
		SP_COUNT(text), output, SP_COUNT(output), settings,
		SP_COUNT(settings), 0, burtle_bits, nullptr, burtle_hash_value,
		sp_deallocate};
	static const sp_allocation_class classes[] = {
		{sp_value_allocation_size(0), 0, 1}, {sizeof(uint32_t), 1, 0}};
	return host->add_action(host->context, &card) == SP_OK &&
		host->add_memory_plan(host->context, &card, plan_burtle) == SP_OK &&
		host->add_allocation_classes(host->context, &card, classes,
			SP_COUNT(classes)) == SP_OK &&
		host->require_class_outputs(host->context, &card) == SP_OK &&
		host->require_class_allocations(host->context, &card) == SP_OK ?
		SP_OK : SP_ERROR;
}

sp_status sp_register_utc(const sp_host_v5 *host)
{
	static const sp_port epoch[] = {{"seconds", "i64", SP_OPTIONAL}};
	static const sp_port fields[] = {
		{"year", "u64", SP_OPTIONAL}, {"month", "u64", SP_OPTIONAL},
		{"day", "u64", SP_OPTIONAL}, {"hour", "u64", SP_OPTIONAL},
		{"minute", "u64", SP_OPTIONAL}, {"second", "u64", SP_OPTIONAL},
	};
	static const sp_action card = {"core.utc", "UTC Calendar", epoch, 1,
		fields, SP_COUNT(fields), nullptr, 0, 0, nullptr, nullptr, utc,
		nullptr};
	static const sp_allocation_class classes[] = {
		{sp_value_allocation_size(0), 0, 1},
		{sp_value_allocation_size(0), 0, 1},
		{sp_value_allocation_size(0), 0, 1},
		{sp_value_allocation_size(0), 0, 1},
		{sp_value_allocation_size(0), 0, 1},
		{sp_value_allocation_size(0), 0, 1},
	};
	return host->add_action(host->context, &card) == SP_OK &&
		host->add_memory_plan(host->context, &card, plan_utc) == SP_OK &&
		host->add_allocation_classes(host->context, &card, classes,
			SP_COUNT(classes)) == SP_OK &&
		host->require_class_outputs(host->context, &card) == SP_OK &&
		host->require_class_allocations(host->context, &card) == SP_OK ?
		SP_OK : SP_ERROR;
}

struct timer_state {
	uint64_t period;
	uint64_t count;
	uint64_t emitted;
	timespec next;
};

static sp_status prepare_timer(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	auto *timer = static_cast<timer_state *>(
		sp_allocate_class(0, sizeof(timer_state)));
	if (timer) {
		timer->period = yyjson_get_uint(yyjson_obj_get(root, "period"));
		timer->count = yyjson_get_uint(yyjson_obj_get(root, "count"));
		timer->emitted = 0;
		timer->next = {};
	}
	yyjson_doc_free(doc);
	*state = timer;
	return timer ? SP_OK : sp_fail(diag, "could not allocate timer state");
}

static bool timer_due(const timer_state *timer, const timespec *now)
{
	return now->tv_sec > timer->next.tv_sec ||
		(now->tv_sec == timer->next.tv_sec &&
		 now->tv_nsec >= timer->next.tv_nsec);
}

static sp_status poll_timer(void *state, uint64_t, bool first,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *diag)
{
	auto *timer = static_cast<timer_state *>(state);
	timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now))
		return sp_fail(diag, "could not read monotonic clock");
	if (!first && timer->period && !timer_due(timer, &now))
		return SP_IDLE;
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	const sp_value *event[] = {nullptr};
	if (sp_event_push(writer, permit, event, SP_COUNT(event)) != SP_OK)
		return SP_ERROR;
	++timer->emitted;
	if ((!timer->period && !timer->count) ||
	    (timer->count && timer->emitted == timer->count))
		return SP_END;
	uint64_t seconds = timer->period / 1000;
	uint64_t nanoseconds = (timer->period % 1000) * UINT64_C(1000000);
	timer->next.tv_sec = now.tv_sec + static_cast<time_t>(seconds);
	timer->next.tv_nsec = now.tv_nsec + static_cast<long>(nanoseconds);
	if (timer->next.tv_nsec >= 1000000000L) {
		++timer->next.tv_sec;
		timer->next.tv_nsec -= 1000000000L;
	}
	return SP_OK;
}

static sp_status plan_timer(sp_settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count || output_count != 1)
		return sp_fail(diag, "Timer requires one event output");
	outputs[0] = {true, 0};
	*memory = {};
	return SP_OK;
}

sp_status sp_register_timer(const sp_host_v5 *host)
{
	static const sp_setting settings[] = {
		{"period", "u64", 0}, {"count", "u64", 0}};
	static const sp_port output[] = {{"event", "bool", SP_OPTIONAL}};
	static const sp_producer producer = {
		{"core.timer", "Timer", nullptr, 0, output, SP_COUNT(output),
			settings, SP_COUNT(settings), SP_SOURCE, prepare_timer, nullptr,
			nullptr, sp_deallocate},
		poll_timer, nullptr};
	static const sp_allocation_class classes[] = {
		{sizeof(timer_state), 1, 0}};
	const sp_action *action = &producer.action;
	return host->add_producer(host->context, &producer) == SP_OK &&
		host->add_memory_plan(host->context, action, plan_timer) == SP_OK &&
		host->add_allocation_classes(host->context, action, classes,
			SP_COUNT(classes)) == SP_OK &&
		host->require_class_allocations(host->context, action) == SP_OK ?
		SP_OK : SP_ERROR;
}

static const sp_setting comment_settings[] = {{"text", "text", 1}};

static sp_status plan_comment(sp_settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count || output_count)
		return sp_fail(diag, "Comment has no ports");
	*memory = {};
	return SP_OK;
}

sp_status sp_register_comment(const sp_host_v5 *host)
{
	static const sp_action card = {"core.comment", "Comment", nullptr, 0,
		nullptr, 0, comment_settings, SP_COUNT(comment_settings),
		SP_STARTUP, nullptr, nullptr, comment, nullptr};
	return host->add_action(host->context, &card) == SP_OK &&
		host->add_memory_plan(host->context, &card, plan_comment) == SP_OK &&
		host->require_class_allocations(host->context, &card) == SP_OK ?
		SP_OK : SP_ERROR;
}

static const sp_action actions[] = {
	{"core.constant", "Constant", one, 1, one, 1, types, 1, SP_STARTUP,
		nullptr, nullptr, constant, nullptr},
	{"core.condition", "Condition", tested, 2, branches, 2, types, 1, 0,
		nullptr, nullptr, condition, nullptr},
	{"core.fallback", "Ordered fallback", options, 1, optional_one, 1,
		types, 1, 0, nullptr, nullptr, fallback, nullptr},
	{"core.cast", "Checked cast", any, 1, one, 1, types, 1, 0, type_setting,
		nullptr, cast, sp_deallocate},
	{"array.make", "Build array", items, 1, arrays, 1, types, 1, 0,
		type_setting, nullptr, array, sp_deallocate},
	{"array.index", "Array index", indexed, 2, optional_one, 1, types, 1, 0,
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
