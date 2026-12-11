#include "vmf_plugin.h"

#include "../../internal.h"
#include "decode_cards.h"
#include "codec_storage.h"
#include "header_card.h"
#include "json_value.h"
#include "plugin_support.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vmf/author.h>
#include <vmf/decode.h>
#include <vmf/schema_json.h>

static sp_value *load_schema(
	sp_settings json, bool message_only, sp_diagnostic *diag,
	bool fixed_class = false);
static sp_value *parse_field_literal(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag);
static sp_value *parse_payload_literal(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag);

static sp_value *parse_layout_literal(
	sp_settings json, const sp_literal_reader *, sp_diagnostic *diag)
{
	return load_schema(json, false, diag);
}

static const sp_type_descriptor layout_type = {
	"layout", SP_LITERAL_JSON, parse_layout_literal};
static const sp_type_descriptor field_type_descriptor = {
	"field", SP_LITERAL_JSON, parse_field_literal};
static const sp_type_descriptor payload_type = {
	"payload", SP_LITERAL_JSON, parse_payload_literal};
static const sp_type_memory reference_memory = {1, 1};

static sp_value *make_reference(const sp_type_descriptor *type, void *object,
	void (*destroy)(void *))
{
	sp_backing *backing = sp_backing_create(object, destroy);
	if (!backing) {
		destroy(object);
		return nullptr;
	}
	const unsigned char marker = 0;
	sp_value *value = sp_make_backed_object(type, &reference_memory, &marker,
		backing);
	sp_backing_release(backing);
	return value;
}

static sp_value *make_reference_class(const sp_type_descriptor *type,
	void *object, void (*destroy)(void *), size_t backing_class,
	size_t value_class)
{
	sp_backing *backing = sp_backing_create_class(object, destroy, backing_class);
	if (!backing) {
		destroy(object);
		return nullptr;
	}
	const unsigned char marker = 0;
	sp_value *value = sp_make_backed_object_class(type, &reference_memory,
		&marker, backing, value_class);
	sp_backing_release(backing);
	return value;
}

static void schema_destroy(void *object)
{
	vmf_schema_json_destroy(
		static_cast<vmf_schema_json_document *>(object));
}

static sp_value *load_schema(
	sp_settings json, bool message_only, sp_diagnostic *diag, bool fixed_class)
{
	vmf_schema_json_options options = vmf_schema_json_default_options();
	vmf_schema_json_error error = {};
	vmf_schema_json_document *document = nullptr;
	auto load =
		message_only ? vmf_schema_json_load_message : vmf_schema_json_load;
	if (load(json.data, json.size, &options, &document, &error) != VMF_OK) {
		sp_fail(diag, "VMF layout %s: %s", error.path, error.message);
		return nullptr;
	}
	const vmf_schema_set *set = vmf_schema_json_schemas(document);
	if (set->message_count != 1) {
		sp_fail(diag, "layout needs exactly one message");
		schema_destroy(document);
		return nullptr;
	}
	sp_value *layout = fixed_class ?
		make_reference_class(&layout_type, document, schema_destroy, 0, 1) :
		make_reference(&layout_type, document, schema_destroy);
	return layout;
}

const vmf_schema_set *sp_vmf_layout_schema(const sp_value *value)
{
	const auto *document = static_cast<const vmf_schema_json_document *>(
		sp_unsafe_get_backing(value, "layout"));
	return document ? vmf_schema_json_schemas(document) : nullptr;
}

static sp_status layout_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	*state = load_schema(settings, true, diag, true);
	return *state ? SP_OK : SP_ERROR;
}

static void layout_destroy(void *state)
{
	sp_value_release(static_cast<const sp_value *>(state));
}

static sp_status layout_value(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	return emit(context, 0, static_cast<const sp_value *>(state));
}

struct field_location {
	const sp_value *key;
	const sp_value *occurrence;
	const sp_value *layout;
	const vmf_index_schema *index;
	vmf_field_kind kind;
	size_t batch_limit;
};

struct field_assignment {
	field_location location;
	const sp_value *value;
};

static sp_status bind_field(const sp_value *layout,
	const field_assignment *item, vmf_author_field *field,
	vmf_repeat_occurrence *path, sp_diagnostic *diag,
	bool defer_occurrence = false, const char *expected = nullptr);

static void clear_location(field_location *location)
{
	sp_value_release(location->occurrence);
	sp_value_release(location->key);
	sp_value_release(location->layout);
}

static sp_value *load_occurrence(yyjson_val *path, bool fixed_class = false)
{
	const sp_value *items[VMF_AUTHOR_ERROR_PATH_CAPACITY];
	if (!yyjson_is_arr(path) || yyjson_arr_size(path) > SP_COUNT(items))
		return nullptr;

	size_t index, count;
	yyjson_val *item;
	yyjson_arr_foreach(path, index, count, item)
	{
		if (!yyjson_is_uint(item))
			break;
		items[index] = fixed_class ? sp_make_u64_class(yyjson_get_uint(item), 5) :
			sp_make_u64(yyjson_get_uint(item));
		if (!items[index])
			break;
	}
	sp_value *occurrence =
		index == count ? (fixed_class ?
			sp_internal_make_sequence_class("u64[]", items, count, 6) :
			sp_internal_make_sequence("u64[]", items, count))
			       : nullptr;
	for (size_t i = 0; i < index; ++i)
		sp_value_release(items[i]);
	return occurrence;
}

static sp_status load_location(
	yyjson_val *object, field_location *location, sp_diagnostic *diag,
	bool fixed_class = false)
{
	const char *key = sp_string(yyjson_obj_get(object, "key"));
	if (!key || !*key)
		return sp_fail(diag, "invalid field key or occurrence");

	yyjson_val *path = yyjson_obj_get(object, "occurrence");
	location->key = fixed_class ? sp_make_text_class(key, strlen(key), 4) :
		sp_make_text(key, strlen(key));
	location->occurrence = path ? load_occurrence(path, fixed_class) : nullptr;
	if (!location->key || (path && !location->occurrence))
		return sp_fail(diag, "invalid field key or occurrence");
	return SP_OK;
}

static sp_status prepare_location(void **state, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag,
	const char *expected, bool fixed_class)
{
	auto *location = static_cast<field_location *>(
		fixed_class ? sp_allocate_class(3, sizeof(field_location)) :
		sp_allocate(sizeof(field_location)));
	if (!location)
		return SP_ERROR;
	memset(location, 0, sizeof(*location));
	*state = location;
	yyjson_doc *doc = sp_parse(settings);
	sp_status status =
		load_location(yyjson_doc_get_root(doc), location, diag, fixed_class);
	yyjson_doc_free(doc);
	if (status == SP_OK && count == 3 && in[2]) {
		field_assignment item = {*location, in[0]};
		if (in[1])
			item.location.occurrence = in[1];
		vmf_author_field field = {};
		vmf_repeat_occurrence path[VMF_AUTHOR_ERROR_PATH_CAPACITY];
		status = bind_field(in[2], &item, &field, path, diag, true,
			expected);
		if (status == SP_OK) {
			location->layout = sp_internal_value_retain(in[2]);
			location->index = field.address.index;
			location->kind = field.kind;
		}
	}
	return status;
}

static sp_status field_prepare(void **state, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag)
{
	return prepare_location(state, settings, in, count, diag, nullptr, true);
}

static sp_status field_batch_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	const char *key = sp_string(yyjson_obj_get(root, "key"));
	yyjson_val *limit = yyjson_obj_get(root, "max_items");
	bool valid = key && *key && yyjson_is_uint(limit) &&
		yyjson_get_uint(limit) <= SIZE_MAX / sizeof(sp_value *);
	auto *location = valid ? static_cast<field_location *>(
		sp_allocate_class(5, sizeof(field_location))) : nullptr;
	if (location) {
		memset(location, 0, sizeof(*location));
		location->key = sp_make_text_class(key, strlen(key), 6);
		location->batch_limit = static_cast<size_t>(yyjson_get_uint(limit));
	}
	yyjson_doc_free(doc);
	*state = location;
	return location && location->key ? SP_OK :
		sp_fail(diag, "VMF field batch requires a key and finite max_items");
}

#define FIELD_PREPARE(type) \
	static sp_status prepare_##type(void **state, sp_settings settings, \
		const sp_value *const *in, size_t count, sp_diagnostic *diag) \
	{ \
		return prepare_location(state, settings, in, count, diag, \
			#type, true); \
	}

FIELD_PREPARE(bool)
FIELD_PREPARE(u64)
FIELD_PREPARE(i64)
FIELD_PREPARE(text)
FIELD_PREPARE(bits)
FIELD_PREPARE(octets)
#undef FIELD_PREPARE

static void field_destroy(void *state)
{
	auto *location = static_cast<field_location *>(state);
	clear_location(location);
	sp_deallocate(location);
}

static void assignment_destroy(void *object)
{
	auto *assignment = static_cast<field_assignment *>(object);
	sp_value_release(assignment->value);
	clear_location(&assignment->location);
	sp_deallocate(assignment);
}

static sp_value *make_assignment(const field_location *location,
	const sp_value *value, const sp_type_descriptor *type =
		&field_type_descriptor, bool fixed_class = false,
	size_t class_base = 0)
{
	auto *assignment = static_cast<field_assignment *>(
		fixed_class ? sp_allocate_class(class_base, sizeof(field_assignment)) :
		sp_allocate(sizeof(field_assignment)));
	if (!assignment)
		return nullptr;
	assignment->location = *location;
	sp_internal_value_retain(location->key);
	sp_internal_value_retain(location->occurrence);
	sp_internal_value_retain(location->layout);
	assignment->value = sp_internal_value_retain(value);
	sp_value *field = fixed_class ?
		make_reference_class(type, assignment, assignment_destroy,
			class_base + 1, class_base + 2) :
		make_reference(type, assignment, assignment_destroy);
	return field;
}

static sp_status field_value(void *state, uint64_t, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	if (!in[0])
		return SP_OK;
	field_location location = *static_cast<const field_location *>(state);
	if (count == 3 && in[1])
		location.occurrence = in[1];
	if (sp_get_count(location.occurrence) > VMF_AUTHOR_ERROR_PATH_CAPACITY)
		return sp_fail(diag, "VMF occurrence path is too deep");
	if (count == 3 && in[2]) {
		field_assignment item = {location, in[0]};
		vmf_author_field field = {};
		vmf_repeat_occurrence path[VMF_AUTHOR_ERROR_PATH_CAPACITY];
		if (bind_field(in[2], &item, &field, path, diag) != SP_OK)
			return SP_ERROR;
		location.layout = in[2];
		location.index = field.address.index;
		location.kind = field.kind;
	}
	return sp_emit_owned(emit, context, 0,
		make_assignment(&location, in[0], &field_type_descriptor, true));
}

static const sp_type_descriptor control_type = {
	"vmf.control", SP_LITERAL_NONE, nullptr};

static sp_status control_value(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	if (!in[0])
		return SP_OK;
	field_location location = *static_cast<const field_location *>(state);
	if (in[1])
		location.occurrence = in[1];
	if (sp_get_count(location.occurrence) > VMF_AUTHOR_ERROR_PATH_CAPACITY)
		return sp_fail(diag, "VMF control occurrence path is too deep");
	return sp_emit_owned(emit, context, 0,
		make_assignment(&location, in[0], &control_type, true));
}

static sp_status field_batch(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	size_t count = sp_get_count(in[0]);
	if (count != sp_get_count(in[1]) ||
		count > static_cast<const field_location *>(state)->batch_limit)
		return sp_fail(diag,
			"VMF values and occurrences must match and fit max_items");
	auto **items = count ? static_cast<const sp_value **>(
		sp_allocate_class(0, count * sizeof(sp_value *))) : nullptr;
	if (count && !items)
		return sp_fail(diag, "could not allocate VMF field batch");
	field_location location = *static_cast<const field_location *>(state);
	size_t i = 0;
	for (; i < count; ++i) {
		location.occurrence = sp_get_item(in[1], i);
		const sp_value *value = sp_get_item(in[0], i);
		if (!value || !location.occurrence ||
			sp_get_count(location.occurrence) >
				VMF_AUTHOR_ERROR_PATH_CAPACITY)
			break;
		items[i] = make_assignment(&location, value, &field_type_descriptor,
			true, 1);
		if (!items[i])
			break;
	}
	const char *values = sp_value_type(in[0]);
	char type[SP_TYPE_MAX_BYTES + 1] = "field[]";
	if (values[strlen(values) - 2] != '[')
		snprintf(type, sizeof(type), "field[%zu]", count);
	sp_value *result = i == count ?
		sp_internal_make_sequence_class(type, items, count, 4) : nullptr;
	for (size_t j = 0; j < i; ++j)
		sp_value_release(items[j]);
	sp_deallocate(items);
	if (!result)
		return sp_fail(diag, "invalid VMF field batch at entry %zu", i);
	return sp_emit_owned(emit, context, 0, result);
}

static sp_status codec_prepare(void **, sp_settings, const sp_value *const *in,
	size_t, sp_diagnostic *diag)
{
	if (in[0] && !sp_vmf_layout_schema(in[0]))
		return sp_fail(diag, "invalid VMF layout object");
	return SP_OK;
}

static bool payload_limit(sp_settings settings, size_t *limit)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *value = yyjson_obj_get(yyjson_doc_get_root(doc),
		"max_working_bytes");
	bool valid = yyjson_is_uint(value) && yyjson_get_uint(value) < SIZE_MAX;
	*limit = valid ? static_cast<size_t>(yyjson_get_uint(value)) : 0;
	yyjson_doc_free(doc);
	return valid;
}

