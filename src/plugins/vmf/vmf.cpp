#include "vmf_plugin.h"

#include "json_value.h"
#include "plugin_support.h"

#include <stdlib.h>
#include <string.h>
#include <vmf/author.h>
#include <vmf/schema_json.h>

static const vmf_envelope_version profiles[] = {VMF_ENVELOPE_C, VMF_ENVELOPE_D};

static sp_value *load_schema(
	const char *data, size_t size, sp_diagnostic *diag);
static sp_value *parse_field_literal(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag);
static sp_value *parse_payload_literal(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag);

static sp_value *parse_layout_literal(
	sp_settings json, const sp_literal_reader *, sp_diagnostic *diag)
{
	return load_schema(json.data, json.size, diag);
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

static sp_value *load_schema(const char *data, size_t size, sp_diagnostic *diag)
{
	if (!data) {
		sp_fail(diag, "could not build VMF schema");
		return nullptr;
	}
	vmf_schema_json_options options = vmf_schema_json_default_options();
	vmf_schema_json_error error = {};
	vmf_schema_json_document *document = nullptr;
	if (vmf_schema_json_load(data, size, &options, &document, &error) !=
		VMF_OK) {
		sp_fail(diag, "VMF layout %s: %s", error.path, error.message);
		return nullptr;
	}
	const vmf_schema_set *set = vmf_schema_json_schemas(document);
	if (set->message_count != 1) {
		sp_fail(diag, "layout needs exactly one message");
		schema_destroy(document);
		return nullptr;
	}
	for (vmf_envelope_version profile : profiles) {
		vmf_error detail = {};
		if (vmf_schema_set_validate_for_profile(set, profile,
			    &options.limits, nullptr, &detail) != VMF_OK) {
			sp_fail(diag, "VMF profile %s rejected layout (%d)",
				profile == VMF_ENVELOPE_C ? "C" : "D",
				detail.status);
			schema_destroy(document);
			return nullptr;
		}
	}
	sp_value *layout =
		sp_make_typed_object(&layout_type, document, schema_destroy);
	if (!layout)
		schema_destroy(document);
	return layout;
}

static const vmf_schema_set *layout_schema(const sp_value *value)
{
	const auto *document = static_cast<const vmf_schema_json_document *>(
		sp_get_object(value, "layout"));
	return document ? vmf_schema_json_schemas(document) : nullptr;
}

static sp_status layout_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *input = sp_parse(settings);
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : nullptr;
	yyjson_mut_doc_set_root(doc, root);
	yyjson_mut_val *messages =
		yyjson_mut_obj_add_arr(doc, root, "messages");
	yyjson_mut_val *message = yyjson_mut_obj(doc);
	bool ok = input &&
		  yyjson_mut_obj_add_str(doc, root, "format", "vmf-schema/1") &&
		  yyjson_mut_arr_append(messages, message);
	size_t i, count;
	yyjson_val *key, *val;
	yyjson_obj_foreach(yyjson_doc_get_root(input), i, count, key, val)
	{
		yyjson_mut_val *target =
			yyjson_equals_str(key, "message_standard") ? root
								   : message;
		ok = ok &&
		     yyjson_mut_obj_add(target, yyjson_val_mut_copy(doc, key),
			     yyjson_val_mut_copy(doc, val));
	}
	size_t size = 0;
	char *schema = ok ? yyjson_mut_write(doc, 0, &size) : nullptr;
	yyjson_mut_doc_free(doc);
	yyjson_doc_free(input);
	*state = load_schema(schema, size, diag);
	free(schema);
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
};

struct field_assignment {
	field_location location;
	const sp_value *value;
};

static void clear_location(field_location *location)
{
	sp_value_release(location->occurrence);
	sp_value_release(location->key);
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

static sp_status field_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *location = static_cast<field_location *>(
		calloc(1, sizeof(field_location)));
	if (!location)
		return SP_ERROR;
	*state = location;
	yyjson_doc *doc = sp_parse(settings);
	sp_status status =
		load_location(yyjson_doc_get_root(doc), location, diag);
	yyjson_doc_free(doc);
	return status;
}

