#include "header_card.h"
#include "plugin_support.h"

#include <stdlib.h>
#include <string.h>

struct header_options {
	vmf_address originator;
	vmf_address recipients[16];
	size_t recipient_count;
	vmf_address information[16];
	size_t information_count;
	vmf_dtg originator_dtg;
	vmf_ack_request acknowledgment;
	vmf_response response;
	yyjson_doc *settings;
	int priority;
	bool raw;
};

struct text_reference {
	bool present;
	size_t offset;
	size_t size;
};

struct address_value {
	bool present;
	vmf_optional_u32 urn;
	text_reference name;
};

struct header_value {
	address_value originator;
	address_value recipients[16];
	size_t recipient_count;
	address_value information[16];
	size_t information_count;
	vmf_dtg originator_dtg;
	vmf_ack_request acknowledgment;
	bool response_present;
	vmf_dtg acknowledged;
	uint8_t receipt_compliance;
	vmf_optional_u8 cantco_reason;
	vmf_optional_u8 cantpro_reason;
	text_reference amplification;
	int priority;
	bool raw;
};

static const sp_type_descriptor header_type = {
	"vmf.header", SP_LITERAL_NONE, nullptr};

static vmf_status priority_setting(yyjson_val *root, header_options *options)
{
	auto *meaning = yyjson_obj_get(root, "precedence");
	auto *raw = yyjson_obj_get(root, "raw_precedence");
	if (meaning && raw)
		return VMF_INVALID_ARGUMENT;
	options->priority = -1;
	if (raw) {
		if (!yyjson_is_uint(raw) || yyjson_get_uint(raw) > 7)
			return VMF_OUT_OF_RANGE;
		options->raw = true;
		options->priority = yyjson_get_uint(raw);
	}
	if (meaning) {
		const char *const names[] = {"routine", "priority", "immediate",
			"flash", "emergency-command", "flash-override",
			"critic-ecp"};
		for (size_t i = 0; i < SP_COUNT(names); ++i)
			if (yyjson_equals_str(meaning, names[i])) {
				options->priority = i;
				return VMF_OK;
			}
		return VMF_INVALID_ARGUMENT;
	}
	return VMF_OK;
}

static vmf_header_text header_text(yyjson_val *value)
{
	const char *data = sp_string(value);
	return {data != nullptr, {data, data ? strlen(data) : 0}};
}

static bool address(yyjson_val *value, vmf_address *result)
{
	if (yyjson_is_uint(value) && yyjson_get_uint(value) <= 0xffffffu) {
		*result = {true, {true, static_cast<uint32_t>(
			yyjson_get_uint(value))}, {}};
		return true;
	}
	vmf_header_text name = header_text(value);
	if (!name.present)
		return false;
	*result = {true, {}, name};
	return true;
}

static bool addresses(yyjson_val *value, vmf_address *list, size_t *count)
{
	if (!value)
		return true;
	if (!yyjson_is_arr(value) || yyjson_arr_size(value) > 16)
		return false;
	size_t i, size;
	yyjson_val *item;
	yyjson_arr_foreach(value, i, size, item)
		if (!address(item, &list[i]))
			return false;
	*count = size;
	return true;
}

static bool read_dtg(yyjson_val *value, vmf_dtg *result)
{
	if (!value)
		return true;
	uint8_t parts[6];

	if (!yyjson_is_arr(value) || yyjson_arr_size(value) != SP_COUNT(parts))
		return false;
	for (size_t i = 0; i < SP_COUNT(parts); ++i) {
		auto *part = yyjson_arr_get(value, i);

		if (!yyjson_is_uint(part) || yyjson_get_uint(part) > UINT8_MAX)
			return false;
		parts[i] = yyjson_get_uint(part);
	}
	*result = {true, parts[0], parts[1], parts[2], parts[3], parts[4],
		parts[5], {}};
	return true;
}

static bool read_response(yyjson_val *value, vmf_response *result)
{
	if (!value)
		return true;
	if (!yyjson_is_obj(value))
		return false;
	auto *code = yyjson_obj_get(value, "code");
	auto *time = yyjson_obj_get(value, "acknowledged");

	if (!yyjson_is_uint(code) || yyjson_get_uint(code) < 1 ||
		yyjson_get_uint(code) > 6 || !time ||
		!read_dtg(time, &result->acknowledged))
		return false;
	result->present = true;
	result->receipt_compliance = yyjson_get_uint(code);
	const char *const keys[] = {"cantco_reason", "cantpro_reason"};
	vmf_optional_u8 *const reasons[] = {&result->cantco_reason,
		&result->cantpro_reason};
	for (size_t i = 0; i < SP_COUNT(keys); ++i) {
		auto *reason = yyjson_obj_get(value, keys[i]);
		if (!reason)
			continue;
		if (!yyjson_is_uint(reason) ||
			yyjson_get_uint(reason) > UINT8_MAX)
			return false;
		*reasons[i] = {
			true, static_cast<uint8_t>(yyjson_get_uint(reason))};
	}
	auto *text = yyjson_obj_get(value, "amplification");
	result->amplification = header_text(text);
	return (!text || result->amplification.present) &&
		yyjson_obj_size(value) == 2u + result->cantco_reason.present +
			result->cantpro_reason.present + (text != nullptr);
}

