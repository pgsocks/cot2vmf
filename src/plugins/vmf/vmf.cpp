#include "vmf_plugin.h"

#include "decode_cards.h"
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
	sp_settings json, bool message_only, sp_diagnostic *diag);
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

static void schema_destroy(void *object)
{
	vmf_schema_json_destroy(
		static_cast<vmf_schema_json_document *>(object));
}

static sp_value *load_schema(
	sp_settings json, bool message_only, sp_diagnostic *diag)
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
	sp_value *layout =
		sp_make_typed_object(&layout_type, document, schema_destroy);
	if (!layout)
		schema_destroy(document);
	return layout;
}

const vmf_schema_set *sp_vmf_layout_schema(const sp_value *value)
{
	const auto *document = static_cast<const vmf_schema_json_document *>(
		sp_get_object(value, "layout"));
	return document ? vmf_schema_json_schemas(document) : nullptr;
}

static sp_status layout_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	*state = load_schema(settings, true, diag);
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

static sp_value *load_occurrence(yyjson_val *path)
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
		items[index] = sp_make_u64(yyjson_get_uint(item));
		if (!items[index])
			break;
	}
	sp_value *occurrence =
		index == count ? sp_make_sequence("u64[]", items, count)
			       : nullptr;
	for (size_t i = 0; i < index; ++i)
		sp_value_release(items[i]);
	return occurrence;
}

static sp_status load_location(
	yyjson_val *object, field_location *location, sp_diagnostic *diag)
{
	const char *key = sp_string(yyjson_obj_get(object, "key"));
	if (!key || !*key)
		return sp_fail(diag, "invalid field key or occurrence");

	yyjson_val *path = yyjson_obj_get(object, "occurrence");
	location->key = sp_make_text(key, strlen(key));
	location->occurrence = path ? load_occurrence(path) : nullptr;
	if (!location->key || (path && !location->occurrence))
		return sp_fail(diag, "invalid field key or occurrence");
	return SP_OK;
}

static sp_status prepare_location(void **state, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag,
	const char *expected)
{
	auto *location = static_cast<field_location *>(
		sp_allocate_zeroed(1, sizeof(field_location)));
	if (!location)
		return SP_ERROR;
	*state = location;
	yyjson_doc *doc = sp_parse(settings);
	sp_status status =
		load_location(yyjson_doc_get_root(doc), location, diag);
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
			location->layout = sp_value_retain(in[2]);
			location->index = field.address.index;
			location->kind = field.kind;
		}
	}
	return status;
}

static sp_status field_prepare(void **state, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag)
{
	return prepare_location(state, settings, in, count, diag, nullptr);
}

#define FIELD_PREPARE(type) \
	static sp_status prepare_##type(void **state, sp_settings settings, \
		const sp_value *const *in, size_t count, sp_diagnostic *diag) \
	{ \
		return prepare_location(state, settings, in, count, diag, \
			#type); \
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
		&field_type_descriptor)
{
	auto *assignment = static_cast<field_assignment *>(
		sp_allocate(sizeof(field_assignment)));
	if (!assignment)
		return nullptr;
	assignment->location = *location;
	sp_value_retain(location->key);
	sp_value_retain(location->occurrence);
	sp_value_retain(location->layout);
	assignment->value = sp_value_retain(value);
	sp_value *field = sp_make_typed_object(
		type, assignment, assignment_destroy);
	if (!field)
		assignment_destroy(assignment);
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
		make_assignment(&location, in[0]));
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
		make_assignment(&location, in[0], &control_type));
}

static sp_status field_batch(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	size_t count = sp_get_count(in[0]);
	if (count != sp_get_count(in[1]) ||
		count > vmf_author_options_for_schemas(nullptr).max_entries)
		return sp_fail(diag,
			"VMF values and occurrence counts must match");
	auto **items = count ? static_cast<const sp_value **>(
		sp_allocate_zeroed(count, sizeof(sp_value *))) : nullptr;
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
		items[i] = make_assignment(&location, value);
		if (!items[i])
			break;
	}
	const char *values = sp_value_type(in[0]);
	char type[SP_TYPE_MAX_BYTES + 1] = "field[]";
	if (values[strlen(values) - 2] != '[')
		snprintf(type, sizeof(type), "field[%zu]", count);
	sp_value *result = i == count ?
		sp_make_sequence(type, items, count) : nullptr;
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