static sp_status payload_prepare(void **state, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag)
{
	size_t limit = 0;
	if (!payload_limit(settings, &limit))
		return sp_fail(diag, "VMF payload requires max_working_bytes");
	if (codec_prepare(nullptr, settings, in, count, diag) != SP_OK)
		return SP_ERROR;
	auto *stored = static_cast<size_t *>(sp_allocate_class(4, sizeof(size_t)));
	if (!stored)
		return sp_fail(diag, "could not allocate VMF payload state");
	*stored = limit;
	*state = stored;
	return SP_OK;
}

struct codec_state {
	sp_vmf_arena arena;
	vmf_envelope_version profile;
	const sp_value *layout;
	vmf_prepared_schema *prepared;
	vmf_decoder *reader;
	vmf_author_workspace *writer;
	bool strict;
	size_t max_json_bytes;
	size_t max_encoded_bytes;
	size_t max_working_bytes;
	sp_vmf_encoder_plan plan;
};

static bool encode_limits(sp_settings settings, size_t pool_bytes,
	size_t *encoded, size_t *json, size_t *working)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	yyjson_val *output = yyjson_obj_get(root, "max_encoded_bytes");
	yyjson_val *scratch = yyjson_obj_get(root, "max_working_bytes");
	bool has_limit = yyjson_is_uint(output) &&
		yyjson_get_uint(output) < SIZE_MAX;
	bool ok = (has_limit || (!output && pool_bytes)) &&
		yyjson_is_uint(scratch) &&
		yyjson_get_uint(scratch) < SIZE_MAX &&
		sp_vmf_json_limit(settings, json);
	if (ok) {
		*encoded = has_limit ? yyjson_get_uint(output) : pool_bytes;
		if (pool_bytes && *encoded > pool_bytes)
			*encoded = pool_bytes;
		*working = static_cast<size_t>(yyjson_get_uint(scratch));
	}
	yyjson_doc_free(doc);
	return ok;
}

struct packet_header {
	vmf_message_header message;
	vmf_header header;
	vmf_envelope_event envelope;
	sp_vmf_header_scratch scratch;
};

static sp_status build_header(const vmf_schema_set *set,
	vmf_envelope_version profile, const sp_value *requested,
	packet_header *packet, sp_diagnostic *diag)
{
	packet->message.has_body = true;
	vmf_status code = vmf_schema_message_id_for_profile(
		set, set->messages, profile, &packet->message.id);
	if (code != VMF_OK)
		return sp_fail(diag, "VMF layout identity: %s",
			vmf_status_string(code));
	vmf_header_fields *fields = profile == VMF_ENVELOPE_C ?
		&packet->header.c.fields : &packet->header.d.fields;
	sp_status status = sp_vmf_apply_header(requested, profile, fields,
		&packet->message, &packet->scratch, diag);
	fields->messages = &packet->message;
	fields->message_count = 1;
	packet->envelope = {static_cast<uint8_t>(profile), &packet->header,
		vmf_header_layout(profile).size, VMF_LENGTH_UNKNOWN,
		VMF_LENGTH_UNKNOWN};
	return status;
}

static void clear_codec(codec_state *codec)
{
	vmf_decoder_destroy(codec->reader);
	vmf_author_workspace_destroy(codec->writer);
	vmf_prepared_schema_destroy(codec->prepared);
	sp_value_release(codec->layout);
	codec->reader = nullptr;
	codec->writer = nullptr;
	codec->prepared = nullptr;
	codec->layout = nullptr;
}

static void destroy_codec(void *state)
{
	auto *codec = static_cast<codec_state *>(state);
	if (!codec)
		return;
	clear_codec(codec);
	sp_deallocate(codec->arena.data);
	sp_deallocate(codec);
}

static size_t encoder_header_budget(bool header_input)
{
	size_t bytes = sizeof(vmf_header) + sizeof(vmf_message_header) +
		4 * alignof(max_align_t);
	/* The header card allows 16 addressees in total, one originator,
	 * and one response. The wire codec bounds names and amplification.
	 */
	if (header_input)
		bytes += 17 * (sizeof(vmf_address) + 66) + 52;
	return bytes;
}

static size_t encoder_schema_nodes(const vmf_message_schema &message,
	size_t ceiling)
{
	/* Normalization adds a root, group nodes and both a container and
	 * a body per repeat. Counting each row's ancestors is an upper bound.
	 */
	size_t nodes = 1 + message.index_count;
	size_t minimum = message.repeat_count;
	auto require = [&](size_t count) {
		if (count > minimum)
			minimum = count;
	};
	for (size_t i = 0; i < message.index_count && nodes < ceiling; ++i) {
		const auto &index = message.indexes[i];
		nodes += index.group_code.count + 2 * index.repeat_code.count;
		require(index.index_number.count);
		const auto *refinements = index.refinements;
		if (!refinements)
			continue;
		require(refinements->allowed_count);
		if (refinements->scale)
			require(refinements->scale->sentinel_count);
		if (refinements->when) {
			const auto &condition = *refinements->when;
			require(condition.term_count);
			for (size_t j = 0; j < condition.term_count; ++j)
				require(condition.terms[j].value_count);
		}
	}
	if (minimum > nodes)
		nodes = minimum;
	return nodes < ceiling ? nodes : ceiling;
}

static vmf_author_options encoder_options(const vmf_schema_set *set,
	vmf_envelope_version profile, const sp_vmf_encoder_plan *plan)
{
	auto options = vmf_author_options_for_schemas(set);
	options.codec.profile = profile;
	if (plan) {
		auto &limits = options.codec.limits;
		limits.max_header_bytes =
			encoder_header_budget(plan->header_input);
		limits.max_schema_nodes = encoder_schema_nodes(set->messages[0],
			limits.max_schema_nodes);
	}
	return options;
}

static sp_status bind_codec(codec_state *codec, const sp_value *layout,
	bool writing, sp_diagnostic *diag)
{
	if (codec->prepared && codec->layout == layout)
		return SP_OK;
	const vmf_schema_set *set = sp_vmf_layout_schema(layout);
	if (!set)
		return sp_fail(diag, "invalid VMF layout object");
	clear_codec(codec);
	const auto *plan = codec->plan.arena_bytes ? &codec->plan : nullptr;
	vmf_author_options options = encoder_options(set, codec->profile, plan);
	vmf_allocator allocator = sp_vmf_allocator(&codec->arena);
	options.codec.allocator = &allocator;
	if (writing) {
		options.max_working_bytes = codec->max_working_bytes;
		options.codec.limits.max_pdu_octets = codec->max_encoded_bytes;
	}
	vmf_error error = {};
	vmf_status status = vmf_prepared_schema_create(
		&options.codec, &codec->prepared, &error);
	if (status == VMF_OK) {
		if (writing)
			status = vmf_author_workspace_create(codec->prepared,
				&options, &codec->writer, nullptr);
		else
			status = vmf_decoder_create_prepared(
				codec->prepared, &codec->reader, &error);
	}
	if (status != VMF_OK) {
		clear_codec(codec);
		if (status == VMF_OUT_OF_MEMORY)
			return sp_fail(diag, "VMF codec storage exceeds the "
				"max_working_bytes limit");
		return sp_fail(diag, "VMF layout profile %s: %s",
			codec->profile == VMF_ENVELOPE_C ? "C" : "D",
			vmf_status_string(status));
	}
	codec->layout = sp_internal_value_retain(layout);
	return SP_OK;
}

static sp_status prepare_codec(void **state, sp_settings settings,
	const sp_value *const *in, vmf_envelope_version profile,
	sp_diagnostic *diag, const sp_vmf_encoder_plan *plan = nullptr)
{
	bool writing = profile != VMF_ENVELOPE_UNSPECIFIED;
	auto *codec = static_cast<codec_state *>(
		sp_allocate_class(writing ? 3 : 2, sizeof(codec_state)));
	if (!codec)
		return SP_ERROR;
	memset(codec, 0, sizeof(*codec));
	*state = codec;
	yyjson_doc *doc = sp_parse(settings);
	auto *root = yyjson_doc_get_root(doc);
	codec->profile = profile;
	if (writing) {
		size_t pool_bytes = sp_internal_output_buffer_capacity(0);
		if (!encode_limits(settings, pool_bytes,
			&codec->max_encoded_bytes, &codec->max_json_bytes,
			&codec->max_working_bytes)) {
			yyjson_doc_free(doc);
			return sp_fail(diag, "VMF encode requires finite "
				"max_encoded_bytes, max_json_bytes and "
				"max_working_bytes");
		}
		const char *policy =
			sp_string(yyjson_obj_get(root, "unused_fields"));
		codec->strict = policy && !strcmp(policy, "error");
		if (policy && !codec->strict && strcmp(policy, "report")) {
			yyjson_doc_free(doc);
			return sp_fail(diag, "expected report or error policy");
		}
		if (plan) {
			codec->plan = *plan;
			codec->max_json_bytes = plan->report_bytes;
		}
	} else {
		if (!sp_vmf_json_limit(settings, &codec->max_json_bytes) ||
			!sp_vmf_working_limit(settings, &codec->max_working_bytes)) {
			yyjson_doc_free(doc);
			return sp_fail(diag, "VMF decode requires finite "
				"max_json_bytes and max_working_bytes");
		}
		auto *setting = yyjson_obj_get(root, "profile");
		if (yyjson_equals_str(setting, "C"))
			codec->profile = VMF_ENVELOPE_C;
		else if (yyjson_equals_str(setting, "D"))
			codec->profile = VMF_ENVELOPE_D;
	}
	yyjson_doc_free(doc);
	if (!codec->profile)
		return sp_fail(diag, "expected C or D profile");
	bool reserved = plan ?
		sp_vmf_open_arena(&codec->arena, plan->arena_bytes, 7) :
		sp_vmf_open_codec(&codec->arena,
			writing ? SP_VMF_ENCODE : SP_VMF_DECODE,
			codec->max_working_bytes, writing ? 7 : 6);
	if (!reserved)
		return sp_fail(diag, "could not reserve VMF codec storage");
	if (!in[0])
		return SP_OK;
	if (bind_codec(codec, in[0], writing, diag) != SP_OK)
		return SP_ERROR;
	if (!writing || !in[2])
		return SP_OK;
	const vmf_schema_set *set = sp_vmf_layout_schema(in[0]);
	packet_header packet = {};
	if (build_header(set, profile, in[2], &packet, diag) != SP_OK)
		return SP_ERROR;
	auto options = encoder_options(set, profile, plan);
	options.max_working_bytes = codec->max_working_bytes;
	options.codec.limits.max_pdu_octets = codec->max_encoded_bytes;
	vmf_author_error error = {};
	vmf_status code =
		vmf_author_validate_header(&options, &packet.envelope, &error);
	return code == VMF_OK ? SP_OK : sp_fail(diag, "VMF header: %s",
		vmf_status_string(code));
}

static sp_status decode_prepare(void **state, sp_settings settings,
	const sp_value *const *in, size_t, sp_diagnostic *diag)
{
	return prepare_codec(state, settings, in, VMF_ENVELOPE_UNSPECIFIED,
		diag);
}

static sp_status encode_c_prepare(void **state, sp_settings settings,
	const sp_value *const *in, size_t, sp_diagnostic *diag)
{
	return prepare_codec(state, settings, in, VMF_ENVELOPE_C, diag);
}

static sp_status encode_d_prepare(void **state, sp_settings settings,
	const sp_value *const *in, size_t, sp_diagnostic *diag)
{
	return prepare_codec(state, settings, in, VMF_ENVELOPE_D, diag);
}

static vmf_envelope_version encoder_profile(const sp_action *action)
{
	return action->prepare == encode_c_prepare ? VMF_ENVELOPE_C :
		VMF_ENVELOPE_D;
}

sp_status sp_vmf_prepare_encoder(const sp_action *action, void **state,
	sp_settings settings, const sp_value *const *in,
	const sp_vmf_encoder_plan *plan, sp_diagnostic *diag)
{
	return prepare_codec(state, settings, in, encoder_profile(action),
		diag, plan);
}

struct encoder_shape {
	size_t entries;
	size_t groups;
	size_t depth;
	size_t key_bytes;
};