static bool copy_text_reference(text_reference *out, vmf_header_text text,
	char *data, size_t capacity, size_t *used)
{
	out->present = text.present;
	if (!text.present)
		return true;
	if (text.value.size > capacity - *used)
		return false;
	out->offset = sizeof(header_value) + *used;
	out->size = text.value.size;
	memcpy(data + *used, text.value.data, text.value.size);
	*used += text.value.size;
	return true;
}

static bool copy_address(address_value *out, vmf_address address,
	char *data, size_t capacity, size_t *used)
{
	out->present = address.present;
	out->urn = address.urn;
	return copy_text_reference(&out->name, address.name, data, capacity, used);
}

static sp_status prepare_header(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	header_options storage = {};
	auto *options = &storage;
	options->settings = sp_parse(settings);
	auto *root = yyjson_doc_get_root(options->settings);
	if (!yyjson_is_obj(root)) {
		yyjson_doc_free(options->settings);
		return sp_fail(diag, "expected a VMF header settings object");
	}
	auto *originator = yyjson_obj_get(root, "originator");
	vmf_status priority = priority_setting(root, options);
	if (priority != VMF_OK ||
		(originator && !address(originator, &options->originator)) ||
		!read_dtg(yyjson_obj_get(root, "originator_dtg"), &options->originator_dtg) ||
		!addresses(yyjson_obj_get(root, "recipients"), options->recipients,
			&options->recipient_count) ||
		!addresses(yyjson_obj_get(root, "information_addressees"),
			options->information, &options->information_count) ||
		options->recipient_count + options->information_count > 16 ||
		!read_response(yyjson_obj_get(root, "response"), &options->response)) {
		yyjson_doc_free(options->settings);
		return sp_fail(diag, "invalid VMF priority, address, time or response");
	}
	auto *machine = yyjson_obj_get(root, "machine_ack");
	auto *operator_ack = yyjson_obj_get(root, "operator_ack");
	auto *operator_reply = yyjson_obj_get(root, "operator_reply");
	if ((machine && !yyjson_is_bool(machine)) ||
		(operator_ack && !yyjson_is_bool(operator_ack)) ||
		(operator_reply && !yyjson_is_bool(operator_reply))) {
		yyjson_doc_free(options->settings);
		return sp_fail(diag, "VMF acknowledgment flags must be boolean");
	}
	options->acknowledgment = {machine || operator_ack || operator_reply,
		yyjson_get_bool(machine), yyjson_get_bool(operator_ack),
		yyjson_get_bool(operator_reply)};
	if (settings.size > SIZE_MAX - sizeof(header_value)) {
		yyjson_doc_free(options->settings);
		return sp_fail(diag, "VMF header settings exceed limits");
	}
	size_t capacity = sizeof(header_value) + settings.size;
	auto *value = static_cast<header_value *>(sp_allocate_class(1, capacity));
	if (!value) {
		yyjson_doc_free(options->settings);
		return sp_fail(diag, "could not allocate VMF header");
	}
	memset(value, 0, sizeof(*value));
	char *data = reinterpret_cast<char *>(value + 1);
	size_t used = 0;
	bool ok = copy_address(&value->originator, options->originator, data,
		settings.size, &used);
	for (size_t i = 0; ok && i < options->recipient_count; ++i)
		ok = copy_address(value->recipients + i, options->recipients[i],
			data, settings.size, &used);
	for (size_t i = 0; ok && i < options->information_count; ++i)
		ok = copy_address(value->information + i, options->information[i],
			data, settings.size, &used);
	ok = ok && copy_text_reference(&value->amplification,
		options->response.amplification, data, settings.size, &used);
	value->recipient_count = options->recipient_count;
	value->information_count = options->information_count;
	value->originator_dtg = options->originator_dtg;
	value->acknowledgment = options->acknowledgment;
	value->response_present = options->response.present;
	value->acknowledged = options->response.acknowledged;
	value->receipt_compliance = options->response.receipt_compliance;
	value->cantco_reason = options->response.cantco_reason;
	value->cantpro_reason = options->response.cantpro_reason;
	value->priority = options->priority;
	value->raw = options->raw;
	const sp_type_memory memory = {
		sizeof(header_value) + used, alignof(header_value)};
	*state = ok ? sp_make_inline_object_class(&header_type, &memory, value, 0) :
		nullptr;
	sp_deallocate(value);
	yyjson_doc_free(options->settings);
	return *state ? SP_OK : sp_fail(diag, "could not create VMF header value");
}