static void field_destroy(void *state)
{
	auto *location = static_cast<field_location *>(state);
	clear_location(location);
	free(location);
}

static void assignment_destroy(void *object)
{
	auto *assignment = static_cast<field_assignment *>(object);
	sp_value_release(assignment->value);
	clear_location(&assignment->location);
	free(assignment);
}

static sp_value *make_assignment(
	const field_location *location, const sp_value *value)
{
	auto *assignment = static_cast<field_assignment *>(
		malloc(sizeof(field_assignment)));
	if (!assignment)
		return nullptr;
	assignment->location = {sp_value_retain(location->key),
		sp_value_retain(location->occurrence)};
	assignment->value = sp_value_retain(value);
	sp_value *field = sp_make_typed_object(
		&field_type_descriptor, assignment, assignment_destroy);
	if (!field)
		assignment_destroy(assignment);
	return field;
}

static sp_status field_value(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	if (!in[0])
		return SP_OK;
	const auto *location = static_cast<const field_location *>(state);
	return sp_emit_owned(
		emit, context, 0, make_assignment(location, in[0]));
}

static sp_status codec_prepare(void **, sp_settings, const sp_value *const *in,
	size_t, sp_diagnostic *diag)
{
	if (in[0] && !layout_schema(in[0]))
		return sp_fail(diag, "invalid VMF layout object");
	return SP_OK;
}

struct decode_state {
	vmf_envelope_version profile;
};

static sp_status decode_prepare(void **state, sp_settings settings,
	const sp_value *const *in, size_t count, sp_diagnostic *diag)
{
	if (codec_prepare(nullptr, settings, in, count, diag) != SP_OK)
		return SP_ERROR;
	auto *codec =
		static_cast<decode_state *>(calloc(1, sizeof(decode_state)));
	if (!codec)
		return SP_ERROR;
	*state = codec;
	yyjson_doc *doc = sp_parse(settings);
	const char *profile =
		sp_string(yyjson_obj_get(yyjson_doc_get_root(doc), "profile"));
	if (profile && !strcmp(profile, "C"))
		codec->profile = VMF_ENVELOPE_C;
	else if (profile && !strcmp(profile, "D"))
		codec->profile = VMF_ENVELOPE_D;
	yyjson_doc_free(doc);
	return codec->profile ? SP_OK
			      : sp_fail(diag, "expected C or D profile");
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
	vmf_repeat_occurrence *paths;
	size_t count;
};

