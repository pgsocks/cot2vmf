#include "internal.h"

#include <stdlib.h>
#include <string.h>
#include <vmf/author.h>
#include <vmf/schema_json.h>

static const vmf_envelope_version profiles[] = {VMF_ENVELOPE_C, VMF_ENVELOPE_D};

static sp_status load_schema(
	sp_value value, vmf_schema_json_document **out, sp_diagnostic *diag)
{
	if (!value.data)
		return sp_fail(diag, "layout must bind at startup");
	vmf_schema_json_options options = vmf_schema_json_default_options();
	vmf_schema_json_error error = {};
	vmf_status status = vmf_schema_json_load(
		value.data, value.size, &options, out, &error);
	if (status != VMF_OK)
		return sp_fail(
			diag, "VMF layout %s: %s", error.path, error.message);
	const vmf_schema_set *set = vmf_schema_json_schemas(*out);
	if (set->message_count != 1)
		return sp_fail(diag, "layout needs exactly one message");
	for (vmf_envelope_version profile : profiles) {
		vmf_error detail = {};
		if (vmf_schema_set_validate_for_profile(set, profile,
			    &options.limits, nullptr, &detail) != VMF_OK)
			return sp_fail(diag,
				"VMF profile %s rejected layout (%d)",
				profile == VMF_ENVELOPE_C ? "C" : "D",
				detail.status);
	}
	return SP_OK;
}

struct layout_state {
	char *schema;
	size_t size;
};

static sp_status layout_prepare(void **state, sp_value settings,
	const sp_value *, size_t, sp_diagnostic *diag)
{
	auto *layout =
		static_cast<layout_state *>(calloc(1, sizeof(layout_state)));
	if (!layout)
		return SP_ERROR;
	*state = layout;
	yyjson_doc *input = sp_parse(settings);
	yyjson_val *source = yyjson_doc_get_root(input);
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : nullptr;
	yyjson_mut_doc_set_root(doc, root);
	yyjson_mut_val *messages =
		yyjson_mut_obj_add_arr(doc, root, "messages");
	yyjson_mut_val *message = yyjson_mut_obj(doc);
	bool ok = yyjson_mut_obj_add_str(doc, root, "format", "vmf-schema/1") &&
		  yyjson_mut_arr_append(messages, message);
	size_t i, count;
	yyjson_val *key, *val;
	yyjson_obj_foreach(source, i, count, key, val)
	{
		yyjson_mut_val *target =
			yyjson_equals_str(key, "message_standard") ? root
								   : message;
		ok = ok &&
		     yyjson_mut_obj_add(target, yyjson_val_mut_copy(doc, key),
			     yyjson_val_mut_copy(doc, val));
	}
	if (ok)
		layout->schema = yyjson_mut_write(doc, 0, &layout->size);
	yyjson_mut_doc_free(doc);
	yyjson_doc_free(input);
	vmf_schema_json_document *compiled = nullptr;
	sp_status status = load_schema(
		{"layout", layout->schema, layout->size}, &compiled, diag);
	vmf_schema_json_destroy(compiled);
	return status;
}

static void layout_destroy(void *state)
{
	auto *layout = static_cast<layout_state *>(state);
	free(layout->schema);
	free(layout);
}

static sp_status layout_value(void *state, uint64_t, const sp_value *, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	const auto *layout = static_cast<const layout_state *>(state);
	return emit(context, 0, {"layout", layout->schema, layout->size});
}

struct field_state {
	yyjson_doc *settings;
};

static sp_status field_prepare(void **state, sp_value settings,
	const sp_value *, size_t, sp_diagnostic *diag)
{
	auto *field =
		static_cast<field_state *>(calloc(1, sizeof(field_state)));
	if (!field)
		return SP_ERROR;
	*state = field;
	field->settings = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(field->settings);
	const char *key = sp_string(yyjson_obj_get(root, "key"));
	if (!key || !*key ||
		yyjson_arr_size(yyjson_obj_get(root, "occurrence")) >
			VMF_AUTHOR_ERROR_PATH_CAPACITY)
		return sp_fail(diag, "invalid field key or occurrence");
	return SP_OK;
}