static void count_addresses(const vmf_schema_set *set, vmf_repeat_path path,
	size_t ceiling, encoder_shape *shape)
{
	size_t count = 1;
	for (size_t i = 0; i < path.count; ++i) {
		vmf_scope_info scope = {};
		vmf_schema_scope_info(set, set->messages,
			{VMF_SCOPE_REPEAT, path.parts[i].id}, &scope);
		count = count && scope.maximum > ceiling / count ? ceiling :
			count * scope.maximum;
	}
	shape->entries += count < ceiling - shape->entries ? count :
		ceiling - shape->entries;
	if (path.count > shape->depth)
		shape->depth = path.count;
}

static encoder_shape describe_encoder(const vmf_schema_set *set, size_t limit)
{
	encoder_shape shape = {};
	const auto &message = set->messages[0];
	for (size_t i = 0; i < message.index_count; ++i) {
		const auto &index = message.indexes[i];
		if (!index.indicator)
			count_addresses(set, index.repeat_code, limit, &shape);
		if (index.indicator == VMF_INDICATOR_GPI) {
			vmf_scope_info group = {};
			vmf_scope_ref target = {VMF_SCOPE_GROUP,
				index.target.as.group};
			vmf_schema_scope_info(set, &message, target, &group);
			count_addresses(set, group.ancestry, limit, &shape);
		}
		if (index.group_code.count > shape.groups)
			shape.groups = index.group_code.count;
		if (index.key.size > shape.key_bytes)
			shape.key_bytes = index.key.size;
	}
	for (size_t i = 0; i < message.repeat_count; ++i) {
		vmf_scope_info repeat = {};
		vmf_schema_scope_info(set, &message,
			{VMF_SCOPE_REPEAT, message.repeats[i].id}, &repeat);
		count_addresses(set, repeat.ancestry, limit, &shape);
	}
	return shape;
}

static void *measure_allocation(void *context, size_t size)
{
	auto *bytes = static_cast<size_t *>(context);
	return sp_vmf_arena_charge(size, bytes) ? malloc(size) : nullptr;
}

static void release_measurement(void *, void *memory)
{
	free(memory);
}

static vmf_status measured_packet(void *, size_t, vmf_output *)
{
	return VMF_ABORTED;
}

static bool report_entry_bound(size_t key_bytes, size_t depth, size_t *bytes)
{
	if (key_bytes > (SIZE_MAX - 120) / 6 ||
	    depth > (SIZE_MAX - 120 - key_bytes * 6) / 21)
		return false;
	*bytes = 120 + key_bytes * 6 + depth * 21;
	return true;
}

static sp_status measure_encoder(const vmf_schema_set *set,
	vmf_envelope_version profile, const sp_vmf_encoder_plan *plan,
	size_t *bytes, sp_diagnostic *diag)
{
	packet_header packet = {};
	if (build_header(set, profile, nullptr, &packet, diag) != SP_OK)
		return SP_ERROR;
	/* Measure the fixed result allocations without traversing any body
	 * fields or allocating an output packet.
	 */
	packet.message.has_body = false;
	packet.message.response = {true, {true, 0, 1, 1, 0, 0, 0, {}},
		1, {}, {}, {}};
	vmf_address recipient = {true, {true, 1}, {}};
	auto *fields = profile == VMF_ENVELOPE_C ?
		&packet.header.c.fields : &packet.header.d.fields;
	fields->originator = recipient;
	fields->recipients = &recipient;
	fields->recipient_count = 1;
	vmf_allocator allocator = {measure_allocation, release_measurement,
		bytes};
	auto options = encoder_options(set, profile, plan);
	options.codec.allocator = &allocator;
	options.max_working_bytes = SIZE_MAX;
	vmf_prepared_schema *prepared = nullptr;
	vmf_author_workspace *writer = nullptr;
	vmf_author_result *result = nullptr;
	vmf_status status = vmf_prepared_schema_create(&options.codec,
		&prepared, nullptr);
	if (status == VMF_OK)
		status = vmf_author_workspace_create(prepared, &options,
			&writer, nullptr);
	if (status == VMF_OK)
		status = vmf_author_workspace_encode_to(writer,
			&packet.envelope, nullptr, 0, nullptr, 0,
			measured_packet, nullptr, &result, nullptr);
	vmf_author_result_destroy(result);
	vmf_author_workspace_destroy(writer);
	vmf_prepared_schema_destroy(prepared);
	return status == VMF_ABORTED ? SP_OK :
		sp_fail(diag, "VMF profile %s workspace sizing: %s",
			profile == VMF_ENVELOPE_C ? "C" : "D",
			vmf_status_string(status));
}

sp_status sp_vmf_size_encoder(const sp_action *action,
	const sp_value *literal, sp_settings layout, sp_vmf_encoder_plan *plan,
	sp_diagnostic *diag)
{
	sp_value *temporary = layout.data ?
		load_schema(layout, true, diag) : nullptr;
	if (layout.data && !temporary)
		return SP_ERROR;
	const auto *set = sp_vmf_layout_schema(temporary ? temporary : literal);
	if (!set) {
		sp_value_release(temporary);
		return sp_fail(diag, "could not resolve VMF encoder layout");
	}
	size_t arena = 0;
	sp_status status = measure_encoder(set, encoder_profile(action), plan,
		&arena, diag);
	if (status != SP_OK) {
		sp_value_release(temporary);
		return status;
	}
	auto options = vmf_author_options_for_schemas(set);
	encoder_shape shape = describe_encoder(set, options.max_entries);
	sp_value_release(temporary);

	/* The SDK indexes each address once plus once per containing group.
	 * An index record contains an address pointer, ordinal and group ID.
	 * The result also has a flag array for each kind of assignment.
	 */
	size_t index = (1 + shape.groups) * sizeof(vmf_author_address);
	size_t entry = sizeof(vmf_author_field) > sizeof(vmf_author_control) ?
		sizeof(vmf_author_field) : sizeof(vmf_author_control);
	entry += shape.depth * sizeof(vmf_repeat_occurrence);
	size_t assignments = shape.entries * entry;
	size_t prefix = sizeof(max_align_t);
	size_t flags = shape.entries * sizeof(bool);
	if (shape.entries &&
	    (!sp_vmf_arena_charge(shape.entries * index + prefix, &arena) ||
	     !sp_vmf_arena_charge(flags + prefix, &arena) ||
	     !sp_vmf_arena_charge(flags + prefix, &arena)))
		return sp_fail(diag, "VMF writer memory exceeds limits");
	/* Use the same per-entry bound as encode_report, including escaping. */
	size_t per_entry = 0;
	size_t report = SIZE_MAX;
	if (report_entry_bound(shape.key_bytes, shape.depth, &per_entry) &&
	    shape.entries <= (SIZE_MAX - 2) / per_entry)
		report = 2 + shape.entries * per_entry;
	if (arena > plan->arena_bytes)
		plan->arena_bytes = arena;
	if (assignments > plan->assignment_bytes)
		plan->assignment_bytes = assignments;
	if (report > plan->report_bytes)
		plan->report_bytes = report;
	if (shape.entries > plan->entries)
		plan->entries = shape.entries;
	return SP_OK;
}

static const char *field_type(vmf_field_kind kind)
{
	switch (kind) {
	case VMF_FIELD_BOOL:
		return "bool";
	case VMF_FIELD_UNSIGNED:
	case VMF_FIELD_ENUM:
	case VMF_FIELD_SCALED:
		return "u64";
	case VMF_FIELD_SIGNED:
		return "i64";
	case VMF_FIELD_TEXT:
		return "text";
	case VMF_FIELD_OCTETS:
		return "octets";
	case VMF_FIELD_BITS:
		return "bits";
	}
	return "";
}

struct assignments {
	vmf_author_field *fields;
	vmf_author_control *controls;
	vmf_repeat_occurrence *paths;
	void *block;
	size_t count;
	size_t control_count;
};

static void clear_assignments(assignments *entries)
{
	if (entries->block) {
		sp_deallocate(entries->block);
		return;
	}
	sp_deallocate(entries->paths);
	sp_deallocate(entries->fields);
	sp_deallocate(entries->controls);
}

static void pack_field(vmf_author_field *field, const sp_value *value)
{
	switch (field->kind) {
	case VMF_FIELD_BOOL:
		field->value.boolean = {sp_get_bool(value)};
		break;
	case VMF_FIELD_UNSIGNED:
		field->value.unsigned_integer = {sp_get_u64(value)};
		break;
	case VMF_FIELD_SIGNED:
		field->value.signed_integer = {sp_get_i64(value)};
		break;
	case VMF_FIELD_ENUM:
		field->value.enumeration = {sp_get_u64(value)};
		break;
	case VMF_FIELD_SCALED:
		field->value.scaled = {sp_get_u64(value)};
		break;
	case VMF_FIELD_TEXT: {
		sp_span text = sp_get_span(value);
		field->value.text = {reinterpret_cast<const char *>(text.data),
			text.size, true};
		break;
	}
	case VMF_FIELD_OCTETS: {
		sp_span data = sp_get_span(value);
		field->value.octets = {data.data, data.size, true};
		break;
	}
	case VMF_FIELD_BITS: {
		sp_span data = sp_get_span(value);
		field->value.bits = {data.data, sp_get_bit_count(value), true};
		break;
	}
	}
}

static sp_status bind_field(const sp_value *layout,
	const field_assignment *item, vmf_author_field *field,
	vmf_repeat_occurrence *path, sp_diagnostic *diag, bool defer_occurrence,
	const char *expected)
{
	const vmf_schema_set *set = sp_vmf_layout_schema(layout);
	if (!set)
		return sp_fail(diag, "invalid VMF layout object");
	sp_span name = sp_get_span(item->location.key);
	const char *key = reinterpret_cast<const char *>(name.data);
	const vmf_message_schema *message = set->messages;
	const vmf_index_schema *index = item->location.index;
	vmf_field_kind kind = item->location.kind;
	if (item->location.layout != layout || !index) {
		index = vmf_schema_find_key(message, {key, name.size});
		vmf_index_info info = {};
		if (!index || vmf_schema_index_info(set, message, index, &info)
				!= VMF_OK)
			return sp_fail(diag,
				"VMF field %s is outside the layout", key);
		kind = info.kind;
	}
	const char *type = expected ? expected : sp_value_type(item->value);
	if (type && strcmp(type, field_type(kind)))
		return sp_fail(diag, "VMF field %s expects %s", key,
			field_type(kind));
	size_t depth = sp_get_count(item->location.occurrence);
	*field = {{0, message, index, {}, depth ? path : nullptr, depth},
		kind, {}};
	if (defer_occurrence && !item->location.occurrence &&
		index->repeat_code.count)
		return SP_OK;
	if (depth != index->repeat_code.count)
		return sp_fail(diag,
			"VMF field %s needs %zu occurrence indexes", key,
			index->repeat_code.count);
	for (size_t i = 0; i < depth; ++i)
		path[i] = {index->repeat_code.parts[i].id,
			sp_get_u64(sp_get_item(item->location.occurrence, i))};
	if (item->value)
		pack_field(field, item->value);
	vmf_status result = item->value ?
		vmf_author_validate_field(set, field, nullptr) :
		vmf_author_validate_address(set, &field->address);
	return result == VMF_OK ? SP_OK : sp_fail(diag, "VMF field %s: %s",
		key, vmf_status_string(result));
}

static sp_status bind_control(const sp_value *layout, const vmf_schema_set *set,
	const field_assignment *item, vmf_author_control *control,
	vmf_repeat_occurrence *path, sp_diagnostic *diag)
{
	const auto *document = static_cast<const vmf_schema_json_document *>(
		sp_unsafe_get_backing(layout, "layout"));
	sp_span name = sp_get_span(item->location.key);
	const char *key = reinterpret_cast<const char *>(name.data);
	vmf_scope_ref scope = {};
	vmf_scope_info info = {};
	size_t depth = sp_get_count(item->location.occurrence);
	if (vmf_schema_json_find_scope(document, set->messages,
		    {key, name.size}, &scope) != VMF_OK ||
		vmf_schema_scope_info(set, set->messages, scope, &info)
			!= VMF_OK)
		return sp_fail(diag,
			"VMF control %s is outside the layout", key);
	if (depth != info.ancestry.count)
		return sp_fail(diag,
			"VMF control %s needs %zu occurrence indexes",
			key, info.ancestry.count);
	for (size_t i = 0; i < depth; ++i)
		path[i] = {info.ancestry.parts[i].id,
			sp_get_u64(sp_get_item(item->location.occurrence, i))};
	control->address = {0, set->messages, nullptr, scope,
		depth ? path : nullptr, depth};
	bool presence = !strcmp(sp_value_type(item->value), "bool");
	control->kind = presence ? VMF_ENCODE_REQUEST_PRESENCE :
				   VMF_ENCODE_REQUEST_REPEAT_COUNT;
	if (presence)
		control->as.present = sp_get_bool(item->value);
	else
		control->as.repeat_count = sp_get_u64(item->value);
	vmf_status status = vmf_author_validate_control(set, control);
	return status == VMF_OK ? SP_OK : sp_fail(diag, "VMF control %s: %s",
		key, vmf_status_string(status));
}