static void clear_assignments(assignments *entries)
{
	free(entries->paths);
	free(entries->fields);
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

static sp_status assign_field(const vmf_schema_set *set,
	const field_assignment *item, assignments *entries, size_t path_offset,
	sp_diagnostic *diag)
{
	sp_span name = sp_get_span(item->location.key);
	const char *key = reinterpret_cast<const char *>(name.data);
	const vmf_message_schema *message = set->messages;
	const vmf_index_schema *index =
		vmf_schema_find_key(message, {key, name.size});
	vmf_index_info info = {};
	if (!index ||
		vmf_schema_index_info(set, message, index, &info) != VMF_OK)
		return sp_fail(diag, "VMF field %s is outside the layout", key);
	const char *type = sp_value_type(item->value);
	if (strcmp(type, field_type(info.kind)))
		return sp_fail(diag, "VMF field %s expects %s", key,
			field_type(info.kind));
	size_t depth = sp_get_count(item->location.occurrence);
	if (depth != index->repeat_code.count)
		return sp_fail(diag,
			"VMF field %s needs %zu occurrence indexes", key,
			index->repeat_code.count);
	vmf_author_field *field = entries->fields + entries->count;
	vmf_repeat_occurrence *occurrence =
		depth ? entries->paths + path_offset : nullptr;
	for (size_t i = 0; i < depth; ++i)
		occurrence[i] = {index->repeat_code.parts[i].id,
			sp_get_u64(sp_get_item(item->location.occurrence, i))};
	*field = {{0, message, index, {}, occurrence, depth}, info.kind, {}};
	pack_field(field, item->value);
	if (vmf_author_validate_field(set, field, nullptr) != VMF_OK)
		return sp_fail(
			diag, "VMF field %s has invalid value or address", key);
	for (size_t i = 0; i < entries->count; ++i) {
		const vmf_author_address &other = entries->fields[i].address;
		if (other.index != index)
			continue;
		bool same = true;
		for (size_t j = 0; j < depth; ++j)
			same &= other.path[j].occurrence ==
				occurrence[j].occurrence;
		if (same)
			return sp_fail(
				diag, "duplicate VMF field %s occurrence", key);
	}
	++entries->count;
	return SP_OK;
}

static sp_status assign_tuple(const vmf_schema_set *set, const sp_value *tuple,
	assignments *entries, sp_diagnostic *diag)
{
	size_t count = sp_get_count(tuple);
	const char *type = sp_value_type(tuple);
	if (!type || strcmp(type, "tuple") || count > SP_PORT_LIMIT)
		return sp_fail(diag, "invalid VMF field tuple");
	const field_assignment *items[SP_PORT_LIMIT];
	size_t fields = 0;
	size_t paths = 0;
	for (size_t i = 0; i < count; ++i) {
		const sp_value *entry = sp_get_item(tuple, i);
		if (!entry)
			continue;
		const auto *item = static_cast<const field_assignment *>(
			sp_get_object(entry, "field"));
		if (!item)
			return sp_fail(diag, "VMF payload expects field cards");
		items[fields++] = item;
		paths += sp_get_count(item->location.occurrence);
	}
	if (!fields)
		return SP_OK;
	entries->fields = static_cast<vmf_author_field *>(
		malloc(fields * sizeof(vmf_author_field)));
	if (paths)
		entries->paths = static_cast<vmf_repeat_occurrence *>(
			malloc(paths * sizeof(vmf_repeat_occurrence)));
	if (!entries->fields || (paths && !entries->paths))
		return SP_ERROR;
	size_t offset = 0;
	for (size_t i = 0; i < fields; ++i) {
		if (assign_field(set, items[i], entries, offset, diag) != SP_OK)
			return SP_ERROR;
		offset += sp_get_count(items[i]->location.occurrence);
	}
	return SP_OK;
}

struct payload_value {
	const sp_value *layout;
	const sp_value *tuple;
	assignments entries;
};

static void payload_destroy(void *object)
{
	auto *payload = static_cast<payload_value *>(object);
	clear_assignments(&payload->entries);
	sp_value_release(payload->tuple);
	sp_value_release(payload->layout);
	free(payload);
}

static sp_value *make_payload(
	const sp_value *layout, const sp_value *tuple, sp_diagnostic *diag)
{
	auto *payload =
		static_cast<payload_value *>(calloc(1, sizeof(payload_value)));
	if (!payload)
		return nullptr;
	payload->layout = sp_value_retain(layout);
	payload->tuple = sp_value_retain(tuple);
	if (layout && assign_tuple(layout_schema(layout), tuple,
			      &payload->entries, diag) != SP_OK) {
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
		emit, context, 0, make_payload(in[0], in[1], diag));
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
	sp_value *payload =
		fields ? make_payload(nullptr, fields, diag) : nullptr;
	sp_value_release(fields);
	yyjson_doc_free(doc);
	return payload;
}

static sp_status encode(const sp_value *const *in, sp_emit emit, void *context,
	sp_diagnostic *diag, vmf_envelope_version profile)
{
	const vmf_schema_set *set = layout_schema(in[0]);
	const auto *payload = static_cast<const payload_value *>(
		sp_get_object(in[1], "payload"));
	if (!set || !payload)
		return sp_fail(diag, "invalid VMF layout or payload object");
	vmf_author_options options = vmf_author_options_for_schemas(set);
	options.codec.profile = profile;
	vmf_message_header message = {};
	message.has_body = true;
	message.precedence = profile == VMF_ENVELOPE_C ? 2 : 0;
	vmf_status code = vmf_schema_message_id_for_profile(
		set, set->messages, profile, &message.id);
	if (code != VMF_OK)
		return sp_fail(diag, "VMF layout identity failed (%d)", code);
	vmf_header header = {};
	vmf_header_fields *fields =
		profile == VMF_ENVELOPE_C ? &header.c.fields : &header.d.fields;
	fields->messages = &message;
	fields->message_count = 1;
	vmf_envelope_event envelope = {static_cast<uint8_t>(profile), &header,
		vmf_header_layout(profile).size, VMF_LENGTH_UNKNOWN,
		VMF_LENGTH_UNKNOWN};
	assignments rebound = {};
	const assignments *entries = &payload->entries;
	sp_status status = SP_OK;
	/* Cached addresses borrow the layout they were bound against. */
	if (payload->layout != in[0]) {
		status = assign_tuple(set, payload->tuple, &rebound, diag);
		entries = &rebound;
	}
	vmf_author_result *result = nullptr;
	if (status == SP_OK) {
		vmf_author_error failure = {};
		code = vmf_author_encode(&options, &envelope, entries->fields,
			entries->count, nullptr, 0, &result, &failure);
		if (code != VMF_OK)
			status = sp_fail(diag, "VMF encode failed (%d)%s%.*s",
				code, failure.index ? " at " : "",
				failure.index ? static_cast<int>(
							failure.index->key.size)
					      : 0,
				failure.index ? failure.index->key.data : "");
	}
	if (status == SP_OK)
		status = sp_emit_owned(emit, context, 0,
			sp_make_octets(vmf_author_result_data(result),
				vmf_author_result_size(result)));
	vmf_author_result_destroy(result);
	clear_assignments(&rebound);
	return status;
}

static sp_status encode_c(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return encode(in, emit, context, diag, VMF_ENVELOPE_C);
}

static sp_status encode_d(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return encode(in, emit, context, diag, VMF_ENVELOPE_D);
}

struct decoded {
	yyjson_mut_doc *doc;
	yyjson_mut_val *root;
	yyjson_mut_val *fields;
	uint64_t occurrence[VMF_AUTHOR_ERROR_PATH_CAPACITY];
	size_t depth;
	uint8_t *chunk;
	size_t size;
	size_t bits;
};

static yyjson_mut_val *scalar(yyjson_mut_doc *doc, const vmf_event *event)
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
	default:
		return nullptr;
	}
}