static void field_destroy(void *state)
{
	auto *field = static_cast<field_state *>(state);
	yyjson_doc_free(field->settings);
	free(field);
}

static sp_status field_value(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	if (!in[0].data)
		return SP_OK;
	auto *field = static_cast<field_state *>(state);
	yyjson_mut_doc *doc = yyjson_doc_mut_copy(field->settings, nullptr);
	yyjson_doc *value = sp_parse(in[0]);
	if (!doc ||
		!yyjson_mut_obj_add_val(doc, yyjson_mut_doc_get_root(doc),
			"value",
			yyjson_val_mut_copy(doc, yyjson_doc_get_root(value)))) {
		yyjson_mut_doc_free(doc);
		yyjson_doc_free(value);
		return SP_ERROR;
	}
	yyjson_doc_free(value);
	return sp_emit_mut(emit, context, 0, "field", doc);
}

struct codec_state {
	vmf_schema_json_document *document;
	vmf_envelope_version profile;
};

static sp_status codec_prepare(
	void **state, sp_value, const sp_value *in, size_t, sp_diagnostic *diag)
{
	auto *codec =
		static_cast<codec_state *>(calloc(1, sizeof(codec_state)));
	if (!codec)
		return SP_ERROR;
	*state = codec;
	return load_schema(in[0], &codec->document, diag);
}

