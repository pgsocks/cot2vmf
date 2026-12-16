#include "internal.h"
#include "plugins/support/plugin_support.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct integer_format {
	uint8_t width;
	bool little_endian;
};

struct octet_padding {
	size_t alignment;
	uint8_t fill;
};

struct tcp_sender {
	int fd;
	bool connected;
	sockaddr_in address;
};

static bool bounded_octets(const sp_value_bound *input, size_t count,
	size_t *total)
{
	*total = 0;
	for (size_t i = 0; i < count; ++i) {
		if (!input[i].bounded || input[i].bytes > SIZE_MAX - *total)
			return false;
		size_t next = *total + input[i].bytes;
		if (next == SIZE_MAX || !sp_value_allocation_size(next + 1))
			return false;
		*total = next;
	}
	return true;
}

static sp_status octets_join(void *, uint64_t, const sp_value *const *input,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	size_t size = 0;
	for (size_t i = 0; i < count; ++i) {
		sp_span part = sp_get_span(input[i]);
		if (!part.data || part.size > SIZE_MAX - size)
			return sp_fail(diag, "octet concatenation exceeds limits");
		size_t next = size + part.size;
		if (next == SIZE_MAX || !sp_value_allocation_size(next + 1))
			return sp_fail(diag, "octet concatenation exceeds limits");
		size = next;
	}
	void *data = nullptr;
	sp_value *result = sp_internal_octets_buffer_class(size, 0, &data);
	if (!result)
		return sp_fail(diag, "could not allocate octet concatenation");
	auto *out = static_cast<uint8_t *>(data);
	for (size_t i = 0, offset = 0; i < count; ++i) {
		sp_span part = sp_get_span(input[i]);
		memcpy(out + offset, part.data, part.size);
		offset += part.size;
	}
	if (!sp_internal_octets_buffer_finish(result, size)) {
		sp_value_release(result);
		return sp_fail(diag, "could not finish octet concatenation");
	}
	return sp_emit_owned(emit, context, 0, result);
}

static sp_status plan_octets_join(sp_settings, const char *const *types,
	const sp_value_bound *inputs, size_t input_count,
	const char *const *output_types, sp_value_bound *outputs,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	size_t size = 0;
	if (!inputs || !outputs || !memory || input_count == 0 ||
	    output_count != 1 || strcmp(output_types[0], "octets"))
		return sp_fail(diag, "octet concatenation requires octet inputs");
	for (size_t i = 0; i < input_count; ++i)
		if (strcmp(types[i], "octets"))
			return sp_fail(diag,
				"octet concatenation requires octet inputs");
	if (!bounded_octets(inputs, input_count, &size))
		return sp_fail(diag,
			"octet concatenation requires bounded input sizes");
	*memory = {};
	outputs[0] = {true, size};
	for (size_t i = 0; i < input_count; ++i)
		if (!sp_plan_borrowed_input(i))
			return SP_ERROR;
	return sp_plan_fresh_output(0, 0) ? SP_OK : SP_ERROR;
}

static sp_status octets_length(void *, uint64_t, const sp_value *const *input,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	sp_span data = sp_get_span(input[0]);
	if (!data.data)
		return sp_fail(diag, "octet length requires octet input");
	sp_value *result = sp_make_u64_class(data.size, 0);
	return result ? sp_emit_owned(emit, context, 0, result) : SP_ERROR;
}

static sp_status plan_octets_length(sp_settings, const char *const *types,
	const sp_value_bound *, size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (!outputs || !memory || input_count != 1 || output_count != 1 ||
	    strcmp(types[0], "octets") || strcmp(output_types[0], "u64"))
		return sp_fail(diag, "octet length requires octets and produces u64");
	*memory = {};
	outputs[0] = {true, 0};
	return sp_plan_borrowed_input(0) && sp_plan_fresh_output(0, 0) ?
		SP_OK : SP_ERROR;
}

static bool integer_format_setting(sp_settings settings, integer_format *out)
{
	yyjson_doc *document = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(document);
	yyjson_val *bytes = yyjson_obj_get(root, "bytes");
	const char *order = sp_string(yyjson_obj_get(root, "byte_order"));
	bool valid = yyjson_is_obj(root) && yyjson_is_uint(bytes) &&
		yyjson_get_uint(bytes) > 0 && yyjson_get_uint(bytes) <= 8 &&
		order && (!strcmp(order, "big") || !strcmp(order, "little"));
	if (valid) {
		out->width = static_cast<uint8_t>(yyjson_get_uint(bytes));
		out->little_endian = !strcmp(order, "little");
	}
	yyjson_doc_free(document);
	return valid;
}