static const sp_value *payload_entry(const sp_value *source, size_t index)
{
	const sp_value *entry = sp_get_item(source, index);
	const char *type = sp_value_type(entry);
	if (type && (!strcmp(type, "optional<field>") ||
	             !strcmp(type, "optional<vmf.control>")))
		return sp_get_item(entry, 0);
	return entry;
}

static sp_status assign_payload(const sp_value *layout,
	const sp_value *const sources[3], assignments *entries,
	size_t max_working_bytes, sp_diagnostic *diag, size_t table_class = SIZE_MAX)
{
	bool fixed_tables = table_class != SIZE_MAX;
	const vmf_schema_set *set = sp_vmf_layout_schema(layout);
	if (!set)
		return sp_fail(diag, "invalid VMF layout object");
	size_t count[3] = {};
	size_t paths = 0;
	for (size_t k = 0; k < 3; ++k) {
		for (size_t i = 0; i < sp_get_count(sources[k]); ++i) {
			const sp_value *entry = payload_entry(sources[k], i);
			if (!entry)
				continue;
			auto *item = static_cast<const field_assignment *>(
				sp_unsafe_get_backing(entry,
					k == 2 ? "vmf.control" : "field"));
			if (!item)
				return sp_fail(diag,
					"invalid VMF payload entry");
			size_t depth = sp_get_count(item->location.occurrence);
			if (depth > max_working_bytes / sizeof(*entries->paths) -
					paths)
				return sp_fail(diag,
					"VMF occurrence storage limit");
			paths += depth;
			++count[k];
		}
	}
	if (count[0] > SIZE_MAX - count[1])
		return sp_fail(diag, "VMF payload entry limit");
	size_t fields = count[0] + count[1];
	size_t max_entries = vmf_author_options_for_schemas(set).max_entries;
	if (fields > max_entries || count[2] > max_entries - fields ||
		fields > max_working_bytes / sizeof(*entries->fields) ||
		count[2] > max_working_bytes / sizeof(*entries->controls))
		return sp_fail(diag, "VMF payload entry limit");
	size_t field_bytes = fields * sizeof(*entries->fields);
	size_t control_bytes = count[2] * sizeof(*entries->controls);
	size_t path_bytes = paths * sizeof(*entries->paths);
	if (control_bytes > max_working_bytes - field_bytes ||
		path_bytes > max_working_bytes - field_bytes - control_bytes)
		return sp_fail(diag, "VMF payload entry limit");
	if (fixed_tables && (field_bytes || control_bytes || path_bytes)) {
		const size_t alignment = alignof(max_align_t);
		if (field_bytes > SIZE_MAX - alignment + 1 ||
			control_bytes > SIZE_MAX - alignment + 1)
			return sp_fail(diag, "VMF payload entry limit");
		size_t field_aligned = (field_bytes + alignment - 1) & ~(alignment - 1);
		size_t control_aligned = (control_bytes + alignment - 1) & ~(alignment - 1);
		if (field_aligned > SIZE_MAX - control_aligned ||
			field_aligned + control_aligned > SIZE_MAX - path_bytes)
			return sp_fail(diag, "VMF payload entry limit");
		size_t total = field_aligned + control_aligned + path_bytes;
		entries->block = sp_allocate_class(table_class, total);
		if (!entries->block)
			return sp_fail(diag, "could not allocate VMF payload tables");
		auto *data = static_cast<unsigned char *>(entries->block);
		entries->fields = fields ?
			reinterpret_cast<vmf_author_field *>(data) : nullptr;
		entries->controls = count[2] ?
			reinterpret_cast<vmf_author_control *>(data + field_aligned) :
			nullptr;
		entries->paths = paths ? reinterpret_cast<vmf_repeat_occurrence *>(
			data + field_aligned + control_aligned) : nullptr;
	} else if (fields)
		entries->fields = static_cast<vmf_author_field *>(
			sp_allocate(fields * sizeof(*entries->fields)));
	if (!fixed_tables && count[2])
		entries->controls = static_cast<vmf_author_control *>(
			sp_allocate(count[2] * sizeof(*entries->controls)));
	if (!fixed_tables && paths)
		entries->paths = static_cast<vmf_repeat_occurrence *>(
			sp_allocate(paths * sizeof(*entries->paths)));
	if ((fields && !entries->fields) || (count[2] && !entries->controls) ||
		(paths && !entries->paths))
		return sp_fail(diag, "could not allocate VMF payload");

	size_t offset = 0;
	for (size_t k = 0; k < 3; ++k) {
		for (size_t i = 0; i < sp_get_count(sources[k]); ++i) {
			auto *item = static_cast<const field_assignment *>(
				sp_unsafe_get_backing(
					payload_entry(sources[k], i),
					k == 2 ? "vmf.control" : "field"));
			if (!item)
				continue;
			auto *path = paths ? entries->paths + offset : nullptr;
			auto *control = entries->controls;
			sp_status status = k == 2 ?
				bind_control(layout, set, item,
					control + entries->control_count++,
					path, diag) :
				bind_field(layout, item, entries->fields +
					entries->count++, path, diag);
			if (status != SP_OK)
				return status;
			offset += sp_get_count(item->location.occurrence);
		}
	}
	return SP_OK;
}

struct payload_value {
	const sp_value *layout;
	const sp_value *sources[3];
	assignments entries;
};

const sp_value *sp_vmf_payload_layout(const sp_value *value)
{
	const auto *payload = static_cast<const payload_value *>(
		sp_unsafe_get_backing(value, "payload"));
	return payload ? payload->layout : nullptr;
}

static void payload_destroy(void *object)
{
	auto *payload = static_cast<payload_value *>(object);
	clear_assignments(&payload->entries);
	for (auto *source : payload->sources)
		sp_value_release(source);
	sp_value_release(payload->layout);
	sp_deallocate(payload);
}

static sp_value *make_payload(const sp_value *layout,
	const sp_value *const sources[3], size_t max_working_bytes,
	sp_diagnostic *diag, bool fixed_class = false)
{
	auto *payload = static_cast<payload_value *>(
		fixed_class ? sp_allocate_class(0, sizeof(payload_value)) :
		sp_allocate(sizeof(payload_value)));
	if (!payload)
		return nullptr;
	memset(payload, 0, sizeof(*payload));
	payload->layout = sp_internal_value_retain(layout);
	for (size_t i = 0; i < SP_COUNT(payload->sources); ++i)
		payload->sources[i] = sp_internal_value_retain(sources[i]);
	if (layout && assign_payload(layout, sources, &payload->entries,
			max_working_bytes, diag, fixed_class ? 3 : SIZE_MAX) != SP_OK) {
		payload_destroy(payload);
		return nullptr;
	}
	sp_value *value = fixed_class ?
		make_reference_class(&payload_type, payload, payload_destroy, 1, 2) :
		make_reference(&payload_type, payload, payload_destroy);
	return value;
}

static sp_status assemble(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	return sp_emit_owned(emit, context, 0, make_payload(in[0], in + 1,
		*static_cast<const size_t *>(state), diag, true));
}

static bool field_collection(const char *type, size_t *length)
{
	char element[SP_TYPE_MAX_BYTES + 1];
	return sp_list_type(type, element, sizeof(element), length) &&
	       !strcmp(element, "field");
}

static size_t message_entry_limit(size_t bytes)
{
	constexpr size_t smallest = sizeof(vmf_author_field) <
					    sizeof(vmf_author_control) ?
					    sizeof(vmf_author_field) :
					    sizeof(vmf_author_control);
	return bytes / smallest;
}

static bool count_mappings(const sp_value *const *in, size_t count,
	size_t limit, size_t *fields, size_t *controls)
{
	for (size_t i = 1; i < count; ++i) {
		const sp_value *item = in[i];
		if (!item)
			continue;
		const char *type = sp_value_type(item);
		size_t entries = 1;
		bool control = !strcmp(type, "vmf.control");
		if (!control && strcmp(type, "field")) {
			if (!field_collection(type, &entries))
				return false;
			entries = sp_get_count(item);
		}
		if (entries > limit - *fields - *controls)
			return false;
		if (control)
			++*controls;
		else
			*fields += entries;
	}
	return true;
}

static void flatten_mappings(const sp_value *const *in, size_t count,
	const sp_value **items, size_t fields)
{
	size_t field = 0;
	size_t control = fields;
	for (size_t i = 1; i < count; ++i) {
		const sp_value *item = in[i];
		const char *type = sp_value_type(item);
		if (!type)
			continue;
		if (!strcmp(type, "field"))
			items[field++] = item;
		else if (!strcmp(type, "vmf.control"))
			items[control++] = item;
		else
			for (size_t j = 0; j < sp_get_count(item); ++j)
				items[field++] = sp_get_item(item, j);
	}
}

enum { MESSAGE_MAPPING_CLASS = 5 };

static sp_status assemble_message(void *state, uint64_t,
	const sp_value *const *in, size_t count, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	const vmf_schema_set *set = sp_vmf_layout_schema(in[0]);
	if (!set)
		return sp_fail(diag, "invalid VMF message layout");
	const size_t working = *static_cast<const size_t *>(state);
	size_t limit = message_entry_limit(working);
	size_t max_entries = vmf_author_options_for_schemas(set).max_entries;
	if (limit > max_entries)
		limit = max_entries;
	size_t fields = 0, controls = 0;
	if (!count_mappings(in, count, limit, &fields, &controls))
		return sp_fail(diag, "VMF message mapping exceeds entry limits");
	const sp_value *sources[3] = {};
	if (!fields && !controls)
		return sp_emit_owned(emit, context, 0,
			make_payload(in[0], sources, working, diag, true));

	auto **items = static_cast<const sp_value **>(sp_allocate_class(
		MESSAGE_MAPPING_CLASS, (fields + controls) * sizeof(sp_value *)));
	if (!items)
		return sp_fail(diag, "could not allocate VMF message mapping table");
	flatten_mappings(in, count, items, fields);
	if (fields)
		sources[0] = sp_internal_make_sequence_class("field[]", items,
			fields, MESSAGE_MAPPING_CLASS);
	if (controls)
		sources[2] = sp_internal_make_sequence_class("vmf.control[]",
			items + fields, controls, MESSAGE_MAPPING_CLASS);
	sp_deallocate(items);
	bool ready = (!fields || sources[0]) && (!controls || sources[2]);
	sp_value *result = ready ?
		make_payload(in[0], sources, working, diag, true) : nullptr;
	sp_value_release(sources[0]);
	sp_value_release(sources[2]);
	if (!ready)
		return sp_fail(diag, "could not retain VMF message mappings");
	return sp_emit_owned(emit, context, 0, result);
}

static sp_status rebind_payload(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	auto *payload = static_cast<const payload_value *>(
		sp_unsafe_get_backing(in[1], "payload"));
	return payload ? sp_emit_owned(emit, context, 0,
				 make_payload(in[0], payload->sources,
					 *static_cast<const size_t *>(state), diag, true)) :
			 sp_fail(diag, "invalid VMF payload");
}

static sp_value *decode_child(const sp_literal_reader *reader,
	const char *type, yyjson_val *value, sp_diagnostic *diag)
{
	if (!type || !value || !reader || !reader->decode)
		return nullptr;
	size_t size = 0;
	char *json = yyjson_val_write(value, 0, &size);
	if (!json)
		return nullptr;
	sp_value *decoded =
		reader->decode(reader->context, type, {json, size}, diag);
	free(json);
	return decoded;
}

static sp_value *parse_field_literal(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(json);
	yyjson_val *root = yyjson_doc_get_root(doc);
	/* Earlier payload literals used individually typed field entries. */
	const char *type = sp_string(yyjson_obj_get(root, "type"));
	if (yyjson_obj_size(root) == 2 && type && !strcmp(type, "field"))
		root = yyjson_obj_get(root, "value");
	field_location location = {};
	sp_value *field = nullptr;
	if (load_location(root, &location, diag) == SP_OK) {
		const char *kind = sp_string(yyjson_obj_get(root, "type"));
		sp_value *input = decode_child(
			reader, kind, yyjson_obj_get(root, "value"), diag);
		if (input)
			field = make_assignment(&location, input);
		sp_value_release(input);
	}
	clear_location(&location);
	yyjson_doc_free(doc);
	return field;
}