static void release_header(void *state)
{
	sp_value_release(static_cast<const sp_value *>(state));
}

static sp_status emit_header(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	return emit(context, 0, static_cast<const sp_value *>(state));
}

static vmf_header_text restore_text(const header_value *value,
	text_reference text)
{
	const char *base = reinterpret_cast<const char *>(value);
	return {text.present, {text.present ? base + text.offset : nullptr,
		text.present ? text.size : 0}};
}

static vmf_address restore_address(const header_value *value,
	const address_value &address)
{
	return {address.present, address.urn, restore_text(value, address.name)};
}

sp_status sp_vmf_apply_header(const sp_value *value,
	vmf_envelope_version profile, vmf_header_fields *fields,
	vmf_message_header *message, sp_vmf_header_scratch *scratch,
	sp_diagnostic *diag)
{
	vmf_status code = vmf_default_precedence(profile,
		message->id.user_message_format, &message->precedence);
	if (code != VMF_OK)
		return sp_fail(diag, "invalid VMF envelope profile");
	if (!value)
		return SP_OK;
	const auto *options = static_cast<const header_value *>(
		sp_get_object(value, "vmf.header"));
	if (!options || !scratch)
		return sp_fail(diag, "invalid VMF header input");
	if (options->raw)
		message->precedence = options->priority;
	else if (options->priority >= 0 &&
		vmf_precedence_code(profile, static_cast<vmf_precedence>(options->priority),
			&message->precedence) != VMF_OK)
		return sp_fail(diag, "VMF precedence unavailable for profile");
	fields->originator = restore_address(options, options->originator);
	for (size_t i = 0; i < options->recipient_count; ++i)
		scratch->recipients[i] = restore_address(options, options->recipients[i]);
	for (size_t i = 0; i < options->information_count; ++i)
		scratch->information[i] = restore_address(options, options->information[i]);
	fields->recipient_count = options->recipient_count;
	fields->recipients = options->recipient_count ? scratch->recipients : nullptr;
	fields->information_addressee_count = options->information_count;
	fields->information_addressees = options->information_count ?
		scratch->information : nullptr;
	message->acknowledgment = options->acknowledgment;
	message->originator_dtg = options->originator_dtg;
	message->response = {options->response_present, options->acknowledged,
		options->receipt_compliance, options->cantco_reason,
		options->cantpro_reason, restore_text(options, options->amplification)};
	message->has_body = !message->response.present;
	return SP_OK;
}

static const sp_action *header_card()
{
	static const sp_port out[] = {{"header", "vmf.header", 0}};
	static const sp_setting settings[] = {{"precedence", "text", 0},
		{"raw_precedence", "u64", 0}, {"originator", "json", 0},
		{"recipients", "json", 0},
		{"information_addressees", "json", 0},
		{"originator_dtg", "json", 0},
		{"machine_ack", "bool", 0}, {"operator_ack", "bool", 0},
		{"operator_reply", "bool", 0}, {"response", "json", 0}};
	static const sp_action card = {"vmf.header", "VMF Header", nullptr, 0,
		out, 1, settings, SP_COUNT(settings), SP_STARTUP,
		prepare_header, nullptr, emit_header, release_header};
	return &card;
}

sp_status sp_vmf_header_register(const sp_host_v3 *host)
{
	if (host->add_type(host->context, &header_type) != SP_OK)
		return SP_ERROR;
	return sp_register(host, header_card(), 1);
}

static sp_status plan_header(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count || output_count != 1 || !outputs || !memory ||
		settings.size > SIZE_MAX - sizeof(header_value))
		return sp_fail(diag, "VMF header settings exceed limits");
	size_t size = sizeof(header_value) + settings.size;
	*memory = {};
	if (!sp_memory_required(size, 1, &memory->persistent_bytes))
		return sp_fail(diag, "VMF header memory plan exceeds limits");
	outputs[0] = {true, size, false, 0};
	return SP_OK;
}

sp_status sp_vmf_header_plans(const sp_host_v5 *host)
{
	static const sp_type_memory memory = {
		sizeof(header_value), alignof(header_value)};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 1, 0},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	const sp_action *card = header_card();
	return host->add_type_memory(host->context, &header_type, &memory) == SP_OK &&
		host->add_memory_plan(host->context, card, plan_header) == SP_OK &&
		host->add_allocation_classes(host->context, card, classes,
			SP_COUNT(classes)) == SP_OK &&
		host->require_class_outputs(host->context, card) == SP_OK &&
		host->require_class_allocations(host->context, card) == SP_OK ?
		SP_OK : SP_ERROR;
}