static sp_status decode_prepare(void **state, sp_value settings,
	const sp_value *in, size_t count, sp_diagnostic *diag)
{
	if (codec_prepare(state, settings, in, count, diag) != SP_OK)
		return SP_ERROR;
	auto *codec = static_cast<codec_state *>(*state);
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

static void codec_destroy(void *state)
{
	auto *codec = static_cast<codec_state *>(state);
	vmf_schema_json_destroy(codec->document);
	free(codec);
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
	vmf_author_field fields[SP_PORT_LIMIT];
	vmf_repeat_occurrence paths[SP_PORT_LIMIT]
				   [VMF_AUTHOR_ERROR_PATH_CAPACITY];
	uint8_t *bytes[SP_PORT_LIMIT];
	size_t count;
};

static void assign_clear(assignments *entries)
{
	for (size_t i = 0; i < entries->count; ++i)
		free(entries->bytes[i]);
}

static bool pack_field(
	vmf_author_field *field, yyjson_val *value, uint8_t **storage)
{
	size_t size, bits;
	switch (field->kind) {
	case VMF_FIELD_BOOL:
		field->value.boolean = {yyjson_get_bool(value)};
		break;
	case VMF_FIELD_UNSIGNED:
		field->value.unsigned_integer = {yyjson_get_uint(value)};
		break;
	case VMF_FIELD_SIGNED:
		field->value.signed_integer = {yyjson_get_sint(value)};
		break;
	case VMF_FIELD_ENUM:
		field->value.enumeration = {yyjson_get_uint(value)};
		break;
	case VMF_FIELD_SCALED:
		field->value.scaled = {yyjson_get_uint(value)};
		break;
	case VMF_FIELD_TEXT:
		field->value.text = {
			yyjson_get_str(value), yyjson_get_len(value), true};
		break;
	case VMF_FIELD_OCTETS:
	case VMF_FIELD_BITS:
		if (!sp_unpack(field_type(field->kind), value, storage, &size,
			    &bits))
			return false;
		if (field->kind == VMF_FIELD_OCTETS)
			field->value.octets = {*storage, size, true};
		else
			field->value.bits = {*storage, bits, true};
		break;
	}
	return true;
}

static sp_status assign_field(const vmf_schema_set *set, yyjson_val *item,
	assignments *entries, sp_diagnostic *diag)
{
	const char *key = sp_string(yyjson_obj_get(item, "key"));
	const char *type = sp_string(yyjson_obj_get(item, "type"));
	yyjson_val *value = yyjson_obj_get(item, "value");
	yyjson_val *path = yyjson_obj_get(item, "occurrence");
	if (!key || !type || !value || (path && !sp_literal("u64[]", path)))
		return sp_fail(diag, "invalid VMF field assignment");
	const vmf_message_schema *message = set->messages;
	const vmf_index_schema *index =
		vmf_schema_find_key(message, {key, strlen(key)});
	vmf_index_info info = {};
	if (!index ||
		vmf_schema_index_info(set, message, index, &info) != VMF_OK)
		return sp_fail(diag, "VMF field %s is outside the layout", key);
	if (strcmp(type, field_type(info.kind)) || !sp_literal(type, value))
		return sp_fail(diag, "VMF field %s expects %s", key,
			field_type(info.kind));
	size_t depth = yyjson_arr_size(path);
	if (depth != index->repeat_code.count ||
		depth > VMF_AUTHOR_ERROR_PATH_CAPACITY)
		return sp_fail(diag,
			"VMF field %s needs %zu occurrence indexes", key,
			index->repeat_code.count);
	size_t n = entries->count++;
	vmf_author_field *field = entries->fields + n;
	auto *occurrence = entries->paths[n];
	for (size_t i = 0; i < depth; ++i)
		occurrence[i] = {index->repeat_code.parts[i].id,
			yyjson_get_uint(yyjson_arr_get(path, i))};
	field->address = {
		0, message, index, {}, depth ? occurrence : nullptr, depth};
	field->kind = info.kind;
	if (!pack_field(field, value, entries->bytes + n) ||
		vmf_author_validate_field(set, field, nullptr) != VMF_OK)
		return sp_fail(
			diag, "VMF field %s has invalid value or address", key);
	for (size_t i = 0; i < n; ++i) {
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
	return SP_OK;
}

static sp_status assign_tuple(const vmf_schema_set *set, yyjson_val *tuple,
	assignments *entries, sp_diagnostic *diag)
{
	if (!yyjson_is_arr(tuple) || yyjson_arr_size(tuple) > SP_PORT_LIMIT)
		return sp_fail(diag, "invalid VMF field tuple");
	size_t i, count;
	yyjson_val *entry;
	yyjson_arr_foreach(tuple, i, count, entry)
	{
		if (yyjson_is_null(entry))
			continue;
		const char *type = sp_string(yyjson_obj_get(entry, "type"));
		if (!type || strcmp(type, "field"))
			return sp_fail(diag, "VMF payload expects field cards");
		if (assign_field(set, yyjson_obj_get(entry, "value"), entries,
			    diag) != SP_OK)
			return SP_ERROR;
	}
	return SP_OK;
}

static sp_status assemble(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *codec = static_cast<codec_state *>(state);
	const vmf_schema_set *set = vmf_schema_json_schemas(codec->document);
	yyjson_doc *input = sp_parse(in[1]);
	yyjson_val *tuple = yyjson_doc_get_root(input);
	assignments entries = {};
	sp_status status = assign_tuple(set, tuple, &entries, diag);
	assign_clear(&entries);
	if (status == SP_OK) {
		yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
		yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : nullptr;
		yyjson_mut_doc_set_root(doc, root);
		if (yyjson_mut_obj_add_val(doc, root, "fields",
			    yyjson_val_mut_copy(doc, tuple)))
			status = sp_emit_mut(emit, context, 0, "payload", doc);
		else {
			yyjson_mut_doc_free(doc);
			status = SP_ERROR;
		}
	}
	yyjson_doc_free(input);
	return status;
}

static sp_status encode(void *state, const sp_value *in, sp_emit emit,
	void *context, sp_diagnostic *diag, vmf_envelope_version profile)
{
	auto *codec = static_cast<codec_state *>(state);
	const vmf_schema_set *set = vmf_schema_json_schemas(codec->document);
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
	yyjson_doc *input = sp_parse(in[1]);
	assignments entries = {};
	sp_status status = assign_tuple(set,
		yyjson_obj_get(yyjson_doc_get_root(input), "fields"), &entries,
		diag);
	vmf_author_result *result = nullptr;
	if (status == SP_OK) {
		vmf_author_error failure = {};
		code = vmf_author_encode(&options, &envelope, entries.fields,
			entries.count, nullptr, 0, &result, &failure);
		if (code != VMF_OK)
			status = sp_fail(diag, "VMF encode failed (%d)%s%.*s",
				code, failure.index ? " at " : "",
				failure.index ? static_cast<int>(
							failure.index->key.size)
					      : 0,
				failure.index ? failure.index->key.data : "");
	}
	if (status == SP_OK) {
		yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
		if (!doc) {
			status = SP_ERROR;
		} else {
			yyjson_mut_doc_set_root(
				doc, sp_hex(doc, vmf_author_result_data(result),
					     vmf_author_result_size(result)));
			status = sp_emit_mut(emit, context, 0, "octets", doc);
		}
	}
	vmf_author_result_destroy(result);
	assign_clear(&entries);
	yyjson_doc_free(input);
	return status;
}

static sp_status encode_c(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return encode(state, in, emit, context, diag, VMF_ENVELOPE_C);
}

static sp_status encode_d(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return encode(state, in, emit, context, diag, VMF_ENVELOPE_D);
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

static sp_status decode(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *codec = static_cast<const codec_state *>(state);
	const vmf_schema_set *set = vmf_schema_json_schemas(codec->document);
	vmf_options options = vmf_options_for_schemas(set);
	options.profile = codec->profile;
	yyjson_doc *input = sp_parse(in[1]);
	uint8_t *bytes;
	size_t size;
	bool valid = sp_unhex(yyjson_doc_get_root(input), &bytes, &size);
	yyjson_doc_free(input);
	if (!valid)
		return sp_fail(diag, "invalid VMF octets");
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
	vmf_input data = {bytes, size, 0, true};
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
	free(bytes);
	vmf_decoder_destroy(reader);
	if (code == VMF_OK && output.fields && data.used == size &&
		yyjson_mut_obj_get(output.root, "identity"))
		return sp_emit_mut(emit, context, 0, "json", output.doc);
	yyjson_mut_doc_free(output.doc);
	return sp_fail(
		diag, "VMF decode failed (%d) at byte %zu", code, data.used);
}

static const sp_setting layout_settings[] = {{"message_number", "text", 1},
	{"message_standard", "text", 1}, {"elements", "json", 1},
	{"subtype", "u64", 0}};
static const sp_setting field_settings[] = {
	{"key", "text", 1}, {"type", "text", 1}, {"occurrence", "u64[]", 0}};
static const sp_setting profile[] = {{"profile", "text", 1}};
static const sp_port layout[] = {{"layout", "layout", 0}};
static const sp_port field[] = {{"field", "field", 0}};
static const sp_port payload[] = {{"payload", "payload", 0}};
static const sp_port data[] = {{"data", "octets", 0}};
static const sp_port json[] = {{"value", "json", 0}};
static const sp_port value[] = {{"value", "$type", SP_OPTIONAL}};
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
	{"vmf.field", "VMF Field", value, 1, field, 1, field_settings,
		SP_COUNT(field_settings), 0, field_prepare, nullptr,
		field_value, field_destroy},
	{"vmf.payload", "Assemble VMF payload", assembly, 2, payload, 1,
		nullptr, 0, 0, codec_prepare, nullptr, assemble, codec_destroy},
	{"vmf.encode-c", "Encode VMF C", encode_in, 2, data, 1, nullptr, 0, 0,
		codec_prepare, nullptr, encode_c, codec_destroy},
	{"vmf.encode-d", "Encode VMF D", encode_in, 2, data, 1, nullptr, 0, 0,
		codec_prepare, nullptr, encode_d, codec_destroy},
	{"vmf.decode", "Decode VMF", decode_in, 2, json, 1, profile, 1, 0,
		decode_prepare, nullptr, decode, codec_destroy}};

sp_status sp_vmf_register(const sp_host_v1 *host)
{
	return sp_register(host, actions, SP_COUNT(actions));
}
