#include "decode_cards.h"
#include "json_value.h"
#include "plugin_support.h"

#include <vmf/decode.h>
#include <stdlib.h>
#include <string.h>

static const sp_type_descriptor pdu_type = {
	"vmf.pdu", SP_LITERAL_NONE, nullptr};

struct alignas(vmf_message_schema) decode_cache {
	vmf_decoder *decoder;
	const sp_value *layouts;
	vmf_schema_set registry;
};

struct decode_state {
	vmf_envelope_version profile;
	decode_cache *cache;
};

static void destroy_pdu(void *data)
{
	vmf_decoded_pdu_destroy(static_cast<vmf_decoded_pdu *>(data));
}

static void destroy_cache(decode_cache *cache)
{
	if (!cache)
		return;
	vmf_decoder_destroy(cache->decoder);
	sp_value_release(cache->layouts);
	sp_deallocate(cache);
}

static void destroy_decoder(void *data)
{
	auto *state = static_cast<decode_state *>(data);
	destroy_cache(state->cache);
	sp_deallocate(state);
}

static sp_status cache_decoder(decode_state *state, const sp_value *layouts,
	sp_diagnostic *diag)
{
	size_t count = sp_get_count(layouts);
	decode_cache *previous = state->cache;
	if (previous && previous->layouts == layouts)
		return SP_OK;
	if (previous && sp_get_count(previous->layouts) == count) {
		bool match = true;

		for (size_t i = 0; match && i < count; ++i)
			match = sp_get_item(previous->layouts, i) ==
				sp_get_item(layouts, i);
		if (match)
			return SP_OK;
	}
	vmf_options options = {};
	options.profile = state->profile;
	options.limits = vmf_default_limits();
	if (layouts && (!count || count > options.limits.max_schemas))
		return sp_fail(diag, "invalid VMF layout registry size");
	auto *cache = static_cast<decode_cache *>(sp_allocate_zeroed(1,
		sizeof(decode_cache) + count * sizeof(vmf_message_schema)));
	if (!cache)
		return sp_fail(diag, "could not allocate VMF decoder registry");
	auto *messages = reinterpret_cast<vmf_message_schema *>(cache + 1);

	for (size_t i = 0; i < count; ++i) {
		const vmf_schema_set *set =
			sp_vmf_layout_schema(sp_get_item(layouts, i));
		vmf_message_id id = {};
		if (!set || set->message_count != 1 ||
			vmf_schema_message_id_for_profile(set, set->messages,
				state->profile, &id) != VMF_OK) {
			sp_deallocate(cache);
			return sp_fail(diag, "VMF layout %zu rejects profile",
				i + 1);
		}
		messages[i] = set->messages[0];
		if (messages[i].standard.kind == VMF_STANDARD_INHERIT)
			messages[i].standard = set->standard;
	}

	cache->registry = {state->profile, messages, count, {}};
	if (layouts)
		options.schemas = &cache->registry;
	vmf_error error = {};
	vmf_status result =
		vmf_decoder_create(&options, &cache->decoder, &error);
	if (result != VMF_OK) {
		sp_deallocate(cache);
		return sp_fail(diag, "VMF decoder registry: %s",
			vmf_status_string(result));
	}
	cache->layouts = sp_value_retain(layouts);
	destroy_cache(previous);
	state->cache = cache;
	return SP_OK;
}

static sp_status prepare_decoder(void **out, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag)
{
	const char *const names[] = {"B", "C", "D", "D1"};
	yyjson_doc *doc = sp_parse(settings);
	auto *profile = yyjson_obj_get(yyjson_doc_get_root(doc), "profile");
	size_t index = 0;
	while (index < SP_COUNT(names) &&
		!yyjson_equals_str(profile, names[index]))
		++index;
	yyjson_doc_free(doc);
	if (index == SP_COUNT(names))
		return sp_fail(diag, "expected a VMF profile of B, C, D or D1");
	auto *state = static_cast<decode_state *>(
		sp_allocate_zeroed(1, sizeof(decode_state)));
	if (!state)
		return sp_fail(diag, "could not allocate VMF decode state");
	state->profile = static_cast<vmf_envelope_version>(index + 1);
	*out = state;
	if (count == 1 || in[0])
		return cache_decoder(state, count == 1 ? nullptr : in[0], diag);
	return SP_OK;
}

