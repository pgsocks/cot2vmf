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

static void destroy_header(void *object)
{
	auto *options = static_cast<header_options *>(object);
	yyjson_doc_free(options->settings);
	sp_deallocate(options);
}

static sp_status prepare_header(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *options = static_cast<header_options *>(
		sp_allocate_zeroed(1, sizeof(header_options)));
	if (!options)
		return sp_fail(diag, "could not allocate VMF header");
	options->settings = sp_parse(settings);
	auto *root = yyjson_doc_get_root(options->settings);
	if (!yyjson_is_obj(root)) {
		destroy_header(options);
		return sp_fail(diag, "expected a VMF header settings object");
	}
	auto *originator = yyjson_obj_get(root, "originator");
	vmf_status priority = priority_setting(root, options);
	if (priority != VMF_OK ||
		(originator && !address(originator, &options->originator)) ||
		!read_dtg(yyjson_obj_get(root, "originator_dtg"),
			&options->originator_dtg) ||
		!addresses(yyjson_obj_get(root, "recipients"),
			options->recipients, &options->recipient_count) ||
		!addresses(yyjson_obj_get(root, "information_addressees"),
			options->information, &options->information_count) ||
		options->recipient_count + options->information_count > 16 ||
		!read_response(yyjson_obj_get(root, "response"),
			&options->response)) {
		destroy_header(options);
		return sp_fail(diag,
			"invalid VMF priority, address, time or response");
	}
	auto *machine = yyjson_obj_get(root, "machine_ack");
	auto *operator_ack = yyjson_obj_get(root, "operator_ack");
	auto *operator_reply = yyjson_obj_get(root, "operator_reply");
	if ((machine && !yyjson_is_bool(machine)) ||
		(operator_ack && !yyjson_is_bool(operator_ack)) ||
		(operator_reply && !yyjson_is_bool(operator_reply))) {
		destroy_header(options);
		return sp_fail(diag,
			"VMF acknowledgment flags must be boolean");
	}
	options->acknowledgment = {machine || operator_ack || operator_reply,
		yyjson_get_bool(machine), yyjson_get_bool(operator_ack),
		yyjson_get_bool(operator_reply)};
	*state = sp_make_typed_object(&header_type, options, destroy_header);
	if (!*state)
		destroy_header(options);
	return *state ? SP_OK : SP_ERROR;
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

sp_status sp_vmf_apply_header(const sp_value *value,
	vmf_envelope_version profile, vmf_header_fields *fields,
	vmf_message_header *message, sp_diagnostic *diag)
{
	vmf_status code = vmf_default_precedence(profile,
		message->id.user_message_format, &message->precedence);
	if (code != VMF_OK)
		return sp_fail(diag, "invalid VMF envelope profile");
	if (!value)
		return SP_OK;
	auto *options = static_cast<const header_options *>(
		sp_get_object(value, "vmf.header"));
	if (!options)
		return sp_fail(diag, "invalid VMF header input");

	if (options->raw)
		message->precedence = options->priority;
	else if (options->priority >= 0 &&
		vmf_precedence_code(profile,
			static_cast<vmf_precedence>(options->priority),
			&message->precedence) != VMF_OK)
		return sp_fail(diag, "VMF precedence unavailable for profile");
	fields->originator = options->originator;
	fields->recipient_count = options->recipient_count;
	fields->recipients = options->recipient_count ?
		options->recipients : nullptr;
	fields->information_addressee_count = options->information_count;
	fields->information_addressees = options->information_count ?
		options->information : nullptr;
	message->acknowledgment = options->acknowledgment;
	message->originator_dtg = options->originator_dtg;
	message->response = options->response;
	message->has_body = !message->response.present;
	return SP_OK;
}

sp_status sp_vmf_header_register(const sp_host_v3 *host)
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
	if (host->add_type(host->context, &header_type) != SP_OK)
		return SP_ERROR;
	return sp_register(host, &card, 1);
}
