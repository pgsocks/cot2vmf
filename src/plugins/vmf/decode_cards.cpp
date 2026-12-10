#include "decode_cards.h"
#include "codec_storage.h"
#include "../../internal.h"
#include "json_value.h"

#include <vmf/decode.h>
#include <stdlib.h>
#include <string.h>

static const sp_type_descriptor pdu_type = {
	"vmf.pdu", SP_LITERAL_NONE, nullptr};

yyjson_mut_val *sp_vmf_hex(yyjson_mut_doc *doc, const void *data, size_t size)
{
	if (size > (SIZE_MAX - 1) / 2)
		return nullptr;
	char *hex = sp_json_builder_string(doc, size * 2);
	if (!hex)
		return nullptr;
	static const char digits[] = "0123456789abcdef";
	const auto *bytes = static_cast<const uint8_t *>(data);
	for (size_t i = 0; i < size; ++i) {
		hex[i * 2] = digits[bytes[i] >> 4];
		hex[i * 2 + 1] = digits[bytes[i] & 15];
	}
	return yyjson_mut_strn(doc, hex, size * 2);
}

bool sp_vmf_json_limit(sp_settings settings, size_t *limit)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *value = yyjson_obj_get(yyjson_doc_get_root(doc), "max_json_bytes");
	bool valid = yyjson_is_uint(value) &&
		yyjson_get_uint(value) <= (SIZE_MAX - 1) / 3;
	if (valid)
		*limit = static_cast<size_t>(yyjson_get_uint(value));
	yyjson_doc_free(doc);
	return valid;
}

bool sp_vmf_working_limit(sp_settings settings, size_t *limit)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *value = yyjson_obj_get(yyjson_doc_get_root(doc),
		"max_working_bytes");
	bool valid = yyjson_is_uint(value) && yyjson_get_uint(value) <= SIZE_MAX;
	if (valid)
		*limit = static_cast<size_t>(yyjson_get_uint(value));
	yyjson_doc_free(doc);
	return valid;
}

sp_status sp_vmf_plan_report(size_t limit, size_t scratch_class,
	size_t document_class, sp_value_bound *output, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	size_t scratch = 0, retained = 0, scratch_cost = 0, document_cost = 0;
	if (!sp_json_builder_sizes(limit, &scratch, &retained) ||
		!sp_memory_required(scratch, 1, &scratch_cost) ||
		!sp_memory_required(retained, 1, &document_cost) ||
		memory->scratch_bytes > SIZE_MAX - scratch_cost ||
		memory->output_bytes > SIZE_MAX - document_cost ||
		!sp_plan_class_size(scratch_class, scratch) ||
		!sp_plan_class_size(document_class, retained) ||
		!sp_plan_callback_scratch(scratch_class))
		return sp_fail(diag, "VMF report storage exceeds limits");
	memory->scratch_bytes += scratch_cost;
	memory->output_bytes += document_cost;
	*output = {true, sp_json_view_size(), true, limit * 3 + 1};
	return SP_OK;
}

static sp_status plan_report(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	size_t limit = 0;
	if (output_count != 1 || !outputs || !memory ||
		!sp_vmf_json_limit(settings, &limit))
		return sp_fail(diag, "VMF report requires finite max_json_bytes");
	*memory = {};
	if (!sp_memory_required(sizeof(size_t), 1, &memory->persistent_bytes))
		return sp_fail(diag, "VMF report state exceeds limits");
	return sp_vmf_plan_report(limit, 3, 4, outputs, memory, diag);
}

sp_status sp_vmf_emit_json_class(yyjson_mut_doc *doc, size_t limit,
	size_t port, size_t document_class, size_t backing_class,
	size_t value_class, sp_emit emit, void *context, sp_diagnostic *diag)
{
	sp_value *value = sp_json_builder_finish(doc, limit, document_class,
		backing_class, value_class, diag);
	return value ? sp_emit_owned(emit, context, port, value) : SP_ERROR;
}

struct alignas(vmf_message_schema) decode_cache {
	vmf_decoder *decoder;
	const sp_value *layouts;
	vmf_schema_set registry;
};

struct decode_state {
	sp_vmf_arena arena;
	vmf_envelope_version profile;
	decode_cache *cache;
	size_t max_working_bytes;
};