static sp_status prepare_integer_format(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	integer_format format = {};
	if (!integer_format_setting(settings, &format))
		return sp_fail(diag,
			"integer octets require 1-8 bytes and big or little byte order");
	*state = sp_allocate_class(1, sizeof(format));
	if (!*state)
		return sp_fail(diag, "could not allocate integer octet settings");
	*static_cast<integer_format *>(*state) = format;
	return SP_OK;
}

static sp_status integer_octets(void *state, uint64_t,
	const sp_value *const *input, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	const auto *format = static_cast<const integer_format *>(state);
	uint64_t value = sp_get_u64(input[0]);
	if (format->width < 8 && (value >> (format->width * 8)))
		return sp_fail(diag, "integer does not fit configured octet width");
	uint8_t bytes[sizeof(value)];
	for (size_t i = 0; i < format->width; ++i) {
		size_t index = format->little_endian ? i : format->width - i - 1;
		bytes[index] = static_cast<uint8_t>(value >> (i * 8));
	}
	sp_value *result = sp_make_octets_class(bytes, format->width, 0);
	return result ? sp_emit_owned(emit, context, 0, result) : SP_ERROR;
}

static sp_status plan_integer_octets(sp_settings settings,
	const char *const *types, const sp_value_bound *, size_t input_count,
	const char *const *output_types, sp_value_bound *outputs,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	integer_format format = {};
	if (!integer_format_setting(settings, &format) || !outputs || !memory ||
	    input_count != 1 || output_count != 1 || strcmp(types[0], "u64") ||
	    strcmp(output_types[0], "octets"))
		return sp_fail(diag,
			"integer octets require u64 and valid integer settings");
	*memory = {};
	outputs[0] = {true, format.width};
	return sp_plan_borrowed_input(0) && sp_plan_fresh_output(0, 0) ?
		SP_OK : SP_ERROR;
}

static bool padding_setting(sp_settings settings, octet_padding *out)
{
	yyjson_doc *document = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(document);
	yyjson_val *alignment = yyjson_obj_get(root, "alignment");
	yyjson_val *fill = yyjson_obj_get(root, "fill");
	bool valid = yyjson_is_obj(root) && yyjson_is_uint(alignment) &&
		yyjson_get_uint(alignment) > 0 &&
		yyjson_get_uint(alignment) <= SIZE_MAX &&
		(!fill || (yyjson_is_uint(fill) && yyjson_get_uint(fill) <= 255));
	if (valid) {
		out->alignment = static_cast<size_t>(yyjson_get_uint(alignment));
		out->fill = fill ? static_cast<uint8_t>(yyjson_get_uint(fill)) : 0;
	}
	yyjson_doc_free(document);
	return valid;
}

static sp_status prepare_padding(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	octet_padding padding = {};
	if (!padding_setting(settings, &padding))
		return sp_fail(diag, "octet alignment requires a valid alignment");
	*state = sp_allocate_class(1, sizeof(padding));
	if (!*state)
		return sp_fail(diag, "could not allocate octet alignment settings");
	*static_cast<octet_padding *>(*state) = padding;
	return SP_OK;
}

static sp_status octets_align(void *state, uint64_t,
	const sp_value *const *input, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	const auto *padding = static_cast<const octet_padding *>(state);
	sp_span input_data = sp_get_span(input[0]);
	if (!input_data.data)
		return sp_fail(diag, "octet alignment requires octet input");
	size_t remainder = input_data.size % padding->alignment;
	size_t added = remainder ? padding->alignment - remainder : 0;
	if (input_data.size > SIZE_MAX - added ||
	    input_data.size + added == SIZE_MAX ||
	    !sp_value_allocation_size(input_data.size + added + 1))
		return sp_fail(diag, "octet alignment exceeds limits");
	size_t size = input_data.size + added;
	void *data = nullptr;
	sp_value *result = sp_internal_octets_buffer_class(size, 0, &data);
	if (!result)
		return sp_fail(diag, "could not allocate aligned octets");
	memcpy(data, input_data.data, input_data.size);
	memset(static_cast<uint8_t *>(data) + input_data.size, padding->fill,
		added);
	if (!sp_internal_octets_buffer_finish(result, size)) {
		sp_value_release(result);
		return sp_fail(diag, "could not finish aligned octets");
	}
	return sp_emit_owned(emit, context, 0, result);
}