static sp_value *parse_payload_literal(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(json);
	yyjson_val *array = yyjson_obj_get(yyjson_doc_get_root(doc), "fields");
	char type[SP_TYPE_MAX_BYTES + 1];
	sp_value *fields = yyjson_is_arr(array) &&
		sp_list_name(type, "field", yyjson_arr_size(array)) ?
		decode_child(reader, type, array, diag) : nullptr;
	const sp_value *sources[3] = {fields, nullptr, nullptr};
	sp_value *payload =
		fields ? make_payload(nullptr, sources, 0, diag) : nullptr;
	sp_value_release(fields);
	yyjson_doc_free(doc);
	return payload;
}

static bool add_literal_allocation(size_t size, size_t *total)
{
	size_t required = 0;
	if (!sp_memory_required(size, 1, &required) || required > SIZE_MAX - *total)
		return false;
	*total += required;
	return true;
}

bool sp_vmf_literal_memory_required(const sp_value *value, size_t *total)
{
	if (!value || !total)
		return false;
	const char *type = sp_value_type(value);
	size_t object_size = 0;
	if (!strcmp(type, "field"))
		object_size = sizeof(field_assignment);
	else if (!strcmp(type, "payload"))
		object_size = sizeof(payload_value);
	else
		return false;
	size_t backing = 0;
	size_t event = sp_backed_object_allocation_size(reference_memory.size);
	if (!event || !add_literal_allocation(object_size, total) ||
		!sp_backing_memory_required(1, &backing) || backing > SIZE_MAX - *total)
		return false;
	*total += backing;
	if (!add_literal_allocation(event, total))
		return false;
	if (!strcmp(type, "field")) {
		const auto *item = static_cast<const field_assignment *>(
			sp_unsafe_get_backing(value, type));
		return item && sp_literal_memory_required(item->location.key, total) &&
			(!item->location.occurrence ||
				sp_literal_memory_required(item->location.occurrence, total)) &&
			(!item->location.layout ||
				sp_literal_memory_required(item->location.layout, total)) &&
			sp_literal_memory_required(item->value, total);
	}
	const auto *payload = static_cast<const payload_value *>(
		sp_unsafe_get_backing(value, type));
	if (!payload || payload->layout || payload->entries.count ||
		payload->entries.control_count || payload->entries.block ||
		payload->entries.fields || payload->entries.controls ||
		payload->entries.paths)
		return false;
	for (const auto *source : payload->sources)
		if (source && !sp_literal_memory_required(source, total))
			return false;
	return true;
}

sp_value *sp_vmf_literal_copy_to_current_pool(const sp_value *value)
{
	if (!value)
		return nullptr;
	const char *type = sp_value_type(value);
	if (!strcmp(type, "field")) {
		const auto *item = static_cast<const field_assignment *>(
			sp_unsafe_get_backing(value, type));
		if (!item)
			return nullptr;
		field_location location = item->location;
		location.key = sp_literal_copy_to_current_pool(item->location.key);
		location.occurrence = item->location.occurrence ?
			sp_literal_copy_to_current_pool(item->location.occurrence) : nullptr;
		location.layout = item->location.layout ?
			sp_literal_copy_to_current_pool(item->location.layout) : nullptr;
		sp_value *member = sp_literal_copy_to_current_pool(item->value);
		bool valid = location.key && member &&
			(!item->location.occurrence || location.occurrence) &&
			(!item->location.layout || location.layout);
		sp_value *copy = valid ? make_assignment(&location, member) : nullptr;
		sp_value_release(member);
		clear_location(&location);
		return copy;
	}
	if (strcmp(type, "payload"))
		return nullptr;
	const auto *payload = static_cast<const payload_value *>(
		sp_unsafe_get_backing(value, type));
	if (!payload || payload->layout || payload->entries.count ||
		payload->entries.control_count || payload->entries.block ||
		payload->entries.fields || payload->entries.controls ||
		payload->entries.paths)
		return nullptr;
	const sp_value *sources[3] = {};
	bool valid = true;
	for (size_t i = 0; i < SP_COUNT(sources); ++i) {
		if (payload->sources[i]) {
			sources[i] = sp_literal_copy_to_current_pool(payload->sources[i]);
			valid = valid && sources[i];
		}
	}
	sp_diagnostic diag = {};
	sp_value *copy = valid ? make_payload(nullptr, sources, 0, &diag) : nullptr;
	for (const auto *source : sources)
		sp_value_release(source);
	return copy;
}

static sp_status encode_error(sp_diagnostic *diag, vmf_status status,
	const vmf_author_error *error)
{
	char occurrence[96] = {};
	size_t used = 0;
	for (size_t i = 0; i < error->path_count &&
			i < SP_COUNT(error->path) && used < sizeof(occurrence);
			++i)
		used += snprintf(occurrence + used, sizeof(occurrence) - used,
			"%s%llu", i ? "," : "",
			(unsigned long long)error->path[i].occurrence);
	vmf_string key = error->index ? error->index->key : vmf_string{};
	return sp_fail(diag, "VMF encode %s%s%.*s%s%s%s (bit %llu)",
		vmf_status_string(status), key.size ? " at " : "",
		static_cast<int>(key.size), key.data ? key.data : "",
		error->path_count ? "[" : "", occurrence,
		error->path_count ? "]" : "",
		(unsigned long long)error->codec.offset);
}

static sp_status encode_report(const assignments *entries,
	const vmf_author_result *result, bool strict, size_t max_json_bytes,
	sp_emit emit,
	void *context, sp_diagnostic *diag)
{
	yyjson_mut_doc *report = sp_json_builder_begin(max_json_bytes, 5);
	yyjson_mut_val *unused = report ? yyjson_mut_arr(report) : nullptr;
	if (!unused) {
		yyjson_mut_doc_free(report);
		return sp_fail(diag, "could not report VMF entries");
	}
	yyjson_mut_doc_set_root(report, unused);
	size_t bytes = 2;
	for (size_t kind = 0; kind < 2; ++kind) {
		size_t count = kind ? entries->control_count : entries->count;
		for (size_t i = 0; i < count; ++i) {
			if (kind ? vmf_author_result_control_active(result, i) :
				   vmf_author_result_field_active(result, i))
				continue;
			const vmf_author_address &address = kind ?
				entries->controls[i].address :
				entries->fields[i].address;
			vmf_string key = address.index ?
				address.index->key : vmf_string{};
			if (strict) {
				yyjson_mut_doc_free(report);
				return sp_fail(diag,
					"unused VMF %s entry %zu %.*s",
					kind ? "control" : "field", i,
					static_cast<int>(key.size),
					key.data ? key.data : "");
			}
			size_t needed = 0;
			if (!report_entry_bound(key.size, address.path_count,
						&needed)) {
				yyjson_mut_doc_free(report);
				return sp_fail(diag, "VMF encode report exceeds limit");
			}
			if (bytes > max_json_bytes || needed > max_json_bytes - bytes) {
				yyjson_mut_doc_free(report);
				return sp_fail(diag,
					"VMF encode report exceeds limit");
			}
			bytes += needed;
			auto *entry = yyjson_mut_obj(report);
			auto *path = yyjson_mut_obj_add_arr(report, entry,
				"occurrence");
			bool ok = path && yyjson_mut_obj_add_uint(report, entry,
				"entry", i);
			if (kind)
				ok = ok && yyjson_mut_obj_add_uint(
					report, entry, "scope",
					address.scope.id);
			else
				ok = ok && yyjson_mut_obj_add_val(
					report, entry, "key",
					yyjson_mut_strn(report,
						key.data, key.size));
			for (size_t j = 0; ok && j < address.path_count; ++j)
				ok = yyjson_mut_arr_add_uint(report, path,
					address.path[j].occurrence);
			if (!ok || !yyjson_mut_arr_append(unused, entry)) {
				yyjson_mut_doc_free(report);
				return sp_fail(diag,
					"could not report VMF entries");
			}
		}
	}
	return sp_vmf_emit_json_class(report, max_json_bytes, 1, 6, 2, 1,
		emit, context, diag);
}

struct packet_destination {
	sp_buffer_builder *builder;
	sp_value *value;
	sp_diagnostic *diag;
	sp_status status;
};

static vmf_status reserve_packet(void *user, size_t size, vmf_output *out)
{
	auto *target = static_cast<packet_destination *>(user);
	uint8_t *bytes = nullptr;
	if (sp_output_is_buffered(0)) {
		target->status = sp_buffer_begin("octets", 0, &target->builder,
			target->diag);
		if (target->status == SP_IDLE)
			target->status = sp_fail(target->diag,
				"shared byte buffer is busy");
		if (target->status == SP_OK)
			target->status = sp_buffer_reserve(target->builder,
				size, &bytes, target->diag);
	} else {
		void *data = nullptr;
		target->value = sp_internal_octets_buffer_class(size, 0, &data);
		bytes = static_cast<uint8_t *>(data);
		if (!target->value)
			target->status = sp_fail(target->diag,
				"could not reserve VMF output bytes");
	}
	if (target->status != SP_OK)
		return VMF_BUFFER_TOO_SMALL;
	*out = {bytes, size, 0};
	return VMF_OK;
}

static sp_status finish_packet(packet_destination *target, size_t size)
{
	if (!target->builder)
		return sp_internal_octets_buffer_finish(target->value, size) ?
			SP_OK : sp_fail(target->diag, "invalid output size");
	if (sp_buffer_commit(target->builder, size, target->diag) != SP_OK ||
		sp_buffer_finish(target->builder, &target->value,
			target->diag) != SP_OK)
		return SP_ERROR;
	target->builder = nullptr;
	return SP_OK;
}

static sp_status encode(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *codec = static_cast<codec_state *>(state);
	auto profile = codec->profile;
	const auto *payload = static_cast<const payload_value *>(
		sp_unsafe_get_backing(in[1], "payload"));
	const sp_value *layout = in[0];
	if (!layout) {
		if (!in[1])
			return sp_fail(diag,
				"VMF encoding needs a layout or payload");
		layout = payload ? payload->layout : nullptr;
		if (!layout)
			return sp_fail(diag, "VMF payload needs a bound layout");
	}
	if (bind_codec(codec, layout, true, diag) != SP_OK)
		return SP_ERROR;
	const vmf_schema_set *set = sp_vmf_layout_schema(layout);
	packet_header packet = {};
	if (build_header(set, profile, in[2], &packet, diag) != SP_OK)
		return SP_ERROR;
	if (packet.message.has_body && !payload)
		return sp_fail(diag, "VMF message body needs a payload");
	if (!packet.message.has_body && payload)
		return sp_fail(diag, "VMF response cannot carry a payload");
	assignments rebound = {};
	const assignments *entries = payload ? &payload->entries : &rebound;
	sp_status status = SP_OK;
	if (payload && payload->layout && payload->layout != layout)
		return sp_fail(diag,
			"VMF payload needs explicit layout rebinding");
	if (payload && !payload->layout) {
		status = assign_payload(layout, payload->sources, &rebound,
			codec->plan.arena_bytes ? codec->plan.assignment_bytes :
			codec->max_working_bytes, diag, 4);
		entries = &rebound;
	}
	vmf_author_result *result = nullptr;
	packet_destination target = {nullptr, nullptr, diag, SP_OK};
	size_t limit = codec->plan.entries;
	if (status == SP_OK && codec->plan.arena_bytes &&
	    (entries->count > limit ||
	     entries->control_count > limit - entries->count))
		status = sp_fail(diag, "too many assignments for VMF layout");
	if (status == SP_OK) {
		vmf_author_error failure = {};
		vmf_status code = vmf_author_workspace_encode_to(codec->writer,
			&packet.envelope, entries->fields, entries->count,
			entries->controls, entries->control_count,
			reserve_packet, &target, &result, &failure);
		status = target.status;
		if (status == SP_OK && code == VMF_OUT_OF_MEMORY)
			status = sp_fail(diag, "VMF codec storage exceeds the "
				"max_working_bytes limit");
		else if (status == SP_OK && code != VMF_OK)
			status = encode_error(diag, code, &failure);
	}
	if (status == SP_OK)
		status = finish_packet(&target, vmf_author_result_size(result));
	if (status == SP_OK)
		status = encode_report(entries, result, codec->strict,
			codec->max_json_bytes, emit, context, diag);
	if (status == SP_OK)
		status = emit(context, 0, target.value);
	sp_buffer_abort(target.builder);
	sp_value_release(target.value);
	vmf_author_result_destroy(result);
	clear_assignments(&rebound);
	return status;
}