static bool decoder_cache_size(size_t count, size_t limit, size_t *bytes)
{
	if (limit < sizeof(decode_cache) ||
		count > (limit - sizeof(decode_cache)) /
			sizeof(vmf_message_schema))
		return false;
	*bytes = sizeof(decode_cache) + count * sizeof(vmf_message_schema);
	return true;
}

static size_t decoded_storage(const vmf_decode_limits *limits, bool inspect)
{
	if (!inspect)
		return vmf_decode_storage_layout(limits).size;
	auto codec = vmf_default_limits();
	return vmf_inspect_storage_layout(limits, &codec).size;
}

bool sp_vmf_plan_decoded(size_t working, bool inspect, bool scratch,
	sp_action_memory *memory)
{
	auto limits = vmf_decode_default_limits();
	limits.max_working_bytes = working;
	size_t bytes = decoded_storage(&limits, inspect);
	size_t *total = scratch ? &memory->scratch_bytes :
		&memory->output_bytes;
	size_t required;
	if (!bytes || !sp_memory_required(bytes, 1, &required) ||
		required > SIZE_MAX - *total || !sp_plan_class_size(4, bytes) ||
		(scratch && !sp_plan_callback_scratch(4)))
		return false;
	*total += required;
	return true;
}

vmf_status sp_vmf_decode_packet(vmf_decoder *decoder, sp_span bytes,
	size_t working, bool inspect, vmf_decoded_pdu **pdu,
	vmf_decode_error *error)
{
	auto limits = vmf_decode_default_limits();
	limits.max_working_bytes = working;
	size_t size = decoded_storage(&limits, inspect);
	void *block = sp_allocate_class(4, size);
	if (!block)
		return VMF_OUT_OF_MEMORY;
	auto read = inspect ? vmf_inspect_envelope_into : vmf_decode_pdu_into;
	vmf_status status = read(decoder, bytes.data, bytes.size, &limits,
		block, size, pdu, error);
	if (status != VMF_OK)
		sp_deallocate(block);
	return status;
}

void sp_vmf_drop_decoded(void *data)
{
	vmf_decoded_pdu_destroy(static_cast<vmf_decoded_pdu *>(data));
	sp_deallocate(data);
}

static const vmf_decoded_pdu *get_pdu(const sp_value *value)
{
	return static_cast<const vmf_decoded_pdu *>(
		sp_unsafe_get_backing(value, pdu_type.name));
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
	sp_deallocate(state->arena.data);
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
	destroy_cache(previous);
	state->cache = nullptr;
	vmf_options options = {};
	vmf_allocator allocator = sp_vmf_allocator(&state->arena);
	options.allocator = &allocator;
	options.profile = state->profile;
	options.limits = vmf_default_limits();
	if (layouts && (!count || count > options.limits.max_schemas))
		return sp_fail(diag, "invalid VMF layout registry size");
	size_t bytes = 0;
	if (!decoder_cache_size(count, state->max_working_bytes, &bytes))
		return sp_fail(diag, "VMF decoder registry exceeds max_working_bytes");
	auto *cache = static_cast<decode_cache *>(sp_allocate_class(3, bytes));
	if (!cache)
		return sp_fail(diag, "could not allocate VMF decoder registry");
	memset(cache, 0, bytes);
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
		if (result == VMF_OUT_OF_MEMORY)
			return sp_fail(diag, "VMF registry exceeds the "
				"max_working_bytes limit");
		return sp_fail(diag, "VMF decoder registry: %s",
			vmf_status_string(result));
	}
	cache->layouts = sp_internal_value_retain(layouts);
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
	size_t working = 0;
	if (!sp_vmf_working_limit(settings, &working))
		return sp_fail(diag, "VMF decode requires finite max_working_bytes");
	auto *state = static_cast<decode_state *>(
		sp_allocate_class(2, sizeof(decode_state)));
	if (!state)
		return sp_fail(diag, "could not allocate VMF decode state");
	memset(state, 0, sizeof(*state));
	state->profile = static_cast<vmf_envelope_version>(index + 1);
	state->max_working_bytes = working;
	*out = state;
	if (!sp_vmf_open_codec(&state->arena, count == 1 ?
		SP_VMF_INSPECT : SP_VMF_DECODE, working, 5))
		return sp_fail(diag, "could not reserve VMF decoder storage");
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
	vmf_status code = sp_vmf_decode_packet(state->cache->decoder, bytes,
		state->max_working_bytes, count == 1, &pdu, &error);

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

	sp_backing *backing = sp_backing_create_class(pdu, sp_vmf_drop_decoded,
		0);
	if (!backing) {
		sp_vmf_drop_decoded(pdu);
		return sp_fail(diag, "could not retain VMF PDU backing");
	}
	const uint8_t marker = 1;
	const sp_type_memory memory = {sizeof(marker), alignof(uint8_t)};
	sp_value *value = sp_make_backed_object_class(&pdu_type, &memory,
		&marker, backing, 1);
	sp_backing_release(backing);
	if (!value)
		return sp_fail(diag, "could not allocate VMF PDU value");
	return sp_emit_owned(emit, context, 0, value);
}