struct codec_state {
	vmf_envelope_version profile;
	const sp_value *layout;
	vmf_prepared_schema *prepared;
	vmf_decoder *reader;
	vmf_author_workspace *writer;
	bool strict;
};

struct packet_header {
	vmf_message_header message;
	vmf_header header;
	vmf_envelope_event envelope;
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
		&packet->message, diag);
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
	if (codec)
		clear_codec(codec);
	sp_deallocate(codec);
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
	vmf_author_options options = vmf_author_options_for_schemas(set);
	options.codec.profile = codec->profile;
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
		return sp_fail(diag, "VMF layout profile %s: %s",
			codec->profile == VMF_ENVELOPE_C ? "C" : "D",
			vmf_status_string(status));
	}
	codec->layout = sp_value_retain(layout);
	return SP_OK;
}

static sp_status prepare_codec(void **state, sp_settings settings,
	const sp_value *const *in, vmf_envelope_version profile,
	sp_diagnostic *diag)
{
	auto *codec = static_cast<codec_state *>(
		sp_allocate_zeroed(1, sizeof(codec_state)));
	if (!codec)
		return SP_ERROR;
	*state = codec;
	yyjson_doc *doc = sp_parse(settings);
	auto *root = yyjson_doc_get_root(doc);
	codec->profile = profile;
	bool writing = profile != VMF_ENVELOPE_UNSPECIFIED;
	if (writing) {
		const char *policy =
			sp_string(yyjson_obj_get(root, "unused_fields"));
		codec->strict = policy && !strcmp(policy, "error");
		if (policy && !codec->strict && strcmp(policy, "report")) {
			yyjson_doc_free(doc);
			return sp_fail(diag, "expected report or error policy");
		}
	} else {
		auto *setting = yyjson_obj_get(root, "profile");
		if (yyjson_equals_str(setting, "C"))
			codec->profile = VMF_ENVELOPE_C;
		else if (yyjson_equals_str(setting, "D"))
			codec->profile = VMF_ENVELOPE_D;
	}
	yyjson_doc_free(doc);
	if (!codec->profile)
		return sp_fail(diag, "expected C or D profile");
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
	auto options = vmf_author_options_for_schemas(set);
	options.codec.profile = profile;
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
	size_t count;
	size_t control_count;
};

static void clear_assignments(assignments *entries)
{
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
		sp_get_object(layout, "layout"));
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