static bool chunk_data(
	decoded *out, const vmf_event *event, yyjson_mut_val **value)
{
	const vmf_field *field = &event->as.field.value;
	const void *bytes;
	size_t size;
	bool last;
	switch (event->field_kind) {
	case VMF_FIELD_TEXT:
		bytes = field->text.data;
		size = field->text.size;
		last = field->text.last;
		break;
	case VMF_FIELD_OCTETS:
		bytes = field->octets.data;
		size = field->octets.size;
		last = field->octets.last;
		break;
	case VMF_FIELD_BITS:
		bytes = field->bits.data;
		size = (field->bits.bit_count + 7) / 8;
		last = field->bits.last;
		out->bits += field->bits.bit_count;
		break;
	default:
		return false;
	}
	if (size) {
		if (size > SP_VALUE_LIMIT - out->size)
			return false;
		auto *buffer = static_cast<uint8_t *>(
			realloc(out->chunk, out->size + size));
		if (!buffer)
			return false;
		out->chunk = buffer;
		memcpy(buffer + out->size, bytes, size);
		out->size += size;
	}
	if (!last)
		return true;
	yyjson_mut_doc *doc = out->doc;
	if (event->field_kind == VMF_FIELD_TEXT) {
		const char *text = reinterpret_cast<const char *>(out->chunk);
		*value = yyjson_mut_strncpy(doc, text ? text : "", out->size);
	} else if (event->field_kind == VMF_FIELD_OCTETS) {
		*value = sp_hex(doc, out->chunk, out->size);
	} else {
		*value = yyjson_mut_obj(doc);
		if (!yyjson_mut_obj_add_val(doc, *value, "hex",
			    sp_hex(doc, out->chunk, out->size)) ||
			!yyjson_mut_obj_add_uint(
				doc, *value, "count", out->bits))
			return false;
	}
	out->size = 0;
	out->bits = 0;
	return *value != nullptr;
}