struct field_selector {
	yyjson_doc *settings;
	const char *key;
	const char *type;
	yyjson_val *path;
	uint64_t descriptor;
	size_t max_output_bytes;
};

static const char *const vmf_types[] = {"bool", "u64", "i64", "u64", "u64",
	"text", "octets", "bits"};

static bool selector_limit(sp_settings settings, size_t *limit)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	const char *type = sp_string(yyjson_obj_get(root, "type"));
	bool variable = type && (!strcmp(type, "text") || !strcmp(type, "octets") ||
		!strcmp(type, "bits"));
	yyjson_val *value = yyjson_obj_get(root, "max_output_bytes");
	bool valid = !variable ||
		(yyjson_is_uint(value) && yyjson_get_uint(value) < SIZE_MAX);
	*limit = variable && valid ? static_cast<size_t>(yyjson_get_uint(value)) : 0;
	yyjson_doc_free(doc);
	return valid;
}

static sp_status prepare_selector(void **out, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *selector = static_cast<field_selector *>(
		sp_allocate_class(1, sizeof(field_selector)));
	if (!selector)
		return sp_fail(diag, "could not allocate VMF selector");
	memset(selector, 0, sizeof(*selector));
	*out = selector;
	if (!selector_limit(settings, &selector->max_output_bytes))
		return sp_fail(diag, "VMF field selection requires max_output_bytes");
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

static sp_value *native_field(const vmf_event *event, size_t max_bytes)
{
	const vmf_field &value = event->as.field.value;
	switch (event->field_kind) {
	case VMF_FIELD_BOOL:
		return sp_make_bool_class(value.boolean.value, 0);
	case VMF_FIELD_UNSIGNED:
		return sp_make_u64_class(value.unsigned_integer.value, 0);
	case VMF_FIELD_SIGNED:
		return sp_make_i64_class(value.signed_integer.value, 0);
	case VMF_FIELD_ENUM:
		return sp_make_u64_class(value.enumeration.code, 0);
	case VMF_FIELD_SCALED:
		return sp_make_u64_class(value.scaled.code, 0);
	case VMF_FIELD_TEXT:
		return value.text.size <= max_bytes ?
			sp_make_text_class(value.text.data, value.text.size, 0) : nullptr;
	case VMF_FIELD_OCTETS:
		return value.octets.size <= max_bytes ?
			sp_make_octets_class(value.octets.data, value.octets.size, 0) : nullptr;
	case VMF_FIELD_BITS:
		return value.bits.bit_count / 8 +
			(value.bits.bit_count % 8 != 0) <= max_bytes ?
			sp_make_bits_class(value.bits.data, value.bits.bit_count, 0) : nullptr;
	}
	return nullptr;
}

static sp_status select_field(void *data, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *selector = static_cast<const field_selector *>(data);
	const auto *pdu = get_pdu(in[0]);
	if (!pdu)
		return sp_fail(diag, "invalid VMF PDU");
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
		const vmf_field &field = item->event.as.field.value;
		size_t bytes = 0;
		if (item->event.field_kind == VMF_FIELD_TEXT)
			bytes = field.text.size;
		else if (item->event.field_kind == VMF_FIELD_OCTETS)
			bytes = field.octets.size;
		else if (item->event.field_kind == VMF_FIELD_BITS)
			bytes = field.bits.bit_count / 8 + (field.bits.bit_count % 8 != 0);
		if (bytes > selector->max_output_bytes)
			return sp_fail(diag, "VMF field exceeds max_output_bytes");
		sp_value *value = native_field(&item->event, selector->max_output_bytes);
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
		return yyjson_mut_strn(doc,
			value.text.data ? value.text.data : "",
			value.text.size);
	case VMF_FIELD_OCTETS:
		if (!charge(budget, value.octets.size, 2))
			return nullptr;
		return sp_vmf_hex(doc, value.octets.data, value.octets.size);
	case VMF_FIELD_BITS: {
		size_t count = value.bits.bit_count;
		size_t bytes = count / 8 + (count % 8 != 0);
		if (!charge(budget, bytes, 2))
			return nullptr;
		auto *bits = yyjson_mut_obj(doc);
		if (!yyjson_mut_obj_add_val(doc, bits, "hex",
				sp_vmf_hex(doc, value.bits.data, bytes)) ||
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
	return yyjson_mut_strn(doc, name.data ? name.data : "", name.size);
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
	yyjson_mut_val *const *fields, size_t descriptors, size_t limit)
{
	size_t count = 0;
	const auto *events = vmf_decoded_pdu_events(pdu, &count);
	size_t budget = limit;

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
				yyjson_mut_strn(doc, item.key.data,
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

static sp_status prepare_report(void **out, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	size_t limit = 0;
	if (!sp_vmf_json_limit(settings, &limit))
		return sp_fail(diag, "VMF report requires finite max_json_bytes");
	auto *state = static_cast<size_t *>(sp_allocate_class(2, sizeof(size_t)));
	if (!state)
		return sp_fail(diag, "could not allocate VMF report state");
	*state = limit;
	*out = state;
	return SP_OK;
}

static sp_status report(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *pdu = get_pdu(in[0]);
	if (!pdu)
		return sp_fail(diag, "invalid VMF PDU");
	const vmf_envelope_event *envelope = vmf_decoded_pdu_envelope(pdu);
	const vmf_header_fields *header = vmf_decoded_pdu_header(pdu);
	if (!envelope || !header)
		return sp_fail(diag, "invalid VMF PDU");
	size_t limit = *static_cast<const size_t *>(state);
	auto *doc = sp_json_builder_begin(limit, 3);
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
	if (!ok || !report_fields(doc, pdu, fields, header->message_count,
		*static_cast<size_t *>(state))) {
		yyjson_mut_doc_free(doc);
		return sp_fail(diag, "VMF report exceeds working limits");
	}
	return sp_vmf_emit_json_class(doc, limit, 0, 4, 0, 1, emit, context,
		diag);
}

static const sp_port data_input[] = {{"data", "octets", 0}};
static const sp_port decode_inputs[] = {
	{"layouts", "layout[]", 0}, {"data", "octets", 0}};
static const sp_port pdu[] = {{"pdu", "vmf.pdu", 0}};
static const sp_port report_result[] = {{"value", "json", 0}};
static const sp_port selected[] = {{"value", "$type", SP_OPTIONAL}};
static const sp_setting profile[] = {{"profile", "text", 1},
	{"max_working_bytes", "u64", 1}};
static const sp_setting report_settings[] = {{"max_json_bytes", "u64", 1}};
static const sp_setting selector_settings[] = {{"descriptor", "u64", 0},
	{"key", "text", 1}, {"occurrence", "u64[]", 0}, {"type", "text", 1},
	{"max_output_bytes", "u64", 0}};
static const sp_action actions[] = {
	{"vmf.inspect-envelope", "Inspect VMF Envelope", data_input, 1, pdu, 1,
		profile, SP_COUNT(profile), 0, prepare_decoder, nullptr, read_pdu,
		destroy_decoder},
	{"vmf.decode-pdu", "Decode VMF PDU", decode_inputs, 2, pdu, 1,
		profile, SP_COUNT(profile), 0, prepare_decoder, nullptr, read_pdu,
		destroy_decoder},
	{"vmf.select-field", "Select VMF Field", pdu, 1, selected, 1,
		selector_settings, SP_COUNT(selector_settings), 0,
		prepare_selector, nullptr, select_field, destroy_selector},
	{"vmf.report", "VMF JSON Report", pdu, 1, report_result, 1,
		report_settings, 1, 0, prepare_report, nullptr, report, sp_deallocate}};

sp_status sp_vmf_decode_register(const sp_host_v3 *host)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_type ||
		host->add_type(host->context, &pdu_type) != SP_OK)
		return SP_ERROR;
	return sp_register(host, actions, SP_COUNT(actions));
}

static sp_status plan_pdu(sp_settings settings, const char *const *types,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	size_t working = 0;
	if ((input_count != 1 && input_count != 2) || output_count != 1 ||
		!outputs || !memory || !sp_vmf_working_limit(settings, &working))
		return sp_fail(diag, "VMF decode requires finite max_working_bytes");
	*memory = {};
	size_t count = 0;
	if (input_count == 2) {
		char element[sizeof("layout")];
		size_t max_count = vmf_default_limits().max_schemas;
		if (!types || !sp_list_type(types[0], element, sizeof(element),
			&count) || count > max_count)
			count = max_count;
	}
	size_t cache = 0;
	if (!decoder_cache_size(count, working, &cache))
		cache = working;
	size_t state = 0, registry = 0;
	if (!sp_memory_required(sizeof(decode_state), 1, &state) ||
		!sp_memory_required(cache, 1, &registry) ||
		state > SIZE_MAX - registry)
		return sp_fail(diag, "VMF decoder memory plan exceeds limits");
	memory->persistent_bytes = state + registry;
	if (!sp_plan_class_size(3, cache ? cache : 1) ||
		!sp_vmf_plan_codec(input_count == 1 ? SP_VMF_INSPECT :
			SP_VMF_DECODE, working, 5, memory))
		return sp_fail(diag, "VMF decoder storage exceeds limits");
	if (!sp_vmf_plan_decoded(working, input_count == 1, false, memory))
		return sp_fail(diag, "VMF decoded storage exceeds limits");
	outputs[0] = {true, sizeof(uint8_t), false, 0};
	return SP_OK;
}

static sp_status plan_selector(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	size_t limit = 0;
	if (input_count != 1 || output_count != 1 || !outputs || !memory ||
		!selector_limit(settings, &limit))
		return sp_fail(diag, "VMF field selection requires "
			"max_output_bytes for variable fields");
	*memory = {};
	if (!sp_memory_required(sizeof(field_selector), 1, &memory->persistent_bytes))
		return sp_fail(diag, "VMF field selector state exceeds limits");
	outputs[0] = {true, limit, false, 0};
	return SP_OK;
}

sp_status sp_vmf_decode_plans(const sp_host_v5 *host)
{
	static const sp_type_memory memory = {sizeof(uint8_t), alignof(uint8_t)};
	static const sp_allocation_class classes[] = {
		{sp_backing_allocation_size(), 0, 1},
		{sp_backed_object_allocation_size(sizeof(uint8_t)), 0, 1},
		{sizeof(decode_state), 1, 0},
		{SP_ALLOCATION_CLASS_PLANNED, 1, 0},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 1, 0}};
	static const sp_allocation_class selector_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	static const sp_allocation_class report_classes[] = {
		{sp_backing_allocation_size(), 0, 1},
		{sp_json_view_allocation_size(), 0, 1},
		{sizeof(size_t), 1, 0},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1}};
	if (host->add_type_memory(host->context, &pdu_type, &memory) != SP_OK ||
		host->add_backing_destructor(host->context,
			sp_vmf_drop_decoded) != SP_OK ||
		host->add_memory_plan(host->context, &actions[3],
			plan_report) != SP_OK ||
		host->add_allocation_classes(host->context, &actions[3], report_classes,
			SP_COUNT(report_classes)) != SP_OK ||
		host->require_class_outputs(host->context, &actions[3]) != SP_OK ||
		host->require_class_allocations(host->context, &actions[3]) != SP_OK ||
		host->add_memory_plan(host->context, &actions[2], plan_selector) != SP_OK ||
		host->add_allocation_classes(host->context, &actions[2], selector_classes,
			SP_COUNT(selector_classes)) != SP_OK ||
		host->require_class_outputs(host->context, &actions[2]) != SP_OK ||
		host->require_class_allocations(host->context, &actions[2]) != SP_OK)
		return SP_ERROR;
	for (size_t i = 0; i < 2; ++i)
		if (host->add_memory_plan(host->context, &actions[i], plan_pdu) != SP_OK ||
			host->add_allocation_classes(host->context, &actions[i], classes,
				SP_COUNT(classes)) != SP_OK ||
			host->require_class_outputs(host->context, &actions[i]) != SP_OK ||
			host->require_class_allocations(host->context, &actions[i]) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}