static sp_status read_pdu(void *data, uint64_t, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *state = static_cast<decode_state *>(data);
	if (cache_decoder(state, count == 1 ? nullptr : in[0], diag) != SP_OK)
		return SP_ERROR;
	sp_span bytes = sp_get_span(in[count - 1]);
	vmf_decoded_pdu *pdu = nullptr;
	vmf_decode_error error = {};
	auto limits = vmf_decode_default_limits();
	limits.max_working_bytes = SP_VALUE_LIMIT;
	auto read = count == 1 ? vmf_inspect_envelope : vmf_decode_pdu;
	vmf_status code = read(state->cache->decoder, bytes.data, bytes.size,
		&limits, &pdu, &error);

	if (error.trailing_input)
		return sp_fail(diag, "VMF PDU has trailing input at byte %zu",
			error.consumed);
	if (code != VMF_OK && error.identity_present)
		return sp_fail(diag, "VMF %s at bit %llu, descriptor %zu"
			" (UMF %u, K%02u.%u)", vmf_status_string(code),
			static_cast<unsigned long long>(error.codec.offset),
			error.codec.message_index,
			error.identity.user_message_format,
			error.identity.functional_area,
			error.identity.message_number);
	if (code != VMF_OK)
		return sp_fail(diag, "VMF %s at bit %llu",
			vmf_status_string(code),
			static_cast<unsigned long long>(error.codec.offset));

	sp_value *value = sp_make_typed_object(&pdu_type, pdu, destroy_pdu);
	if (!value) {
		vmf_decoded_pdu_destroy(pdu);
		return sp_fail(diag, "could not allocate VMF PDU value");
	}
	return sp_emit_owned(emit, context, 0, value);
}

struct field_selector {
	yyjson_doc *settings;
	const char *key;
	const char *type;
	yyjson_val *path;
	uint64_t descriptor;
};

static const char *const vmf_types[] = {"bool", "u64", "i64", "u64", "u64",
	"text", "octets", "bits"};

static sp_status prepare_selector(void **out, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *selector = static_cast<field_selector *>(
		sp_allocate_zeroed(1, sizeof(field_selector)));
	if (!selector)
		return sp_fail(diag, "could not allocate VMF selector");
	*out = selector;
	selector->settings = sp_parse(settings);
	auto *root = yyjson_doc_get_root(selector->settings);
	selector->key = sp_string(yyjson_obj_get(root, "key"));
	selector->type = sp_string(yyjson_obj_get(root, "type"));
	selector->path = yyjson_obj_get(root, "occurrence");
	selector->descriptor =
		yyjson_get_uint(yyjson_obj_get(root, "descriptor"));
	if (!selector->key || !*selector->key || !selector->type)
		return sp_fail(diag, "expected VMF field key and type");
	for (const char *type : vmf_types)
		if (!strcmp(type, selector->type))
			return SP_OK;
	return sp_fail(diag, "VMF field type must be a native field type");
}

static void destroy_selector(void *data)
{
	auto *selector = static_cast<field_selector *>(data);
	yyjson_doc_free(selector->settings);
	sp_deallocate(selector);
}

static bool matches_field(const field_selector *selector,
	const vmf_decoded_event *item, size_t key_size, size_t depth)
{
	if (item->event.kind != VMF_EVENT_FIELD ||
		item->descriptor_index != selector->descriptor ||
		item->key.size != key_size || item->path_count != depth ||
		memcmp(item->key.data, selector->key, key_size))
		return false;
	for (size_t i = 0; i < depth; ++i)
		if (item->path[i].occurrence !=
			yyjson_get_uint(yyjson_arr_get(selector->path, i)))
			return false;
	return true;
}