static sp_status assign_payload(const sp_value *layout,
	const sp_value *const sources[3], assignments *entries,
	sp_diagnostic *diag)
{
	const vmf_schema_set *set = sp_vmf_layout_schema(layout);
	if (!set)
		return sp_fail(diag, "invalid VMF layout object");
	size_t count[3] = {};
	size_t paths = 0;
	for (size_t k = 0; k < 3; ++k) {
		for (size_t i = 0; i < sp_get_count(sources[k]); ++i) {
			const sp_value *entry = sp_get_item(sources[k], i);
			if (!entry)
				continue;
			auto *item = static_cast<const field_assignment *>(
				sp_get_object(entry,
					k == 2 ? "vmf.control" : "field"));
			if (!item)
				return sp_fail(diag,
					"invalid VMF payload entry");
			size_t depth = sp_get_count(item->location.occurrence);
			if (depth > SP_VALUE_LIMIT / sizeof(*entries->paths) -
					paths)
				return sp_fail(diag,
					"VMF occurrence storage limit");
			paths += depth;
			++count[k];
		}
	}
	size_t fields = count[0] + count[1];
	size_t max_entries = vmf_author_options_for_schemas(set).max_entries;
	if (fields + count[2] > max_entries ||
		fields * sizeof(*entries->fields) +
			count[2] * sizeof(*entries->controls) +
			paths * sizeof(*entries->paths) > SP_VALUE_LIMIT)
		return sp_fail(diag, "VMF payload entry limit");
	if (fields)
		entries->fields = static_cast<vmf_author_field *>(
			sp_allocate(fields * sizeof(*entries->fields)));
	if (count[2])
		entries->controls = static_cast<vmf_author_control *>(
			sp_allocate(count[2] * sizeof(*entries->controls)));
	if (paths)
		entries->paths = static_cast<vmf_repeat_occurrence *>(
			sp_allocate(paths * sizeof(*entries->paths)));
	if ((fields && !entries->fields) || (count[2] && !entries->controls) ||
		(paths && !entries->paths))
		return sp_fail(diag, "could not allocate VMF payload");

	size_t offset = 0;
	for (size_t k = 0; k < 3; ++k) {
		for (size_t i = 0; i < sp_get_count(sources[k]); ++i) {
			auto *item = static_cast<const field_assignment *>(
				sp_get_object(sp_get_item(sources[k], i),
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

static void payload_destroy(void *object)
{
	auto *payload = static_cast<payload_value *>(object);
	clear_assignments(&payload->entries);
	for (auto *source : payload->sources)
		sp_value_release(source);
	sp_value_release(payload->layout);
	sp_deallocate(payload);
}

static sp_value *make_payload(
	const sp_value *layout, const sp_value *const sources[3],
	sp_diagnostic *diag)
{
	auto *payload = static_cast<payload_value *>(
		sp_allocate_zeroed(1, sizeof(payload_value)));
	if (!payload)
		return nullptr;
	payload->layout = sp_value_retain(layout);
	for (size_t i = 0; i < SP_COUNT(payload->sources); ++i)
		payload->sources[i] = sp_value_retain(sources[i]);
	if (layout && assign_payload(layout, sources, &payload->entries,
			diag) != SP_OK) {
		payload_destroy(payload);
		return nullptr;
	}
	sp_value *value =
		sp_make_typed_object(&payload_type, payload, payload_destroy);
	if (!value)
		payload_destroy(payload);
	return value;
}

static sp_status assemble(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return sp_emit_owned(
		emit, context, 0, make_payload(in[0], in + 1, diag));
}

static sp_status rebind_payload(void *, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	auto *payload = static_cast<const payload_value *>(
		sp_get_object(in[1], "payload"));
	return payload ? sp_emit_owned(emit, context, 0,
				 make_payload(in[0], payload->sources, diag)) :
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
	sp_value *fields = decode_child(reader, "tuple",
		yyjson_obj_get(yyjson_doc_get_root(doc), "fields"), diag);
	const sp_value *sources[3] = {fields, nullptr, nullptr};
	sp_value *payload =
		fields ? make_payload(nullptr, sources, diag) : nullptr;
	sp_value_release(fields);
	yyjson_doc_free(doc);
	return payload;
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
	const vmf_author_result *result, bool strict, sp_emit emit,
	void *context, sp_diagnostic *diag)
{
	yyjson_mut_doc *report = nullptr;
	yyjson_mut_val *unused = nullptr;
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
			if (strict)
				return sp_fail(diag,
					"unused VMF %s entry %zu %.*s",
					kind ? "control" : "field", i,
					static_cast<int>(key.size),
					key.data ? key.data : "");
			size_t needed = 120 + key.size * 6 +
				address.path_count * 21;
			if (needed > SP_VALUE_LIMIT - bytes) {
				yyjson_mut_doc_free(report);
				return sp_fail(diag,
					"VMF encode report exceeds limit");
			}
			bytes += needed;
			if (!report) {
				report = yyjson_mut_doc_new(nullptr);
				if (!report)
					return sp_fail(diag,
						"could not report VMF entries");
				unused = yyjson_mut_arr(report);
				yyjson_mut_doc_set_root(report, unused);
			}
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
					yyjson_mut_strncpy(report,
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
	return report ? sp_emit_owned(emit, context, 1,
		sp_json_from_mut(report)) : SP_OK;
}

static sp_status encode(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *codec = static_cast<codec_state *>(state);
	auto profile = codec->profile;
	if (bind_codec(codec, in[0], true, diag) != SP_OK)
		return SP_ERROR;
	const vmf_schema_set *set = sp_vmf_layout_schema(in[0]);
	const auto *payload = static_cast<const payload_value *>(
		sp_get_object(in[1], "payload"));
	packet_header packet = {};
	if (build_header(set, profile, in[2], &packet, diag) != SP_OK)
		return SP_ERROR;
	if (packet.message.has_body && !payload)
		return SP_OK;
	if (!packet.message.has_body && payload)
		return sp_fail(diag, "VMF response cannot carry a payload");
	assignments rebound = {};
	const assignments *entries = payload ? &payload->entries : &rebound;
	sp_status status = SP_OK;
	if (payload && payload->layout && payload->layout != in[0])
		return sp_fail(diag,
			"VMF payload needs explicit layout rebinding");
	if (payload && !payload->layout) {
		status = assign_payload(in[0], payload->sources, &rebound,
			diag);
		entries = &rebound;
	}
	vmf_author_result *result = nullptr;
	if (status == SP_OK) {
		vmf_author_error failure = {};
		vmf_status code = vmf_author_workspace_encode(codec->writer,
			&packet.envelope,
			entries->fields, entries->count, entries->controls,
			entries->control_count, &result, &failure);
		if (code != VMF_OK)
			status = encode_error(diag, code, &failure);
	}
	if (status == SP_OK)
		status = encode_report(entries, result, codec->strict, emit,
			context, diag);
	if (status == SP_OK)
		status = sp_emit_owned(emit, context, 0,
			sp_make_octets(vmf_author_result_data(result),
				vmf_author_result_size(result)));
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
		return yyjson_mut_strncpy(doc,
			value->text.data ? value->text.data : "",
			value->text.size);
	case VMF_FIELD_OCTETS:
		return sp_hex(doc, value->octets.data, value->octets.size);
	case VMF_FIELD_BITS: {
		auto *bits = yyjson_mut_obj(doc);
		size_t count = value->bits.bit_count;
		bool ok = yyjson_mut_obj_add_val(doc, bits, "hex", sp_hex(doc,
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
			yyjson_mut_strncpy(doc, key.data ? key.data : "",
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

static sp_status legacy_report(const vmf_decoded_pdu *decoded, sp_emit emit,
	void *context, sp_diagnostic *diag)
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
			if (bound > SP_VALUE_LIMIT - bytes)
				return sp_fail(diag,
					"VMF decode report exceeds limit");
			bytes += bound;
		}
	}
	if (!identity)
		return sp_fail(diag, "Decode VMF expects a body");
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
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
		return sp_emit_owned(emit, context, 0, sp_json_from_mut(doc));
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
	vmf_decode_limits limits = vmf_decode_default_limits();
	limits.max_working_bytes = SP_VALUE_LIMIT;
	vmf_decoded_pdu *decoded = nullptr;
	vmf_decode_error error = {};
	vmf_status code = vmf_decode_pdu(codec->reader, bytes.data, bytes.size,
		&limits, &decoded, &error);
	if (code != VMF_OK)
		return sp_fail(diag, "VMF decode %s at byte %zu (bit %llu)",
			error.trailing_input ? "trailing input" :
					      vmf_status_string(code),
			error.consumed, (unsigned long long)error.codec.offset);
	sp_status status = legacy_report(decoded, emit, context, diag);
	vmf_decoded_pdu_destroy(decoded);
	return status;
}

static const sp_setting layout_settings[] = {{"message_number", "text", 1},
	{"message_standard", "text", 1}, {"elements", "json", 1},
	{"subtype", "u64", 0}};
static const sp_setting legacy_field_settings[] = {
	{"key", "text", 1}, {"type", "text", 1}, {"occurrence", "u64[]", 0}};
static const sp_setting field_settings[] = {
	{"key", "text", 1}, {"occurrence", "u64[]", 0}};
static const sp_setting profile[] = {{"profile", "text", 1}};
static const sp_port layout[] = {{"layout", "layout", 0}};
static const sp_port field[] = {{"field", "field", 0}};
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
	{"layout", "layout", 0}, {"fields", "tuple", SP_OPTIONAL},
	{"field_array", "field[]", SP_OPTIONAL},
	{"controls", "vmf.control[]", SP_OPTIONAL}};
static const sp_port encode_in[] = {
	{"layout", "layout", 0}, {"payload", "payload", SP_OPTIONAL},
	{"header", "vmf.header", SP_OPTIONAL}};
static const sp_port rebind_in[] = {
	{"layout", "layout", 0}, {"payload", "payload", 0}};
static const sp_port decode_in[] = {
	{"layout", "layout", 0}, {"data", "octets", 0}};
static const sp_port batch_out[] = {{"fields", "field[]", 0}};
static const sp_port controls_out[] = {{"control", "vmf.control", 0}};
static const sp_port group_presence[] = {{"value", "bool", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL}};
static const sp_port repeat_count[] = {{"value", "u64", SP_OPTIONAL},
	{"occurrence", "u64[]", SP_OPTIONAL}};
static const sp_setting batch_settings[] = {{"key", "text", 1}};
static const sp_setting encode_settings[] = {{"unused_fields", "text", 0}};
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
		batch_settings, 1, 0, field_prepare, nullptr, field_batch,
		field_destroy},
	{"vmf.field.u64", "Unsigned Integer Field", u64_value,
		SP_COUNT(u64_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_u64, nullptr,
		field_value, field_destroy},
	{"vmf.fields.u64", "Unsigned Integer Field Batch", u64_batch,
		2, batch_out, 1, batch_settings, 1, 0,
		field_prepare, nullptr, field_batch, field_destroy},
	{"vmf.field.i64", "Signed Integer Field", i64_value,
		SP_COUNT(i64_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_i64, nullptr,
		field_value, field_destroy},
	{"vmf.fields.i64", "Signed Integer Field Batch", i64_batch,
		2, batch_out, 1, batch_settings, 1, 0,
		field_prepare, nullptr, field_batch, field_destroy},
	{"vmf.field.text", "Text Field", text_value,
		SP_COUNT(text_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_text, nullptr,
		field_value, field_destroy},
	{"vmf.fields.text", "Text Field Batch", text_batch, 2, batch_out, 1,
		batch_settings, 1, 0, field_prepare, nullptr, field_batch,
		field_destroy},
	{"vmf.field.bits", "Bit Field", bits_value,
		SP_COUNT(bits_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_bits, nullptr,
		field_value, field_destroy},
	{"vmf.fields.bits", "Bit Field Batch", bits_batch, 2, batch_out, 1,
		batch_settings, 1, 0, field_prepare, nullptr, field_batch,
		field_destroy},
	{"vmf.field.octets", "Octet Field", octets_value,
		SP_COUNT(octets_value), field, 1, field_settings,
		SP_COUNT(field_settings), 0, prepare_octets, nullptr,
		field_value, field_destroy},
	{"vmf.fields.octets", "Octet Field Batch", octets_batch,
		2, batch_out, 1, batch_settings, 1, 0,
		field_prepare, nullptr, field_batch, field_destroy},
	{"vmf.group-presence", "VMF Group Presence", group_presence, 2,
		controls_out, 1, field_settings, SP_COUNT(field_settings), 0,
		field_prepare, nullptr, control_value, field_destroy},
	{"vmf.repeat-count", "VMF Recurrence Count", repeat_count, 2,
		controls_out, 1, field_settings, SP_COUNT(field_settings), 0,
		field_prepare, nullptr, control_value, field_destroy},
	{"vmf.payload", "Assemble VMF payload", assembly, SP_COUNT(assembly),
		payload, 1, nullptr, 0, 0, codec_prepare, nullptr, assemble,
		nullptr},
	{"vmf.rebind", "Rebind VMF Payload", rebind_in, 2, payload, 1, nullptr,
		0, 0, codec_prepare, nullptr, rebind_payload, nullptr},
	{"vmf.encode-c", "Encode VMF C", encode_in, SP_COUNT(encode_in),
		encoded, SP_COUNT(encoded), encode_settings, 1, 0,
		encode_c_prepare, nullptr, encode, destroy_codec},
	{"vmf.encode-d", "Encode VMF D", encode_in, SP_COUNT(encode_in),
		encoded, SP_COUNT(encoded), encode_settings, 1, 0,
		encode_d_prepare, nullptr, encode, destroy_codec},
	{"vmf.decode", "Decode VMF", decode_in, 2, json, 1, profile, 1, 0,
		decode_prepare, nullptr, decode, destroy_codec}};

bool sp_vmf_field_batch(const sp_action *action)
{
	return action->invoke == field_batch;
}

bool sp_vmf_requires_layout(const sp_action *action)
{
	return action->prepare == codec_prepare ||
	       action->prepare == decode_prepare ||
	       action->prepare == encode_c_prepare ||
	       action->prepare == encode_d_prepare;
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