static sp_status plan_octets_align(sp_settings settings,
	const char *const *types, const sp_value_bound *inputs,
	size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	octet_padding padding = {};
	if (!padding_setting(settings, &padding) || !inputs || !outputs ||
	    !memory || input_count != 1 || output_count != 1 ||
	    strcmp(types[0], "octets") || strcmp(output_types[0], "octets") ||
	    !inputs[0].bounded || inputs[0].bytes >
		SIZE_MAX - (padding.alignment - 1) ||
	    inputs[0].bytes + padding.alignment - 1 == SIZE_MAX ||
	    !sp_value_allocation_size(inputs[0].bytes +
		padding.alignment))
		return sp_fail(diag,
			"octet alignment requires bounded octet input and valid settings");
	*memory = {};
	outputs[0] = {true, inputs[0].bytes + padding.alignment - 1};
	return sp_plan_borrowed_input(0) && sp_plan_fresh_output(0, 0) ?
		SP_OK : SP_ERROR;
}

static bool tcp_settings(sp_settings settings, sockaddr_in *address)
{
	yyjson_doc *document = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(document);
	const char *host = sp_string(yyjson_obj_get(root, "address"));
	yyjson_val *port = yyjson_obj_get(root, "port");
	bool valid = yyjson_is_obj(root) && host && yyjson_is_uint(port) &&
		yyjson_get_uint(port) > 0 && yyjson_get_uint(port) <= 65535 &&
		inet_pton(AF_INET, host, &address->sin_addr) == 1;
	if (valid) {
		address->sin_family = AF_INET;
		address->sin_port = htons(
			static_cast<uint16_t>(yyjson_get_uint(port)));
	}
	yyjson_doc_free(document);
	return valid;
}

static sp_status prepare_tcp_sender(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *sender = static_cast<tcp_sender *>(
		sp_allocate_class(0, sizeof(tcp_sender)));
	if (!sender)
		return sp_fail(diag, "could not allocate TCP sender");
	*sender = {};
	sender->fd = -1;
	*state = sender;
	return tcp_settings(settings, &sender->address) ? SP_OK :
		sp_fail(diag, "TCP sender requires an IPv4 address and port");
}

static sp_status open_tcp_sender(void *state, sp_diagnostic *diag)
{
	auto *sender = static_cast<tcp_sender *>(state);
	sender->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
		0);
	if (sender->fd < 0)
		return sp_fail(diag, "TCP socket: %s", strerror(errno));
	if (!connect(sender->fd, reinterpret_cast<sockaddr *>(&sender->address),
		sizeof(sender->address))) {
		sender->connected = true;
		return SP_OK;
	}
	if (errno == EINPROGRESS)
		return SP_OK;
	int error = errno;
	close(sender->fd);
	sender->fd = -1;
	return sp_fail(diag, "TCP connect: %s", strerror(error));
}

static bool tcp_connected(tcp_sender *sender, sp_diagnostic *diag)
{
	if (sender->connected)
		return true;
	int error = 0;
	socklen_t length = sizeof(error);
	if (getsockopt(sender->fd, SOL_SOCKET, SO_ERROR, &error, &length) ||
	    error) {
		if (!error)
			error = errno;
		sp_fail(diag, "TCP connect: %s", strerror(error));
		return false;
	}
	sender->connected = true;
	return true;
}

static sp_status tcp_send(void *state, uint64_t, const sp_value *const *input,
	size_t, sp_emit, void *, sp_diagnostic *diag)
{
	auto *sender = static_cast<tcp_sender *>(state);
	sp_span data = sp_get_span(input[0]);
	if (sender->fd < 0 || !data.data)
		return sp_fail(diag, "TCP sender is not connected");
	if (!tcp_connected(sender, diag))
		return SP_ERROR;
	ssize_t sent;
	do {
		sent = send(sender->fd, data.data, data.size,
			MSG_DONTWAIT | MSG_NOSIGNAL);
	} while (sent < 0 && errno == EINTR);
	if (sent == static_cast<ssize_t>(data.size))
		return SP_OK;
	int error = sent < 0 ? errno : EAGAIN;
	close(sender->fd);
	sender->fd = -1;
	return sp_fail(diag, "TCP send: %s", strerror(error));
}

static void destroy_tcp_sender(void *state)
{
	auto *sender = static_cast<tcp_sender *>(state);
	if (!sender)
		return;
	if (sender->fd >= 0)
		close(sender->fd);
	sp_deallocate(sender);
}

static sp_status plan_tcp_send(sp_settings settings, const char *const *types,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	sockaddr_in address = {};
	if (!tcp_settings(settings, &address) || !memory || input_count != 1 ||
	    output_count || strcmp(types[0], "octets"))
		return sp_fail(diag, "TCP sender requires octets and valid settings");
	*memory = {};
	return sp_plan_borrowed_input(0) ? SP_OK : SP_ERROR;
}

