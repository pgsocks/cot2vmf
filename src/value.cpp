#include "plugin_support.h"
#include "buffer_plan.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static thread_local sp_buffer_plan *active_plan;

sp_buffer_plan *sp_use_buffer_plan(sp_buffer_plan *plan)
{
	sp_buffer_plan *previous = active_plan;
	active_plan = plan;
	return previous;
}

bool sp_plan_input_buffered(size_t port)
{
	return active_plan && port < 64 &&
		(active_plan->inputs & (UINT64_C(1) << port));
}

size_t sp_plan_buffered_output(size_t port)
{
	if (!active_plan || !active_plan->capacity)
		return 0;
	if (port >= active_plan->output_count || port >= 64) {
		active_plan->invalid = true;
		return 0;
	}
	active_plan->outputs |= UINT64_C(1) << port;
	return active_plan->capacity;
}

static bool reject_lifetime()
{
	if (active_plan)
		active_plan->invalid = true;
	return false;
}

static bool valid_plan_class(size_t index)
{
	return active_plan && index < active_plan->class_count &&
		index < SP_ALLOCATION_CLASS_LIMIT;
}

bool sp_plan_callback_scratch(size_t class_index)
{
	if (!valid_plan_class(class_index) ||
		active_plan->lifetimes.fresh_ports[class_index])
		return reject_lifetime();
	active_plan->lifetimes.scratch_classes |= UINT32_C(1) << class_index;
	return true;
}

bool sp_plan_fresh_output(size_t class_index, size_t port)
{
	if (!valid_plan_class(class_index) || port >= SP_PORT_LIMIT ||
		port >= active_plan->output_count)
		return reject_lifetime();
	sp_class_lifetimes *lifetimes = &active_plan->lifetimes;
	uint8_t previous = lifetimes->fresh_ports[class_index];
	if ((lifetimes->scratch_classes & (UINT32_C(1) << class_index)) ||
		(previous && previous != port + 1))
		return reject_lifetime();
	lifetimes->fresh_ports[class_index] = static_cast<uint8_t>(port + 1);
	return true;
}

bool sp_plan_borrowed_input(size_t port)
{
	if (!active_plan || port >= active_plan->input_count ||
		port >= SP_PORT_LIMIT)
		return reject_lifetime();
	active_plan->lifetimes.borrowed_inputs |= UINT64_C(1) << port;
	return true;
}

bool sp_copy_span(const sp_value *value, void *buffer, size_t capacity,
	size_t *size)
{
	if (!size)
		return false;
	sp_span span = sp_get_span(value);
	if (!span.data) {
		*size = 0;
		return false;
	}
	*size = span.size;
	if (span.size > capacity || (!buffer && span.size))
		return false;
	if (span.size)
		memcpy(buffer, span.data, span.size);
	return true;
}

sp_span sp_unsafe_get_span(const sp_value *value)
{
	return sp_get_span(value);
}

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

yyjson_mut_val *sp_hex(yyjson_mut_doc *doc, const void *data, size_t size)
{
	if (size > (SIZE_MAX - 1) / 2)
		return nullptr;
	static const char digits[] = "0123456789abcdef";
	char *hex = static_cast<char *>(sp_allocate(size * 2 + 1));
	if (!hex)
		return nullptr;
	const uint8_t *bytes = static_cast<const uint8_t *>(data);
	for (size_t i = 0; i < size; ++i) {
		hex[i * 2] = digits[bytes[i] >> 4];
		hex[i * 2 + 1] = digits[bytes[i] & 15];
	}
	hex[size * 2] = 0;
	yyjson_mut_val *result = yyjson_mut_strncpy(doc, hex, size * 2);
	sp_deallocate(hex);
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

sp_status sp_register(
	const sp_host_v3 *host, const sp_action *actions, size_t count)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_action)
		return SP_ERROR;
	for (size_t i = 0; i < count; ++i)
		if (host->add_action(host->context, actions + i) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}