static yyjson_mut_val *field_json(
	yyjson_mut_doc *doc, const vmf_event *event)
{
	const vmf_field *value = &event->as.field.value;
	switch (event->field_kind) {
	case VMF_FIELD_BOOL:
		return yyjson_mut_bool(doc, value->boolean.value);
	case VMF_FIELD_UNSIGNED:
		return yyjson_mut_uint(doc, value->unsigned_integer.value);
	case VMF_FIELD_SIGNED:
		return yyjson_mut_sint(doc, value->signed_integer.value);
	case VMF_FIELD_ENUM:
		return yyjson_mut_uint(doc, value->enumeration.code);
	case VMF_FIELD_SCALED:
		return yyjson_mut_uint(doc, value->scaled.code);
	case VMF_FIELD_TEXT:
		return yyjson_mut_strn(doc,
			value->text.data ? value->text.data : "",
			value->text.size);
	case VMF_FIELD_OCTETS:
		return sp_vmf_hex(doc, value->octets.data, value->octets.size);
	case VMF_FIELD_BITS: {
		auto *bits = yyjson_mut_obj(doc);
		size_t count = value->bits.bit_count;
		bool ok = yyjson_mut_obj_add_val(doc, bits, "hex", sp_vmf_hex(doc,
			value->bits.data, count / 8 + (count % 8 != 0))) &&
			yyjson_mut_obj_add_uint(doc, bits, "count", count);
		return ok ? bits : nullptr;
	}
	}
	return nullptr;
}

static bool add_field(yyjson_mut_doc *doc, yyjson_mut_val *fields,
	const vmf_decoded_event *field)
{
	auto *entry = yyjson_mut_obj(doc);
	auto *path = yyjson_mut_obj_add_arr(doc, entry, "occurrence");
	if (!path)
		return false;
	for (size_t i = 0; i < field->path_count; ++i)
		if (!yyjson_mut_arr_add_uint(doc, path,
				field->path[i].occurrence))
			return false;
	auto *value = field_json(doc, &field->event);
	auto key = field->key;
	return value && yyjson_mut_obj_add_val(doc, entry, "key",
			yyjson_mut_strn(doc, key.data ? key.data : "",
				key.size)) &&
	       yyjson_mut_obj_add_str(doc, entry, "type",
		       field_type(field->event.field_kind)) &&
	       yyjson_mut_obj_add_val(doc, entry, "value", value) &&
	       yyjson_mut_arr_append(fields, entry);
}

static bool add_identity(yyjson_mut_doc *doc, yyjson_mut_val *root,
	const vmf_message_id *key)
{
	auto *id = yyjson_mut_obj_add_obj(doc, root, "identity");
	return id &&
	       yyjson_mut_obj_add_uint(doc, id, "area", key->functional_area) &&
	       yyjson_mut_obj_add_uint(doc, id, "number",
		       key->message_number) &&
	       yyjson_mut_obj_add_uint(doc, id, "umf",
		       key->user_message_format) &&
	       (!key->subtype.present || yyjson_mut_obj_add_uint(doc, id,
		       "subtype", key->subtype.value)) &&
	       (!key->standard_version.present || yyjson_mut_obj_add_uint(doc,
		       id, "version", key->standard_version.value));
}

static size_t report_field_bound(const vmf_decoded_event *entry)
{
	const vmf_field *field = &entry->event.as.field.value;
	size_t size = 120 + entry->key.size * 6 + entry->path_count * 21;
	switch (entry->event.field_kind) {
	case VMF_FIELD_TEXT:
		return size + field->text.size * 6;
	case VMF_FIELD_OCTETS:
		return size + field->octets.size * 2;
	case VMF_FIELD_BITS:
		return size + field->bits.bit_count / 4 + 2;
	default:
		return size;
	}
}

static sp_status legacy_report(const vmf_decoded_pdu *decoded, size_t max_bytes,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	size_t count = 0;
	const vmf_decoded_event *events =
		vmf_decoded_pdu_events(decoded, &count);
	const vmf_message_id *identity = nullptr;
	size_t bytes = 200;
	for (size_t i = 0; i < count; ++i) {
		const auto *entry = &events[i];
		if (entry->event.kind == VMF_EVENT_MESSAGE_BEGIN) {
			if (identity)
				return sp_fail(diag,
					"Decode VMF expects one body");
			identity = &entry->event.as.message.id;
		}
		if (entry->event.kind == VMF_EVENT_FIELD) {
			size_t bound = report_field_bound(entry);
			if (bytes > max_bytes || bound > max_bytes - bytes)
				return sp_fail(diag,
					"VMF decode report exceeds limit");
			bytes += bound;
		}
	}
	if (!identity)
		return sp_fail(diag, "Decode VMF expects a body");
	yyjson_mut_doc *doc = sp_json_builder_begin(max_bytes, 3);
	if (!doc)
		return sp_fail(diag, "could not allocate VMF decode report");
	auto *root = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, root);
	auto *fields = yyjson_mut_obj_add_arr(doc, root, "fields");
	bool ok = fields && add_identity(doc, root, identity);
	for (size_t i = 0; ok && i < count; ++i)
		if (events[i].event.kind == VMF_EVENT_FIELD)
			ok = add_field(doc, fields, &events[i]);
	if (ok)
		return sp_vmf_emit_json_class(doc, max_bytes, 0, 5, 0, 1,
			emit, context, diag);
	yyjson_mut_doc_free(doc);
	return sp_fail(diag, "could not build VMF decode report");
}

static sp_status decode(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *codec = static_cast<codec_state *>(state);
	if (bind_codec(codec, in[0], false, diag) != SP_OK)
		return SP_ERROR;
	sp_span bytes = sp_get_span(in[1]);
	vmf_decoded_pdu *decoded = nullptr;
	vmf_decode_error error = {};
	vmf_status code = sp_vmf_decode_packet(codec->reader, bytes,
		codec->max_working_bytes, false, &decoded, &error);
	if (code != VMF_OK)
		return sp_fail(diag, "VMF decode %s at byte %zu (bit %llu)",
			error.trailing_input ? "trailing input" :
					      vmf_status_string(code),
			error.consumed, (unsigned long long)error.codec.offset);
	sp_status status = legacy_report(
		decoded, codec->max_json_bytes, emit, context, diag);
	sp_vmf_drop_decoded(decoded);
	return status;
}

static const sp_setting layout_settings[] = {{"message_number", "text", 1},
	{"message_standard", "text", 1}, {"elements", "json", 1},
	{"subtype", "u64", 0}};
static const sp_setting legacy_field_settings[] = {
	{"key", "text", 1}, {"type", "text", 1}, {"occurrence", "u64[]", 0}};
static const sp_setting field_settings[] = {
	{"key", "text", 1}, {"occurrence", "u64[]", 0}};
static const sp_setting decode_settings[] = {
	{"profile", "text", 1}, {"max_json_bytes", "u64", 1},
	{"max_working_bytes", "u64", 1}};
static const sp_port layout[] = {{"layout", "layout", 0}};
static const sp_port field[] = {{"field", "field", SP_OPTIONAL}};
static const sp_port payload[] = {{"payload", "payload", 0}};
static const sp_port encoded[] = {{"data", "octets", 0}, {"report", "json", 0}};
static const sp_port json[] = {{"value", "json", 0}};
static const sp_port generic_value[] = {{"value", "$type", SP_OPTIONAL}};
static const sp_port bool_value[] = {{"value", "bool", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL},
	{"layout", "layout", SP_OPTIONAL}};
static const sp_port bool_batch[] = {{"values", "bool[]", 0},
	{"occurrences", "u64[][]", 0}};
static const sp_port u64_value[] = {{"value", "u64", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL},
	{"layout", "layout", SP_OPTIONAL}};
static const sp_port u64_batch[] = {{"values", "u64[]", 0},
	{"occurrences", "u64[][]", 0}};
static const sp_port i64_value[] = {{"value", "i64", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL},
	{"layout", "layout", SP_OPTIONAL}};
static const sp_port i64_batch[] = {{"values", "i64[]", 0},
	{"occurrences", "u64[][]", 0}};
static const sp_port text_value[] = {{"value", "text", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL},
	{"layout", "layout", SP_OPTIONAL}};
static const sp_port text_batch[] = {{"values", "text[]", 0},
	{"occurrences", "u64[][]", 0}};
static const sp_port bits_value[] = {{"value", "bits", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL},
	{"layout", "layout", SP_OPTIONAL}};
static const sp_port bits_batch[] = {{"values", "bits[]", 0},
	{"occurrences", "u64[][]", 0}};
static const sp_port octets_value[] = {{"value", "octets", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL},
	{"layout", "layout", SP_OPTIONAL}};
static const sp_port octets_batch[] = {{"values", "octets[]", 0},
	{"occurrences", "u64[][]", 0}};
static const sp_port assembly[] = {
	{"layout", "layout", 0}, {"fields", "optional<field>[]", SP_OPTIONAL},
	{"field_array", "field[]", SP_OPTIONAL},
	{"controls", "optional<vmf.control>[]", SP_OPTIONAL}};
static const sp_port encode_in[] = {
	{"layout", "layout", SP_OPTIONAL}, {"payload", "payload", SP_OPTIONAL},
	{"header", "vmf.header", SP_OPTIONAL}};
static const sp_port rebind_in[] = {
	{"layout", "layout", 0}, {"payload", "payload", 0}};
static const sp_port decode_in[] = {
	{"layout", "layout", 0}, {"data", "octets", 0}};
static const sp_port batch_out[] = {{"fields", "field[]", 0}};
static const sp_port controls_out[] = {{"control", "vmf.control", SP_OPTIONAL}};
static const sp_port group_presence[] = {{"value", "bool", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL}};
static const sp_port repeat_count[] = {{"value", "u64", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL}};
static const sp_setting batch_settings[] = {{"key", "text", 1},
	{"max_items", "u64", 1}};
static const sp_setting encode_settings[] = {{"unused_fields", "text", 0},
	{"max_encoded_bytes", "u64", 0}, {"max_json_bytes", "u64", 1},
	{"max_working_bytes", "u64", 1}};
static const sp_setting payload_settings[] = {{"max_working_bytes", "u64", 1}};
static const sp_setting message_settings[] = {
	{"message_number", "text", 1}, {"message_standard", "text", 1},
	{"elements", "json", 1}, {"subtype", "u64", 0},
	{"max_working_bytes", "u64", 1}};
static const sp_port message_mapping[] = {
	{"layout", "layout", 0}, {"mapping", "any", SP_OPTIONAL | SP_INDEXED}};

static sp_status unlowered_message(void *, uint64_t,
	const sp_value *const *, size_t, sp_emit, void *, sp_diagnostic *diag)
{
	return sp_fail(diag, "VMF Message requires project compilation");
}

static const sp_action message_action = {
	"vmf.message", "VMF Message", nullptr, 0, payload, 1, message_settings,
	SP_COUNT(message_settings), 0, nullptr, nullptr, unlowered_message,
	nullptr};
static const sp_action message_assembly_action = {
	"vmf.message-assembly", "VMF Message Assembly", message_mapping,
	SP_COUNT(message_mapping), payload, 1, payload_settings,
	SP_COUNT(payload_settings), 0, payload_prepare, nullptr, assemble_message,
	sp_deallocate};