static sp_value *native_field(const vmf_event *event)
{
	const vmf_field &value = event->as.field.value;
	switch (event->field_kind) {
	case VMF_FIELD_BOOL:
		return sp_make_bool(value.boolean.value);
	case VMF_FIELD_UNSIGNED:
		return sp_make_u64(value.unsigned_integer.value);
	case VMF_FIELD_SIGNED:
		return sp_make_i64(value.signed_integer.value);
	case VMF_FIELD_ENUM:
		return sp_make_u64(value.enumeration.code);
	case VMF_FIELD_SCALED:
		return sp_make_u64(value.scaled.code);
	case VMF_FIELD_TEXT:
		return sp_make_text(value.text.data, value.text.size);
	case VMF_FIELD_OCTETS:
		return sp_make_octets(value.octets.data, value.octets.size);
	case VMF_FIELD_BITS:
		return sp_make_bits(value.bits.data, value.bits.bit_count);
	}
	return nullptr;
}

static sp_status select_field(void *data, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *selector = static_cast<const field_selector *>(data);
	auto *pdu = static_cast<const vmf_decoded_pdu *>(
		sp_get_object(in[0], pdu_type.name));
	size_t count = 0;
	const auto *items = vmf_decoded_pdu_events(pdu, &count);
	size_t key_size = strlen(selector->key);
	size_t depth = yyjson_arr_size(selector->path);

	for (size_t i = 0; i < count; ++i) {
		const auto *item = items + i;
		if (!matches_field(selector, item, key_size, depth))
			continue;
		const char *type = vmf_types[item->event.field_kind];
		if (strcmp(selector->type, type))
			return sp_fail(diag, "VMF field %s has type %s",
				selector->key, type);
		sp_value *value = native_field(&item->event);
		if (!value)
			return sp_fail(diag, "could not allocate VMF value");
		return sp_emit_owned(emit, context, 0, value);
	}
	return SP_OK;
}

static bool charge(size_t *budget, size_t count, size_t width)
{
	if (count > *budget / width)
		return false;
	*budget -= count * width;
	return true;
}

static yyjson_mut_val *report_value(yyjson_mut_doc *doc, const vmf_event *event,
	size_t *budget)
{
	const vmf_field &value = event->as.field.value;
	switch (event->field_kind) {
	case VMF_FIELD_BOOL:
		return yyjson_mut_bool(doc, value.boolean.value);
	case VMF_FIELD_UNSIGNED:
		return yyjson_mut_uint(doc, value.unsigned_integer.value);
	case VMF_FIELD_SIGNED:
		return yyjson_mut_sint(doc, value.signed_integer.value);
	case VMF_FIELD_ENUM:
		return yyjson_mut_uint(doc, value.enumeration.code);
	case VMF_FIELD_SCALED:
		return yyjson_mut_uint(doc, value.scaled.code);
	case VMF_FIELD_TEXT:
		if (!charge(budget, value.text.size, 6))
			return nullptr;
		return yyjson_mut_strncpy(doc,
			value.text.data ? value.text.data : "",
			value.text.size);
	case VMF_FIELD_OCTETS:
		if (!charge(budget, value.octets.size, 2))
			return nullptr;
		return sp_hex(doc, value.octets.data, value.octets.size);
	case VMF_FIELD_BITS: {
		size_t count = value.bits.bit_count;
		size_t bytes = count / 8 + (count % 8 != 0);
		if (!charge(budget, bytes, 2))
			return nullptr;
		auto *bits = yyjson_mut_obj(doc);
		if (!yyjson_mut_obj_add_val(doc, bits, "hex",
				sp_hex(doc, value.bits.data, bytes)) ||
			!yyjson_mut_obj_add_uint(doc, bits, "count", count))
			return nullptr;
		return bits;
	}
	}
	return nullptr;
}