static bool decoded_field(decoded *out, const vmf_event *event)
{
	yyjson_mut_doc *doc = out->doc;
	yyjson_mut_val *value = scalar(doc, event);
	if (!value && !chunk_data(out, event, &value))
		return false;
	if (!value)
		return true;
	yyjson_mut_val *entry = yyjson_mut_obj(doc);
	yyjson_mut_val *path = yyjson_mut_obj_add_arr(doc, entry, "occurrence");
	for (size_t i = 0; i < out->depth; ++i)
		if (!yyjson_mut_arr_add_uint(doc, path, out->occurrence[i]))
			return false;
	return yyjson_mut_obj_add_val(doc, entry, "key",
		       yyjson_mut_strncpy(doc, event->index->key.data,
			       event->index->key.size)) &&
	       yyjson_mut_obj_add_str(
		       doc, entry, "type", field_type(event->field_kind)) &&
	       yyjson_mut_obj_add_val(doc, entry, "value", value) &&
	       yyjson_mut_arr_append(out->fields, entry);
}

static bool decoded_event(decoded *out, const vmf_event *event)
{
	if (event->scope.kind == VMF_SCOPE_REPEAT_BODY) {
		if (event->kind == VMF_EVENT_GROUP_BEGIN) {
			if (out->depth == SP_COUNT(out->occurrence))
				return false;
			out->occurrence[out->depth++] = event->occurrence;
		} else if (event->kind == VMF_EVENT_GROUP_END && out->depth) {
			--out->depth;
		}
	}
	if (event->kind == VMF_EVENT_FIELD)
		return decoded_field(out, event);
	if (event->kind != VMF_EVENT_MESSAGE_BEGIN)
		return true;
	if (yyjson_mut_obj_get(out->root, "identity"))
		return false;
	auto *doc = out->doc;
	yyjson_mut_val *id = yyjson_mut_obj_add_obj(doc, out->root, "identity");
	const vmf_message_id *key = &event->as.message.id;
	return yyjson_mut_obj_add_uint(doc, id, "area", key->functional_area) &&
	       yyjson_mut_obj_add_uint(
		       doc, id, "number", key->message_number) &&
	       yyjson_mut_obj_add_uint(
		       doc, id, "umf", key->user_message_format) &&
	       (!key->subtype.present ||
		       yyjson_mut_obj_add_uint(
			       doc, id, "subtype", key->subtype.value)) &&
	       (!key->standard_version.present ||
		       yyjson_mut_obj_add_uint(doc, id, "version",
			       key->standard_version.value));
}