sp_status sp_register_wire(const sp_host_v5 *host)
{
	static const sp_port octets[] = {{"data", "octets", 0}};
	static const sp_port octet_parts[] = {{"part", "octets", SP_INDEXED}};
	static const sp_port unsigned_value[] = {{"value", "u64", 0}};
	static const sp_port unsigned_result[] = {{"value", "u64", 0}};
	static const sp_port octet_result[] = {{"data", "octets", 0}};
	static const sp_setting integer_settings[] = {
		{"bytes", "u64", 1}, {"byte_order", "text", 1}};
	static const sp_setting padding_settings[] = {
		{"alignment", "u64", 1}, {"fill", "u64", 0}};
	static const sp_setting tcp_settings[] = {
		{"address", "text", 1}, {"port", "u64", 1}};
	static const sp_action join = {"core.octets.concat", "Concatenate Octets",
		octet_parts, 1, octet_result, 1, nullptr, 0, 0, nullptr, nullptr,
		octets_join, nullptr};
	static const sp_action length = {"core.octets.length", "Octet Length",
		octets, 1, unsigned_result, 1, nullptr, 0, 0, nullptr, nullptr,
		octets_length, nullptr};
	static const sp_action integer = {"core.u64.octets", "Integer Octets",
		unsigned_value, 1, octet_result, 1, integer_settings,
		SP_COUNT(integer_settings), 0, prepare_integer_format, nullptr,
		integer_octets, sp_deallocate};
	static const sp_action align = {"core.octets.align", "Align Octets",
		octets, 1, octet_result, 1, padding_settings,
		SP_COUNT(padding_settings), 0, prepare_padding, nullptr,
		octets_align, sp_deallocate};
	static const sp_action sender = {"core.tcp.send", "Send TCP",
		octets, 1, nullptr, 0, tcp_settings, SP_COUNT(tcp_settings), 0,
		prepare_tcp_sender, open_tcp_sender, tcp_send, destroy_tcp_sender};
	static const sp_allocation_class octet_output[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	static const sp_allocation_class scalar_output[] = {
		{sp_value_allocation_size(0), 0, 1}};
	static const sp_allocation_class integer_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{sizeof(integer_format), 1, 0}};
	static const sp_allocation_class padding_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{sizeof(octet_padding), 1, 0}};
	static const sp_allocation_class sender_classes[] = {
		{sizeof(tcp_sender), 1, 0}};

	if (host->add_action(host->context, &join) != SP_OK ||
	    host->add_memory_plan(host->context, &join, plan_octets_join) != SP_OK ||
	    host->add_allocation_classes(host->context, &join, octet_output,
		SP_COUNT(octet_output)) != SP_OK ||
	    host->require_class_outputs(host->context, &join) != SP_OK ||
	    host->require_class_allocations(host->context, &join) != SP_OK ||
	    host->add_action(host->context, &length) != SP_OK ||
	    host->add_memory_plan(host->context, &length,
		plan_octets_length) != SP_OK ||
	    host->add_allocation_classes(host->context, &length, scalar_output,
		SP_COUNT(scalar_output)) != SP_OK ||
	    host->require_class_outputs(host->context, &length) != SP_OK ||
	    host->require_class_allocations(host->context, &length) != SP_OK ||
	    host->add_action(host->context, &integer) != SP_OK ||
	    host->add_memory_plan(host->context, &integer,
		plan_integer_octets) != SP_OK ||
	    host->add_allocation_classes(host->context, &integer, integer_classes,
		SP_COUNT(integer_classes)) != SP_OK ||
	    host->require_class_outputs(host->context, &integer) != SP_OK ||
	    host->require_class_allocations(host->context, &integer) != SP_OK ||
	    host->add_action(host->context, &align) != SP_OK ||
	    host->add_memory_plan(host->context, &align, plan_octets_align) != SP_OK ||
	    host->add_allocation_classes(host->context, &align, padding_classes,
		SP_COUNT(padding_classes)) != SP_OK ||
	    host->require_class_outputs(host->context, &align) != SP_OK ||
	    host->require_class_allocations(host->context, &align) != SP_OK ||
	    host->add_action(host->context, &sender) != SP_OK ||
	    host->add_memory_plan(host->context, &sender, plan_tcp_send) != SP_OK ||
	    host->add_allocation_classes(host->context, &sender, sender_classes,
		SP_COUNT(sender_classes)) != SP_OK ||
	    host->require_class_allocations(host->context, &sender) != SP_OK)
		return SP_ERROR;
	return SP_OK;
}