static yyjson_mut_val *report_address(yyjson_mut_doc *doc,
	const vmf_address *address)
{
	if (!address->present)
		return yyjson_mut_null(doc);
	if (address->urn.present)
		return yyjson_mut_uint(doc, address->urn.value);
	const vmf_string name = address->name.value;
	return yyjson_mut_strncpy(doc, name.data ? name.data : "", name.size);
}

static bool report_addresses(yyjson_mut_doc *doc, yyjson_mut_val *root,
	const char *key, const vmf_address *items, size_t count)
{
	auto *list = yyjson_mut_obj_add_arr(doc, root, key);
	if (!list)
		return false;
	for (size_t i = 0; i < count; ++i)
		if (!yyjson_mut_arr_append(
				list, report_address(doc, items + i)))
			return false;
	return true;
}

static bool report_descriptor(yyjson_mut_doc *doc, yyjson_mut_val *item,
	const vmf_message_header *message)
{
	const auto &id = message->id;
	auto *identity = yyjson_mut_obj_add_obj(doc, item, "identity");
	return identity && yyjson_mut_obj_add_uint(doc, identity, "umf",
				   id.user_message_format) &&
	       (!id.identification_present ||
		       (yyjson_mut_obj_add_uint(doc, identity, "area",
				id.functional_area) &&
			       yyjson_mut_obj_add_uint(doc, identity, "number",
				       id.message_number))) &&
	       (!id.subtype.present || yyjson_mut_obj_add_uint(doc, identity,
					      "subtype", id.subtype.value)) &&
	       (!id.standard_version.present ||
		       yyjson_mut_obj_add_uint(doc, identity, "version",
			       id.standard_version.value)) &&
	       yyjson_mut_obj_add_bool(
		       doc, item, "has_body", message->has_body) &&
	       yyjson_mut_obj_add_uint(doc, item, "precedence",
		       message->precedence) &&
	       (!message->response.present ||
		       yyjson_mut_obj_add_uint(doc, item, "receipt_compliance",
			       message->response.receipt_compliance));
}

static bool report_fields(yyjson_mut_doc *doc, const vmf_decoded_pdu *pdu,
	yyjson_mut_val *const *fields, size_t descriptors)
{
	size_t count = 0;
	const auto *events = vmf_decoded_pdu_events(pdu, &count);
	size_t budget = SP_VALUE_LIMIT - 65536;

	for (size_t i = 0; i < count; ++i) {
		const auto &item = events[i];
		bool present = item.event.kind == VMF_EVENT_FIELD;
		if (!present && item.event.kind != VMF_EVENT_ABSENT)
			continue;
		if (item.descriptor_index >= descriptors ||
			!charge(&budget, 1, 256) ||
			!charge(&budget, item.key.size, 6) ||
			!charge(&budget, item.path_count, 24))
			return false;
		auto *field = yyjson_mut_obj(doc);
		auto *path = yyjson_mut_obj_add_arr(doc, field, "occurrence");
		if (!path || !yyjson_mut_obj_add_bool(
				doc, field, "present", present))
			return false;
		if (item.key.data &&
			!yyjson_mut_obj_add_val(doc, field, "key",
				yyjson_mut_strncpy(doc, item.key.data,
					item.key.size)))
			return false;
		if (item.event.scope.kind != VMF_SCOPE_NONE &&
			!yyjson_mut_obj_add_uint(
				doc, field, "scope", item.event.scope.id))
			return false;
		for (size_t j = 0; j < item.path_count; ++j)
			if (!yyjson_mut_arr_add_uint(
					doc, path, item.path[j].occurrence))
				return false;
		if (present) {
			auto *value = report_value(doc, &item.event, &budget);
			const char *type = vmf_types[item.event.field_kind];
			if (!value ||
				!yyjson_mut_obj_add_str(
					doc, field, "type", type) ||
				!yyjson_mut_obj_add_val(
					doc, field, "value", value))
				return false;
		}
		if (!yyjson_mut_arr_append(
				fields[item.descriptor_index], field))
			return false;
	}
	return true;
}