static sp_status decode(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *codec = static_cast<const decode_state *>(state);
	const vmf_schema_set *set = layout_schema(in[0]);
	if (!set)
		return sp_fail(diag, "invalid VMF layout object");
	vmf_options options = vmf_options_for_schemas(set);
	options.profile = codec->profile;
	sp_span bytes = sp_get_span(in[1]);
	vmf_decoder *reader = nullptr;
	vmf_status code = vmf_decoder_create(&options, &reader, nullptr);
	if (code == VMF_OK)
		code = vmf_decoder_begin_pdu(reader);
	decoded output = {};
	output.doc = yyjson_mut_doc_new(nullptr);
	output.root = output.doc ? yyjson_mut_obj(output.doc) : nullptr;
	yyjson_mut_doc_set_root(output.doc, output.root);
	output.fields =
		yyjson_mut_obj_add_arr(output.doc, output.root, "fields");
	vmf_input data = {bytes.data, bytes.size, 0, true};
	while (code == VMF_OK && output.fields) {
		vmf_event event = {};
		code = vmf_decoder_next(reader, &data, &event);
		if (code != VMF_OK)
			break;
		if (!decoded_event(&output, &event)) {
			code = VMF_INVALID_ARGUMENT;
			break;
		}
		if (event.kind == VMF_EVENT_PDU_END)
			break;
	}
	free(output.chunk);
	vmf_decoder_destroy(reader);
	if (code == VMF_OK && output.fields && data.used == bytes.size &&
		yyjson_mut_obj_get(output.root, "identity"))
		return sp_emit_owned(
			emit, context, 0, sp_json_from_mut(output.doc));
	yyjson_mut_doc_free(output.doc);
	return sp_fail(
		diag, "VMF decode failed (%d) at byte %zu", code, data.used);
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
static const sp_port data[] = {{"data", "octets", 0}};
static const sp_port json[] = {{"value", "json", 0}};
static const sp_port generic_value[] = {{"value", "$type", SP_OPTIONAL}};
static const sp_port bool_value[] = {{"value", "bool", SP_OPTIONAL}};
static const sp_port u64_value[] = {{"value", "u64", SP_OPTIONAL}};
static const sp_port i64_value[] = {{"value", "i64", SP_OPTIONAL}};
static const sp_port text_value[] = {{"value", "text", SP_OPTIONAL}};
static const sp_port bits_value[] = {{"value", "bits", SP_OPTIONAL}};
static const sp_port octets_value[] = {{"value", "octets", SP_OPTIONAL}};
static const sp_port assembly[] = {
	{"layout", "layout", 0}, {"fields", "tuple", 0}};
static const sp_port encode_in[] = {
	{"layout", "layout", 0}, {"payload", "payload", 0}};
static const sp_port decode_in[] = {
	{"layout", "layout", 0}, {"data", "octets", 0}};
static const sp_action actions[] = {
	{"vmf.layout", "VMF Layout", nullptr, 0, layout, 1, layout_settings,
		SP_COUNT(layout_settings), SP_STARTUP, layout_prepare, nullptr,
		layout_value, layout_destroy},
	{"vmf.field", "VMF Field", generic_value, 1, field, 1,
		legacy_field_settings, SP_COUNT(legacy_field_settings), 0,
		field_prepare, nullptr, field_value, field_destroy},
	{"vmf.field.bool", "Boolean Field", bool_value, 1, field, 1,
		field_settings, SP_COUNT(field_settings), 0, field_prepare,
		nullptr, field_value, field_destroy},
	{"vmf.field.u64", "Unsigned Integer Field", u64_value, 1, field, 1,
		field_settings, SP_COUNT(field_settings), 0, field_prepare,
		nullptr, field_value, field_destroy},
	{"vmf.field.i64", "Signed Integer Field", i64_value, 1, field, 1,
		field_settings, SP_COUNT(field_settings), 0, field_prepare,
		nullptr, field_value, field_destroy},
	{"vmf.field.text", "Text Field", text_value, 1, field, 1,
		field_settings, SP_COUNT(field_settings), 0, field_prepare,
		nullptr, field_value, field_destroy},
	{"vmf.field.bits", "Bit Field", bits_value, 1, field, 1,
		field_settings, SP_COUNT(field_settings), 0, field_prepare,
		nullptr, field_value, field_destroy},
	{"vmf.field.octets", "Octet Field", octets_value, 1, field, 1,
		field_settings, SP_COUNT(field_settings), 0, field_prepare,
		nullptr, field_value, field_destroy},
	{"vmf.payload", "Assemble VMF payload", assembly, 2, payload, 1,
		nullptr, 0, 0, codec_prepare, nullptr, assemble, nullptr},
	{"vmf.encode-c", "Encode VMF C", encode_in, 2, data, 1, nullptr, 0, 0,
		codec_prepare, nullptr, encode_c, nullptr},
	{"vmf.encode-d", "Encode VMF D", encode_in, 2, data, 1, nullptr, 0, 0,
		codec_prepare, nullptr, encode_d, nullptr},
	{"vmf.decode", "Decode VMF", decode_in, 2, json, 1, profile, 1, 0,
		decode_prepare, nullptr, decode, free}};

bool sp_vmf_requires_layout(const sp_action *action)
{
	return action->prepare == codec_prepare ||
	       action->prepare == decode_prepare;
}

sp_status sp_vmf_register(const sp_host_v3 *host)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_type)
		return SP_ERROR;
	const sp_type_descriptor *const types[] = {
		&layout_type, &field_type_descriptor, &payload_type};
	for (const sp_type_descriptor *type : types)
		if (host->add_type(host->context, type) != SP_OK)
			return SP_ERROR;
	return sp_register(host, actions, SP_COUNT(actions));
}