static const sp_action actions[] = {
	{"vmf.layout", "VMF Layout", nullptr, 0, layout, 1, layout_settings,
		SP_COUNT(layout_settings), SP_STARTUP, layout_prepare, nullptr,
		layout_value, layout_destroy},
	{"vmf.field", "VMF Field", generic_value, 1, field, 1,
		legacy_field_settings, SP_COUNT(legacy_field_settings), 0,
		field_prepare, nullptr, field_value, field_destroy},
	{"vmf.field.bool", "Boolean Field", bool_value,
		SP_COUNT(bool_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_bool, nullptr,
		field_value, field_destroy},
	{"vmf.fields.bool", "Boolean Field Batch", bool_batch, 2, batch_out, 1,
		batch_settings, SP_COUNT(batch_settings), 0, field_batch_prepare,
		nullptr, field_batch, field_destroy},
	{"vmf.field.u64", "Unsigned Integer Field", u64_value,
		SP_COUNT(u64_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_u64, nullptr,
		field_value, field_destroy},
	{"vmf.fields.u64", "Unsigned Integer Field Batch", u64_batch,
		2, batch_out, 1, batch_settings, SP_COUNT(batch_settings), 0,
		field_batch_prepare, nullptr, field_batch, field_destroy},
	{"vmf.field.i64", "Signed Integer Field", i64_value,
		SP_COUNT(i64_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_i64, nullptr,
		field_value, field_destroy},
	{"vmf.fields.i64", "Signed Integer Field Batch", i64_batch,
		2, batch_out, 1, batch_settings, SP_COUNT(batch_settings), 0,
		field_batch_prepare, nullptr, field_batch, field_destroy},
	{"vmf.field.text", "Text Field", text_value,
		SP_COUNT(text_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_text, nullptr,
		field_value, field_destroy},
	{"vmf.fields.text", "Text Field Batch", text_batch, 2, batch_out, 1,
		batch_settings, SP_COUNT(batch_settings), 0, field_batch_prepare,
		nullptr, field_batch, field_destroy},
	{"vmf.field.bits", "Bit Field", bits_value,
		SP_COUNT(bits_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_bits, nullptr,
		field_value, field_destroy},
	{"vmf.fields.bits", "Bit Field Batch", bits_batch, 2, batch_out, 1,
		batch_settings, SP_COUNT(batch_settings), 0, field_batch_prepare,
		nullptr, field_batch, field_destroy},
	{"vmf.field.octets", "Octet Field", octets_value,
		SP_COUNT(octets_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_octets, nullptr,
		field_value, field_destroy},
	{"vmf.fields.octets", "Octet Field Batch", octets_batch,
		2, batch_out, 1, batch_settings, SP_COUNT(batch_settings), 0,
		field_batch_prepare, nullptr, field_batch, field_destroy},
	{"vmf.group-presence", "VMF Group Presence", group_presence, 2,
		controls_out, 1, field_settings, SP_COUNT(field_settings), 0,
		field_prepare, nullptr, control_value, field_destroy},
	{"vmf.repeat-count", "VMF Recurrence Count", repeat_count, 2,
		controls_out, 1, field_settings, SP_COUNT(field_settings), 0,
		field_prepare, nullptr, control_value, field_destroy},
	{"vmf.payload", "Assemble VMF payload", assembly, SP_COUNT(assembly),
		payload, 1, payload_settings, 1, 0, payload_prepare, nullptr, assemble,
		sp_deallocate},
	{"vmf.rebind", "Rebind VMF Payload", rebind_in, 2, payload, 1,
		payload_settings, 1, 0, payload_prepare, nullptr, rebind_payload,
		sp_deallocate},
	{"vmf.encode-c", "Encode VMF C", encode_in, SP_COUNT(encode_in),
		encoded, SP_COUNT(encoded), encode_settings, SP_COUNT(encode_settings), 0,
		encode_c_prepare, nullptr, encode, destroy_codec},
	{"vmf.encode-d", "Encode VMF D", encode_in, SP_COUNT(encode_in),
		encoded, SP_COUNT(encoded), encode_settings, SP_COUNT(encode_settings), 0,
		encode_d_prepare, nullptr, encode, destroy_codec},
	{"vmf.decode", "Decode VMF", decode_in, 2, json, 1, decode_settings,
		SP_COUNT(decode_settings), 0, decode_prepare, nullptr, decode,
		destroy_codec}};

bool sp_vmf_field_batch(const sp_action *action)
{
	return action->invoke == field_batch;
}

bool sp_vmf_subcard_action(const sp_action *action)
{
	return action && (action->invoke == control_value ||
		sp_vmf_field_batch(action) ||
		(action->invoke == field_value && action->input_count == 3));
}

bool sp_vmf_internal_action(const sp_action *action)
{
	return action == &message_assembly_action;
}

bool sp_vmf_is_encoder(const sp_action *action)
{
	return action && action->invoke == encode;
}

bool sp_vmf_payload_takes_layout(const sp_action *action)
{
	return action && (action->invoke == assemble ||
		action->invoke == assemble_message || action->invoke == rebind_payload);
}

static bool subcard_path(vmf_repeat_path ancestry, const sp_value *input,
	yyjson_val *literal, vmf_repeat_occurrence *path)
{
	if (ancestry.count > VMF_AUTHOR_ERROR_PATH_CAPACITY)
		return false;
	if (input) {
		if (sp_get_count(input) != ancestry.count)
			return false;
	} else if (literal) {
		if (!yyjson_is_arr(literal) ||
			yyjson_arr_size(literal) != ancestry.count)
			return false;
	} else if (ancestry.count) {
		return false;
	}
	for (size_t i = 0; i < ancestry.count; ++i) {
		const sp_value *value = input ? sp_get_item(input, i) : nullptr;
		yyjson_val *item = literal ? yyjson_arr_get(literal, i) : nullptr;
		if (input ? !value : !yyjson_is_uint(item))
			return false;
		path[i] = {ancestry.parts[i].id,
			input ? sp_get_u64(value) : yyjson_get_uint(item)};
	}
	return true;
}

static sp_status validate_batch_target(const sp_action *action,
	const vmf_schema_set *set, const char *key, yyjson_val *settings,
	const sp_value *const *in, sp_diagnostic *diag)
{
	const vmf_message_schema *message = set->messages;
	const vmf_index_schema *index = vmf_schema_find_key(message,
		{key, strlen(key)});
	vmf_index_info info = {};
	if (!index || vmf_schema_index_info(set, message, index, &info) != VMF_OK)
		return sp_fail(diag, "VMF field %s is outside the layout", key);
	char type[SP_TYPE_MAX_BYTES + 1];
	size_t length = 0;
	if (!sp_list_type(action->inputs[0].type, type, sizeof(type), &length) ||
		strcmp(type, field_type(info.kind)))
		return sp_fail(diag, "VMF field %s expects %s", key,
			field_type(info.kind));
	if (!in[1])
		return SP_OK;
	size_t count = sp_get_count(in[1]);
	yyjson_val *limit = yyjson_obj_get(settings, "max_items");
	if (!yyjson_is_uint(limit) || count > yyjson_get_uint(limit) ||
		(in[0] && sp_get_count(in[0]) != count))
		return sp_fail(diag,
			"VMF values and occurrences must match and fit max_items");
	for (size_t i = 0; i < count; ++i) {
		vmf_repeat_occurrence path[VMF_AUTHOR_ERROR_PATH_CAPACITY];
		if (!subcard_path(index->repeat_code, sp_get_item(in[1], i),
			    nullptr, path))
			return sp_fail(diag, "VMF field %s has invalid occurrence",
				key);
		const vmf_author_address address = {0, message, index, {}, path,
			index->repeat_code.count};
		vmf_status status = vmf_author_validate_address(set, &address);
		if (status != VMF_OK)
			return sp_fail(diag, "VMF field %s: %s", key,
				vmf_status_string(status));
	}
	return SP_OK;
}

static sp_status validate_control_target(const sp_action *action,
	const sp_value *layout, const vmf_schema_set *set, const char *key,
	yyjson_val *settings, const sp_value *const *in, sp_diagnostic *diag)
{
	const auto *document = static_cast<const vmf_schema_json_document *>(
		sp_unsafe_get_backing(layout, "layout"));
	vmf_scope_ref scope = {};
	vmf_scope_info info = {};
	bool presence = !strcmp(action->inputs[0].type, "bool");
	if (vmf_schema_json_find_scope(document, set->messages,
		    {key, strlen(key)}, &scope) != VMF_OK ||
		vmf_schema_scope_info(set, set->messages, scope, &info) != VMF_OK ||
		!info.controller ||
		scope.kind != (presence ? VMF_SCOPE_GROUP : VMF_SCOPE_REPEAT))
		return sp_fail(diag, "VMF control %s needs a matching scope", key);
	if (!presence && in[0] && (sp_get_u64(in[0]) < info.minimum ||
				   sp_get_u64(in[0]) > info.maximum))
		return sp_fail(diag, "VMF control %s count is out of range", key);
	yyjson_val *occurrence = yyjson_obj_get(settings, "occurrence");
	if (!occurrence && !in[1] && info.ancestry.count)
		return SP_OK;
	vmf_repeat_occurrence path[VMF_AUTHOR_ERROR_PATH_CAPACITY];
	if (!subcard_path(info.ancestry, in[1], occurrence, path))
		return sp_fail(diag, "VMF control %s has invalid occurrence", key);
	const vmf_author_address address = {0, set->messages, nullptr, scope,
		path, info.ancestry.count};
	vmf_status status = vmf_author_validate_address(set, &address);
	return status == VMF_OK ? SP_OK : sp_fail(diag, "VMF control %s: %s",
		key, vmf_status_string(status));
}

sp_status sp_vmf_validate_subcard(const sp_action *action,
	const sp_value *layout, sp_settings settings,
	const sp_value *const *inputs, size_t count, sp_diagnostic *diag)
{
	if (!sp_vmf_subcard_action(action))
		return sp_fail(diag, "unsupported VMF sub-card action");
	/* The typed field prepare hook gets its layout directly. */
	if (action->invoke == field_value)
		return SP_OK;
	const vmf_schema_set *set = sp_vmf_layout_schema(layout);
	if (!set || count < 2)
		return sp_fail(diag, "VMF sub-card needs a startup layout");
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	const char *key = sp_string(yyjson_obj_get(root, "key"));
	sp_status status;
	if (!key || !*key)
		status = sp_fail(diag, "invalid VMF sub-card key");
	else if (sp_vmf_field_batch(action))
		status = validate_batch_target(action, set, key, root, inputs,
			diag);
	else
		status = validate_control_target(action, layout, set, key, root,
			inputs, diag);
	yyjson_doc_free(doc);
	return status;
}

bool sp_vmf_requires_layout(const sp_action *action)
{
	return action->prepare == codec_prepare ||
	       action->prepare == payload_prepare ||
	       action->prepare == decode_prepare || sp_vmf_is_encoder(action);
}

static bool plan_blocks(size_t size, size_t count, size_t *total)
{
	size_t one = 0;
	if (!sp_memory_required(size, 1, &one) ||
		(count && one > (SIZE_MAX - *total) / count))
		return false;
	*total += one * count;
	return true;
}

static sp_status plan_layout(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (output_count != 1)
		return sp_fail(diag, "invalid VMF layout plan");
	*memory = {};
	size_t backing = 0;
	size_t value = sp_value_allocation_size(reference_memory.size);
	if (!value || !plan_blocks(value, 1, &memory->persistent_bytes) ||
		!sp_backing_memory_required(1, &backing) ||
		backing > SIZE_MAX - memory->persistent_bytes)
		return sp_fail(diag, "VMF layout memory exceeds limits");
	memory->persistent_bytes += backing;
	outputs[0] = {true, reference_memory.size};
	return SP_OK;
}

static bool plan_location(yyjson_val *root, size_t *bytes)
{
	const char *key = sp_string(yyjson_obj_get(root, "key"));
	if (!key || !*key)
		return false;
	size_t text = sp_value_allocation_size(strlen(key) + 1);
	if (!text || !plan_blocks(sizeof(field_location), 1, bytes) ||
		!plan_blocks(text, 1, bytes))
		return false;
	yyjson_val *path = yyjson_obj_get(root, "occurrence");
	if (!path)
		return true;
	size_t depth = yyjson_arr_size(path);
	if (!yyjson_is_arr(path) || depth > VMF_AUTHOR_ERROR_PATH_CAPACITY)
		return false;
	size_t list = sp_value_allocation_size(depth * sizeof(sp_value *));
	return list && plan_blocks(sp_value_allocation_size(0), depth, bytes) &&
		plan_blocks(list, 1, bytes);
}

static sp_status plan_field(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (output_count != 1)
		return sp_fail(diag, "invalid VMF field plan");
	*memory = {};
	yyjson_doc *doc = sp_parse(settings);
	bool valid = plan_location(yyjson_doc_get_root(doc),
		&memory->persistent_bytes);
	yyjson_doc_free(doc);
	if (!valid)
		return sp_fail(diag, "invalid field key or occurrence");
	outputs[0] = {true, reference_memory.size};
	return SP_OK;
}

static sp_status plan_batch(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	yyjson_val *setting = yyjson_obj_get(root, "max_items");
	size_t persistent = 0;
	bool valid = input_count == 2 && output_count == 1 && outputs &&
		memory && yyjson_is_uint(setting) &&
		yyjson_get_uint(setting) <= SIZE_MAX / sizeof(sp_value *) &&
		plan_location(root, &persistent);
	size_t limit = valid ?
		static_cast<size_t>(yyjson_get_uint(setting)) : 0;
	yyjson_doc_free(doc);
	if (!valid)
		return sp_fail(diag,
			"VMF field batch requires a key and finite max_items");
	size_t count = 0;
	if (!field_collection(types[0], &count))
		return sp_fail(diag, "invalid VMF field batch output type");
	if (count == SP_LIST_DYNAMIC)
		count = limit;
	if (count > limit)
		return sp_fail(diag,
			"VMF field batch length exceeds max_items");
	*memory = {};
	memory->persistent_bytes = persistent;
	size_t bytes = count * sizeof(sp_value *);
	if (!sp_memory_required(bytes ? bytes : 1, 1, &memory->scratch_bytes) ||
		!sp_plan_callback_scratch(0))
		return sp_fail(diag, "could not plan VMF field batch scratch");
	outputs[0] = {true, bytes, false, 0};
	return SP_OK;
}

static sp_status plan_payload_tables(size_t limit, sp_value_bound *output,
	sp_action_memory *memory, sp_diagnostic *diag)
{
	*memory = {};
	size_t tables = 0;
	if (limit > SIZE_MAX - 3 * alignof(max_align_t) ||
		!plan_blocks(sizeof(size_t), 1, &memory->persistent_bytes) ||
		!plan_blocks(sizeof(payload_value), 1, &memory->output_bytes) ||
		!sp_memory_required(limit + 3 * alignof(max_align_t), 3, &tables) ||
		tables > SIZE_MAX - memory->output_bytes)
		return sp_fail(diag, "VMF payload memory exceeds limits");
	memory->output_bytes += tables;
	*output = {true, reference_memory.size};
	return SP_OK;
}

static sp_status plan_payload(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	size_t limit = 0;
	if (output_count != 1 || !payload_limit(settings, &limit))
		return sp_fail(diag,
			"VMF payload requires finite max_working_bytes");
	return plan_payload_tables(limit, outputs, memory, diag);
}

static sp_status plan_message_assembly(sp_settings settings,
	const char *const *types, const sp_value_bound *inputs, size_t input_count,
	const char *const *, sp_value_bound *outputs,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	size_t working = 0;
	if (!input_count || output_count != 1 ||
		!payload_limit(settings, &working))
		return sp_fail(diag,
			"VMF message requires finite max_working_bytes");
	const size_t limit = message_entry_limit(working);
	size_t total = 0;
	size_t table_bytes = 0;
	for (size_t i = 1; i < input_count; ++i) {
		const char *type = types[i];
		size_t count = 1;
		bool control = !strcmp(type, "vmf.control");
		if (!control && strcmp(type, "field")) {
			if (!field_collection(type, &count))
				return sp_fail(diag, "invalid VMF mapping input %zu",
					i - 1);
			if (count == SP_LIST_DYNAMIC) {
				if (!inputs[i].bounded ||
					inputs[i].bytes % sizeof(sp_value *))
					return sp_fail(diag,
						"VMF message batch needs a finite bound");
				count = inputs[i].bytes / sizeof(sp_value *);
			}
		}
		total += count > limit - total ? limit - total : count;
		size_t entry = control ? sizeof(vmf_author_control) :
			sizeof(vmf_author_field);
		entry += VMF_AUTHOR_ERROR_PATH_CAPACITY *
			sizeof(vmf_repeat_occurrence);
		if (count > (working - table_bytes) / entry)
			table_bytes = working;
		else
			table_bytes += count * entry;
	}
	if (plan_payload_tables(table_bytes, outputs, memory, diag) != SP_OK)
		return SP_ERROR;
	if (total > SIZE_MAX / sizeof(sp_value *))
		return sp_fail(diag, "VMF message mapping table exceeds limits");
	memory->scratch_bytes = sp_value_allocation_size(
		total * sizeof(sp_value *));
	return memory->scratch_bytes ? SP_OK :
		sp_fail(diag, "VMF message mapping table exceeds limits");
}

static sp_status plan_encode(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	size_t encoded = 0, json_limit = 0, working = 0;
	if (input_count != SP_COUNT(encode_in) || output_count != 2 || !outputs ||
		!memory || !encode_limits(settings, sp_plan_buffered_output(0),
			&encoded, &json_limit, &working))
		return sp_fail(diag, "VMF encode requires finite max_encoded_bytes, "
			"max_json_bytes and max_working_bytes");
	*memory = {};
	if (!sp_memory_required(sizeof(codec_state), 1, &memory->persistent_bytes) ||
		!sp_memory_required(working, 3, &memory->scratch_bytes))
		return sp_fail(diag, "VMF encoding memory plan exceeds limits");
	if (!sp_plan_class_size(4, memory->scratch_bytes) ||
		!sp_plan_callback_scratch(4))
		return sp_fail(diag, "could not plan VMF assignment scratch");
	if (!sp_plan_fresh_output(1, 1) || !sp_plan_fresh_output(2, 1) ||
	    !sp_plan_fresh_output(6, 1))
		return sp_fail(diag, "could not plan VMF report lifetime");
	if (!sp_vmf_plan_codec(SP_VMF_ENCODE, working, 7, memory))
		return sp_fail(diag, "VMF codec storage exceeds limits");
	outputs[0] = {true, encoded, false, 0};
	return sp_vmf_plan_report(json_limit, 5, 6, outputs + 1, memory, diag);
}

sp_status sp_vmf_apply_encoder_plan(sp_settings settings,
	size_t buffer_capacity, sp_vmf_encoder_plan *plan, size_t *classes,
	sp_diagnostic *diag)
{
	size_t encoded, report, working;
	if (!encode_limits(settings, buffer_capacity, &encoded, &report,
			    &working) || !plan->arena_bytes)
		return sp_fail(diag, "VMF encoder needs a declared layout");
	if (plan->assignment_bytes > working)
		plan->assignment_bytes = working;
	if (plan->report_bytes > report)
		plan->report_bytes = report;
	if (plan->arena_bytes > classes[7])
		plan->arena_bytes = classes[7];
	classes[7] = plan->arena_bytes;
	if (!sp_memory_required(plan->assignment_bytes, 3, &classes[4]) ||
	    !sp_json_builder_sizes(plan->report_bytes, &classes[5],
				   &classes[6]))
		return sp_fail(diag, "VMF encoding memory plan exceeds limits");
	return SP_OK;
}

static sp_status plan_decode(sp_settings settings, const char *const *in_types,
	const sp_value_bound *inputs, size_t input_count,
	const char *const *out_types, sp_value_bound *outputs,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	size_t limit = 0;
	if (output_count != 1 || !sp_vmf_json_limit(settings, &limit))
		return sp_fail(diag,
			"VMF decode requires finite max_json_bytes");
	*memory = {};
	sp_status status =
		sp_vmf_plan_report(limit, 3, 5, outputs, memory, diag);
	if (status != SP_OK)
		return status;
	size_t working = 0;
	if (!sp_vmf_working_limit(settings, &working) ||
		!sp_vmf_plan_decoded(working, false, true, memory) ||
		!sp_memory_required(sizeof(codec_state), 1,
			&memory->persistent_bytes) ||
		!sp_vmf_plan_codec(SP_VMF_DECODE, working, 6, memory))
		return sp_fail(diag, "VMF decode state exceeds limits");
	return SP_OK;
}

sp_status sp_vmf_register(const sp_host_v3 *host)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_type)
		return SP_ERROR;
	const sp_type_descriptor *const types[] = {
		&layout_type, &field_type_descriptor, &payload_type,
		&control_type};
	for (const sp_type_descriptor *type : types)
		if (host->add_type(host->context, type) != SP_OK)
			return SP_ERROR;
	sp_status status = sp_vmf_header_register(host);
	if (status == SP_OK)
		status = sp_vmf_decode_register(host);
	return status == SP_OK ? sp_register(host, actions, SP_COUNT(actions)) :
				 status;
}

sp_status sp_vmf_register_v5(const sp_host_v5 *host)
{
	if (!host || host->abi_version != SP_ABI_V5)
		return SP_ERROR;
	const sp_host_v3 legacy = {SP_ABI_V3, host->context, host->add_action,
		host->add_type};
	if (sp_vmf_register(&legacy) != SP_OK ||
		host->add_action(host->context, &message_action) != SP_OK ||
		host->add_action(host->context, &message_assembly_action) != SP_OK ||
		sp_vmf_header_plans(host) != SP_OK ||
		sp_vmf_decode_plans(host) != SP_OK)
		return SP_ERROR;
	const sp_type_descriptor *const reference_types[] = {
		&layout_type, &field_type_descriptor, &payload_type, &control_type};
	for (const auto *type : reference_types)
		if (host->add_type_memory(host->context, type,
				&reference_memory) != SP_OK)
			return SP_ERROR;
	if (host->add_backing_destructor(host->context, schema_destroy) != SP_OK ||
		host->add_backing_destructor(host->context, assignment_destroy) != SP_OK ||
		host->add_backing_destructor(host->context, payload_destroy) != SP_OK)
		return SP_ERROR;
	static const sp_allocation_class layout_classes[] = {
		{sp_backing_allocation_size(), 1, 0},
		{sp_backed_object_allocation_size(reference_memory.size), 1, 0}};
	if (host->add_memory_plan(host->context, &actions[0], plan_layout) != SP_OK ||
		host->add_allocation_classes(host->context, &actions[0], layout_classes,
			SP_COUNT(layout_classes)) != SP_OK ||
		host->require_class_outputs(host->context, &actions[0]) != SP_OK ||
		host->require_class_allocations(host->context, &actions[0]) != SP_OK)
		return SP_ERROR;
	static const sp_allocation_class field_classes[] = {
		{sizeof(field_assignment), 0, 1},
		{sp_backing_allocation_size(), 0, 1},
		{sp_backed_object_allocation_size(reference_memory.size), 0, 1},
		{sizeof(field_location), 1, 0},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0},
		{sp_value_allocation_size(0), VMF_AUTHOR_ERROR_PATH_CAPACITY, 0},
		{sp_value_allocation_size(VMF_AUTHOR_ERROR_PATH_CAPACITY *
			 sizeof(sp_value *)), 1, 0}};
	static const sp_allocation_class batch_classes[] = {
		{SP_ALLOCATION_CLASS_SCRATCH, 0, 1},
		{sizeof(field_assignment), 0, SP_ALLOCATION_COUNT_OUTPUT_ITEMS},
		{sp_backing_allocation_size(), 0, SP_ALLOCATION_COUNT_OUTPUT_ITEMS},
		{sp_backed_object_allocation_size(reference_memory.size), 0,
			SP_ALLOCATION_COUNT_OUTPUT_ITEMS},
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{sizeof(field_location), 1, 0},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
	for (size_t i = 1; i <= 15; ++i) {
		if (actions[i].invoke == field_batch) {
			if (host->add_memory_plan(host->context, &actions[i], plan_batch) != SP_OK ||
				host->add_allocation_classes(host->context, &actions[i], batch_classes,
					SP_COUNT(batch_classes)) != SP_OK ||
				host->require_class_outputs(host->context, &actions[i]) != SP_OK ||
				host->require_class_allocations(host->context, &actions[i]) != SP_OK)
				return SP_ERROR;
			continue;
		}
		if (host->add_memory_plan(host->context, &actions[i], plan_field) !=
			SP_OK || host->add_allocation_classes(host->context, &actions[i],
				field_classes, SP_COUNT(field_classes)) != SP_OK ||
			host->require_class_outputs(host->context, &actions[i]) != SP_OK ||
			host->require_class_allocations(host->context, &actions[i]) != SP_OK)
			return SP_ERROR;
	}
	static const sp_allocation_class payload_classes[] = {
		{sizeof(payload_value), 0, 1},
		{sp_backing_allocation_size(), 0, 1},
		{sp_backed_object_allocation_size(reference_memory.size), 0, 1},
		{SP_ALLOCATION_CLASS_OUTPUT_MEMORY, 0, 1},
		{sizeof(size_t), 1, 0}};
	for (size_t i = 16; i <= 17; ++i)
		if (host->add_memory_plan(host->context, &actions[i],
				plan_payload) != SP_OK ||
			host->add_allocation_classes(host->context, &actions[i], payload_classes,
				SP_COUNT(payload_classes)) != SP_OK ||
			host->require_class_outputs(host->context, &actions[i]) != SP_OK ||
			host->require_class_allocations(host->context, &actions[i]) != SP_OK)
			return SP_ERROR;
	static const sp_allocation_class message_classes[] = {
		payload_classes[0], payload_classes[1], payload_classes[2],
		payload_classes[3], payload_classes[4],
		{SP_ALLOCATION_CLASS_SCRATCH, 0, 3}};
	if (host->add_memory_plan(host->context, &message_assembly_action,
			plan_message_assembly) != SP_OK ||
		host->add_allocation_classes(host->context, &message_assembly_action,
			message_classes, SP_COUNT(message_classes)) != SP_OK ||
		host->require_class_outputs(host->context,
			&message_assembly_action) != SP_OK ||
		host->require_class_allocations(host->context,
			&message_assembly_action) != SP_OK)
		return SP_ERROR;
	static const sp_allocation_class decoder_classes[] = {
		{sp_backing_allocation_size(), 0, 1},
		{sp_json_view_allocation_size(), 0, 1},
		{sizeof(codec_state), 1, 0},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 1, 0}};
	const sp_action *decoder = &actions[SP_COUNT(actions) - 1];
	if (host->add_memory_plan(host->context, decoder, plan_decode) != SP_OK ||
		host->add_allocation_classes(host->context, decoder, decoder_classes,
			SP_COUNT(decoder_classes)) != SP_OK ||
		host->require_class_outputs(host->context, decoder) != SP_OK ||
		host->require_class_allocations(host->context, decoder) != SP_OK)
		return SP_ERROR;
	static const sp_allocation_class encoder_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT_AT(0), 0, 1},
		{sp_json_view_allocation_size(), 0, 1},
		{sp_backing_allocation_size(), 0, 1},
		{sizeof(codec_state), 1, 0},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 1, 0}};
	for (size_t i = SP_COUNT(actions) - 3; i < SP_COUNT(actions) - 1; ++i)
		if (host->add_memory_plan(host->context, &actions[i], plan_encode) != SP_OK ||
			host->add_allocation_classes(host->context, &actions[i],
				encoder_classes, SP_COUNT(encoder_classes)) != SP_OK ||
			host->require_class_outputs(host->context, &actions[i]) != SP_OK ||
			host->require_class_allocations(host->context, &actions[i]) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}