static sp_status report(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *pdu = static_cast<const vmf_decoded_pdu *>(
		sp_get_object(in[0], pdu_type.name));
	const vmf_envelope_event *envelope = vmf_decoded_pdu_envelope(pdu);
	const vmf_header_fields *header = vmf_decoded_pdu_header(pdu);
	if (!envelope || !header)
		return sp_fail(diag, "invalid VMF PDU");
	auto *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return sp_fail(diag, "could not allocate VMF report");
	auto *root = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, root);
	auto *messages = yyjson_mut_obj_add_arr(doc, root, "messages");
	yyjson_mut_val *fields[16];
	const char *const names[] = {"", "B", "C", "D", "D1"};
	bool ok = messages &&
		yyjson_mut_obj_add_str(doc, root, "profile",
			names[vmf_decoded_pdu_profile(pdu)]) &&
		yyjson_mut_obj_add_uint(doc, root, "wire_version",
			envelope->wire_version) &&
		yyjson_mut_obj_add_uint(doc, root, "header_octets",
			envelope->header_octets) &&
		yyjson_mut_obj_add_val(doc, root, "originator",
			report_address(doc, &header->originator)) &&
		report_addresses(doc, root, "recipients", header->recipients,
			header->recipient_count) &&
		report_addresses(doc, root, "information_addressees",
			header->information_addressees,
			header->information_addressee_count);
	for (size_t i = 0; ok && i < header->message_count; ++i) {
		auto *item = yyjson_mut_obj(doc);
		fields[i] = yyjson_mut_obj_add_arr(doc, item, "fields");
		ok = fields[i] &&
			report_descriptor(doc, item, header->messages + i) &&
			yyjson_mut_arr_append(messages, item);
	}
	if (!ok || !report_fields(doc, pdu, fields, header->message_count)) {
		yyjson_mut_doc_free(doc);
		return sp_fail(diag, "VMF report exceeds working limits");
	}
	sp_value *value = sp_json_from_mut(doc);
	return value ? sp_emit_owned(emit, context, 0, value)
		     : sp_fail(diag, "could not allocate VMF report");
}

static const sp_port data_input[] = {{"data", "octets", 0}};
static const sp_port decode_inputs[] = {
	{"layouts", "layout[]", 0}, {"data", "octets", 0}};
static const sp_port pdu[] = {{"pdu", "vmf.pdu", 0}};
static const sp_port report_result[] = {{"value", "json", 0}};
static const sp_port selected[] = {{"value", "$type", 0}};
static const sp_setting profile[] = {{"profile", "text", 1}};
static const sp_setting selector_settings[] = {{"descriptor", "u64", 0},
	{"key", "text", 1}, {"occurrence", "u64[]", 0}, {"type", "text", 1}};
static const sp_action actions[] = {
	{"vmf.inspect-envelope", "Inspect VMF Envelope", data_input, 1, pdu, 1,
		profile, 1, 0, prepare_decoder, nullptr, read_pdu,
		destroy_decoder},
	{"vmf.decode-pdu", "Decode VMF PDU", decode_inputs, 2, pdu, 1,
		profile, 1, 0, prepare_decoder, nullptr, read_pdu,
		destroy_decoder},
	{"vmf.select-field", "Select VMF Field", pdu, 1, selected, 1,
		selector_settings, SP_COUNT(selector_settings), 0,
		prepare_selector, nullptr, select_field, destroy_selector},
	{"vmf.report", "VMF JSON Report", pdu, 1, report_result, 1,
		nullptr, 0, 0, nullptr, nullptr, report, nullptr}};

sp_status sp_vmf_decode_register(const sp_host_v3 *host)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_type ||
		host->add_type(host->context, &pdu_type) != SP_OK)
		return SP_ERROR;
	return sp_register(host, actions, SP_COUNT(actions));
}
