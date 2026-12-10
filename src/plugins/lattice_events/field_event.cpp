#include "field_event.h"

#include "plugin_support.h"

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <google/protobuf/unknown_field_set.h>

#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <string>

namespace em = anduril::entitymanager::v1;
using google::protobuf::Descriptor;
using google::protobuf::FieldDescriptor;
using google::protobuf::Message;
using google::protobuf::Reflection;

static const sp_type_descriptor field_type = {
	"lattice.field_event", SP_LITERAL_NONE, nullptr};
static const sp_type_memory field_memory = {
	sizeof(lattice_field_value), alignof(lattice_field_value)};

struct walk_frame {
	const Message *message;
	walk_frame *parent;
	uint64_t id;
	uint64_t parent_id;
	uint32_t field_number;
	int64_t repeated_index;
	int next_field;
	int next_item;
	size_t part_offset;
	bool began;
};

struct lattice_field_walk {
	sp_backing *backing;
	walk_frame *frame;
	uint64_t root_id;
	bool fixed_classes;
};

static uint64_t message_sequence;

static bool next_message_id(uint64_t *out)
{
	uint64_t current = __atomic_load_n(&message_sequence, __ATOMIC_RELAXED);
	for (unsigned attempt = 0; attempt < 32; ++attempt) {
		if (current == UINT64_MAX)
			return false;
		uint64_t next = current + 1;
		if (__atomic_compare_exchange_n(&message_sequence, &current, next,
				false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			*out = next;
			return true;
		}
	}
	return false;
}

static void destroy_message(void *data)
{
	delete static_cast<em::EntityEvent *>(data);
}

static walk_frame *make_frame(const Message *message, walk_frame *parent,
	uint64_t id, uint32_t field_number, int64_t repeated_index)
{
	auto *frame = static_cast<walk_frame *>(calloc(1, sizeof(walk_frame)));
	if (!frame)
		return nullptr;
	frame->message = message;
	frame->parent = parent;
	frame->id = id;
	frame->parent_id = parent ? parent->id : 0;
	frame->field_number = field_number;
	frame->repeated_index = repeated_index;
	return frame;
}

lattice_field_walk *lattice_field_walk_create(em::EntityEvent *event,
	bool fixed_classes, sp_diagnostic *diag)
{
	uint64_t root_id;
	if (!event || !next_message_id(&root_id)) {
		sp_fail(diag, "could not assign Lattice message identifier");
		return nullptr;
	}
	auto *walk = static_cast<lattice_field_walk *>(
		calloc(1, sizeof(lattice_field_walk)));
	if (!walk) {
		sp_fail(diag, "could not allocate Lattice traversal");
		return nullptr;
	}
	walk->frame = make_frame(event, nullptr, root_id, 0, -1);
	if (!walk->frame) {
		free(walk);
		sp_fail(diag, "could not allocate Lattice traversal frame");
		return nullptr;
	}
	walk->backing = fixed_classes ?
		sp_backing_create_class(event, destroy_message, 0) :
		sp_backing_create(event, destroy_message);
	if (!walk->backing) {
		free(walk->frame);
		free(walk);
		sp_fail(diag, "could not allocate Lattice shared backing");
		return nullptr;
	}
	walk->root_id = root_id;
	walk->fixed_classes = fixed_classes;
	return walk;
}

void lattice_field_walk_destroy(lattice_field_walk *walk)
{
	if (!walk)
		return;
	while (walk->frame) {
		walk_frame *parent = walk->frame->parent;
		free(walk->frame);
		walk->frame = parent;
	}
	sp_backing_release(walk->backing);
	free(walk);
}

static sp_status make_event(lattice_field_walk *walk,
	const lattice_field_value &payload, sp_value **output, sp_diagnostic *diag)
{
	*output = walk->fixed_classes ?
		sp_make_backed_object_class(&field_type, &field_memory, &payload,
			walk->backing, 1) :
		sp_make_backed_object(&field_type, &field_memory, &payload,
			walk->backing);
	return *output ? SP_OK : sp_fail(diag,
		"could not allocate Lattice field event");
}

static lattice_field_value base_event(const lattice_field_walk *walk,
	const walk_frame *frame, lattice_field_kind kind)
{
	lattice_field_value payload = {};
	payload.root_id = walk->root_id;
	payload.message_id = frame->id;
	payload.parent_id = frame->parent_id;
	payload.repeated_index = frame->repeated_index;
	payload.field_number = frame->field_number;
	if (frame->field_number)
		payload.protobuf_type = FieldDescriptor::TYPE_MESSAGE;
	payload.kind = kind;
	return payload;
}

static bool field_present(const Message &message, const Reflection &reflection,
	const FieldDescriptor *field, int index)
{
	if (field->is_repeated())
		return index < reflection.FieldSize(message, field);
	return index == 0 && (!field->has_presence() ||
		reflection.HasField(message, field));
}

static void advance_field(walk_frame *frame, const FieldDescriptor *field)
{
	frame->part_offset = 0;
	if (field->is_repeated())
		++frame->next_item;
	else {
		++frame->next_field;
		frame->next_item = 0;
	}
}

static sp_status emit_scalar(lattice_field_walk *walk, walk_frame *frame,
	const Reflection &reflection, const FieldDescriptor *field,
	sp_value **output, sp_diagnostic *diag)
{
	lattice_field_value payload = base_event(walk, frame,
		LATTICE_FIELD_VALUE);
	payload.field_number = field->number();
	payload.protobuf_type = field->type();
	payload.repeated_index = field->is_repeated() ? frame->next_item : -1;
	const Message &message = *frame->message;
	const int index = frame->next_item;
	const bool repeated = field->is_repeated();
	switch (field->cpp_type()) {
	case FieldDescriptor::CPPTYPE_INT32:
		payload.scalar.signed_value = repeated ?
			reflection.GetRepeatedInt32(message, field, index) :
			reflection.GetInt32(message, field);
		break;
	case FieldDescriptor::CPPTYPE_INT64:
		payload.scalar.signed_value = repeated ?
			reflection.GetRepeatedInt64(message, field, index) :
			reflection.GetInt64(message, field);
		break;
	case FieldDescriptor::CPPTYPE_UINT32:
		payload.scalar.unsigned_value = repeated ?
			reflection.GetRepeatedUInt32(message, field, index) :
			reflection.GetUInt32(message, field);
		break;
	case FieldDescriptor::CPPTYPE_UINT64:
		payload.scalar.unsigned_value = repeated ?
			reflection.GetRepeatedUInt64(message, field, index) :
			reflection.GetUInt64(message, field);
		break;
	case FieldDescriptor::CPPTYPE_DOUBLE: {
		double value = repeated ?
			reflection.GetRepeatedDouble(message, field, index) :
			reflection.GetDouble(message, field);
		payload.scalar.real_value = value;
		memcpy(&payload.real_bits, &value, sizeof(value));
		break;
	}
	case FieldDescriptor::CPPTYPE_FLOAT: {
		float value = repeated ?
			reflection.GetRepeatedFloat(message, field, index) :
			reflection.GetFloat(message, field);
		uint32_t bits;
		memcpy(&bits, &value, sizeof(value));
		payload.scalar.real_value = value;
		payload.real_bits = bits;
		break;
	}
	case FieldDescriptor::CPPTYPE_BOOL:
		payload.scalar.boolean = repeated ?
			reflection.GetRepeatedBool(message, field, index) :
			reflection.GetBool(message, field);
		break;
	case FieldDescriptor::CPPTYPE_ENUM:
		payload.scalar.signed_value = repeated ?
			reflection.GetRepeatedEnumValue(message, field, index) :
			reflection.GetEnumValue(message, field);
		break;
	case FieldDescriptor::CPPTYPE_STRING: {
		std::string temporary;
		const std::string &value = repeated ?
			reflection.GetRepeatedStringReference(message, field,
				index, &temporary) :
			reflection.GetStringReference(message, field, &temporary);
		size_t remaining = value.size() - frame->part_offset;
		size_t size = remaining < LATTICE_FIELD_PART_BYTES ?
			remaining : LATTICE_FIELD_PART_BYTES;
		payload.kind = LATTICE_FIELD_PART;
		payload.total_bytes = value.size();
		payload.part_offset = frame->part_offset;
		payload.part_size = size;
		memcpy(payload.part, value.data() + frame->part_offset, size);
		sp_status result = make_event(walk, payload, output, diag);
		if (result != SP_OK)
			return result;
		frame->part_offset += size;
		if (frame->part_offset == value.size())
			advance_field(frame, field);
		return SP_OK;
	}
	case FieldDescriptor::CPPTYPE_MESSAGE:
		return sp_fail(diag, "unexpected Lattice message field");
	}
	sp_status result = make_event(walk, payload, output, diag);
	if (result == SP_OK)
		advance_field(frame, field);
	return result;
}

sp_status lattice_field_walk_next(lattice_field_walk *walk, sp_value **output,
	sp_diagnostic *diag)
{
	*output = nullptr;
	walk_frame *frame = walk->frame;
	if (!frame)
		return SP_END;
	const Reflection *reflection = frame->message->GetReflection();
	if (!frame->began) {
		if (reflection->GetUnknownFields(*frame->message).field_count())
			return sp_fail(diag,
				"Lattice message has unsupported unknown fields");
		lattice_field_value payload = base_event(walk, frame,
			LATTICE_MESSAGE_BEGIN);
		sp_status result = make_event(walk, payload, output, diag);
		if (result == SP_OK)
			frame->began = true;
		return result;
	}
	const Descriptor *descriptor = frame->message->GetDescriptor();
	if (frame->next_field == descriptor->field_count()) {
		lattice_field_value payload = base_event(walk, frame,
			LATTICE_MESSAGE_END);
		sp_status result = make_event(walk, payload, output, diag);
		if (result == SP_OK) {
			walk->frame = frame->parent;
			free(frame);
		}
		return result;
	}
	const FieldDescriptor *field = descriptor->field(frame->next_field);
	if (!field_present(*frame->message, *reflection, field,
		frame->next_item)) {
		++frame->next_field;
		frame->next_item = 0;
		return SP_IDLE;
	}
	if (field->cpp_type() != FieldDescriptor::CPPTYPE_MESSAGE)
		return emit_scalar(walk, frame, *reflection, field, output, diag);
	uint64_t child_id;
	if (!next_message_id(&child_id))
		return sp_fail(diag, "could not assign Lattice message identifier");
	const int index = frame->next_item;
	const Message &child = field->is_repeated() ?
		reflection->GetRepeatedMessage(*frame->message, field, index) :
		reflection->GetMessage(*frame->message, field);
	walk_frame *next = make_frame(&child, frame, child_id,
		field->number(), field->is_repeated() ? index : -1);
	if (!next)
		return sp_fail(diag, "could not allocate Lattice traversal frame");
	advance_field(frame, field);
	walk->frame = next;
	return SP_IDLE;
}

size_t lattice_field_event_size()
{
	return sizeof(lattice_field_value);
}

sp_status lattice_field_walk_abort(lattice_field_walk *walk, sp_value **output,
	sp_diagnostic *diag)
{
	if (!walk || !walk->frame ||
		(!walk->frame->parent && !walk->frame->began))
		return sp_fail(diag, "no active Lattice traversal to abort");
	lattice_field_value payload = base_event(walk, walk->frame,
		LATTICE_MESSAGE_ABORT);
	return make_event(walk, payload, output, diag);
}


static sp_status emit_owned(sp_emit emit, void *context, size_t port,
	sp_value *value)
{
	if (!value)
		return SP_ERROR;
	sp_status status = emit(context, port, value);
	sp_value_release(value);
	return status;
}

static sp_status field_info(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *field = static_cast<const lattice_field_value *>(
		sp_get_object(inputs[0], field_type.name));
	if (!field)
		return sp_fail(diag, "invalid Lattice field event");
	if (field->part_size > sizeof(field->part))
		return sp_fail(diag, "invalid Lattice field part size");
	if (emit_owned(emit, context, 0,
		    sp_make_u64_class(field->root_id, 0)) != SP_OK ||
		emit_owned(emit, context, 1,
			sp_make_u64_class(field->message_id, 0)) != SP_OK ||
		emit_owned(emit, context, 2,
			sp_make_u64_class(field->parent_id, 0)) != SP_OK ||
		emit_owned(emit, context, 3,
			sp_make_u64_class(field->field_number, 0)) != SP_OK ||
		emit_owned(emit, context, 4,
			sp_make_u64_class(field->kind, 0)) != SP_OK ||
		emit_owned(emit, context, 5,
			sp_make_u64_class(field->protobuf_type, 0)) != SP_OK ||
		emit_owned(emit, context, 6,
			sp_make_i64_class(field->repeated_index, 0)) != SP_OK ||
		emit_owned(emit, context, 7,
			sp_make_u64_class(field->part_offset, 0)) != SP_OK ||
		emit_owned(emit, context, 8,
			sp_make_u64_class(field->total_bytes, 0)) != SP_OK)
		return sp_fail(diag, "could not emit Lattice field metadata");
	if (field->kind == LATTICE_FIELD_PART)
		return emit_owned(emit, context, 9,
			sp_make_octets_class(field->part, field->part_size, 1));
	if (field->kind != LATTICE_FIELD_VALUE)
		return SP_OK;
	switch (field->protobuf_type) {
	case FieldDescriptor::TYPE_INT32:
	case FieldDescriptor::TYPE_INT64:
	case FieldDescriptor::TYPE_SINT32:
	case FieldDescriptor::TYPE_SINT64:
	case FieldDescriptor::TYPE_SFIXED32:
	case FieldDescriptor::TYPE_SFIXED64:
	case FieldDescriptor::TYPE_ENUM:
		return emit_owned(emit, context, 10,
			sp_make_i64_class(field->scalar.signed_value, 0));
	case FieldDescriptor::TYPE_UINT32:
	case FieldDescriptor::TYPE_UINT64:
	case FieldDescriptor::TYPE_FIXED32:
	case FieldDescriptor::TYPE_FIXED64:
		return emit_owned(emit, context, 11,
			sp_make_u64_class(field->scalar.unsigned_value, 0));
	case FieldDescriptor::TYPE_FLOAT:
	case FieldDescriptor::TYPE_DOUBLE:
		if (emit_owned(emit, context, 14,
			    sp_make_u64_class(field->real_bits, 0)) != SP_OK)
			return SP_ERROR;
		if (!isfinite(field->scalar.real_value))
			return SP_OK;
		return emit_owned(emit, context, 12,
			sp_make_f64_class(field->scalar.real_value, 0));
	case FieldDescriptor::TYPE_BOOL:
		return emit_owned(emit, context, 13,
			sp_make_bool_class(field->scalar.boolean, 0));
	default:
		return sp_fail(diag, "unsupported Lattice field type");
	}
}

struct path_state {
	size_t count;
	size_t matched;
	size_t mismatched;
	uint64_t current;
	uint64_t root;
};

static sp_status path_prepare(void **out, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	const char *path = sp_string(yyjson_obj_get(yyjson_doc_get_root(doc),
		"path"));
	if (!path || !*path) {
		yyjson_doc_free(doc);
		return sp_fail(diag, "Lattice field path is required");
	}
	size_t length = strlen(path);
	if (length > (SIZE_MAX - sizeof(path_state)) / sizeof(uint32_t)) {
		yyjson_doc_free(doc);
		return sp_fail(diag, "Lattice field path is too long");
	}
	auto *state = static_cast<path_state *>(sp_allocate_class(0,
		sizeof(path_state) + length * sizeof(uint32_t)));
	if (!state) {
		yyjson_doc_free(doc);
		return sp_fail(diag, "could not allocate Lattice field path");
	}
	*state = {};
	*out = state;
	auto *numbers = reinterpret_cast<uint32_t *>(state + 1);
	const Descriptor *descriptor = em::EntityEvent::descriptor();
	const char *start = path;
	for (const char *next = path;; ++next) {
		if (*next && *next != '.')
			continue;
		size_t length = static_cast<size_t>(next - start);
		const FieldDescriptor *field = nullptr;
		for (int i = 0; i < descriptor->field_count(); ++i) {
			const FieldDescriptor *candidate = descriptor->field(i);
			if (candidate->name().size() == length &&
				!memcmp(candidate->name().data(), start, length)) {
				field = candidate;
				break;
			}
		}
		if (!field ||
			(*next && field->cpp_type() != FieldDescriptor::CPPTYPE_MESSAGE)) {
			yyjson_doc_free(doc);
			return sp_fail(diag, "invalid Lattice schema field path");
		}
		numbers[state->count++] = field->number();
		if (!*next)
			break;
		descriptor = field->message_type();
		start = next + 1;
	}
	yyjson_doc_free(doc);
	return SP_OK;
}

static void path_destroy(void *state)
{
	sp_deallocate(state);
}

static sp_status path_filter(void *data, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	auto *state = static_cast<path_state *>(data);
	const auto *field = static_cast<const lattice_field_value *>(
		sp_get_object(inputs[0], field_type.name));
	if (!field)
		return sp_fail(diag, "invalid Lattice field event");
	const auto *path = reinterpret_cast<const uint32_t *>(state + 1);
	bool match = false;
	if (field->kind == LATTICE_MESSAGE_ABORT) {
		if (state->root != field->root_id)
			return sp_fail(diag, "out-of-order Lattice abort event");
		state->matched = state->mismatched = 0;
		state->current = state->root = 0;
		match = true;
	} else if (field->kind == LATTICE_MESSAGE_BEGIN) {
		if (!field->parent_id) {
			if (state->current)
				return sp_fail(diag, "overlapping Lattice traversal");
			state->root = field->root_id;
			state->matched = state->mismatched = 0;
		} else {
			if (state->root != field->root_id ||
				state->current != field->parent_id)
				return sp_fail(diag, "out-of-order Lattice traversal");
			if (state->mismatched)
				++state->mismatched;
			else if (state->matched < state->count &&
				path[state->matched] == field->field_number) {
				++state->matched;
				match = state->matched == state->count;
			} else {
				state->mismatched = 1;
			}
		}
		state->current = field->message_id;
	} else {
		if (state->root != field->root_id ||
			state->current != field->message_id)
			return sp_fail(diag, "out-of-order Lattice field event");
		if (field->kind == LATTICE_MESSAGE_END) {
			match = !state->mismatched &&
				state->matched == state->count;
			if (state->mismatched)
				--state->mismatched;
			else if (field->parent_id && state->matched)
				--state->matched;
			state->current = field->parent_id;
			if (!state->current)
				state->root = 0;
		} else {
			match = !state->mismatched &&
				state->matched + 1 == state->count &&
				field->field_number == path[state->matched];
		}
	}
	return !match || emit(context, 0, inputs[0]) == SP_OK ? SP_OK :
		sp_fail(diag, "could not emit Lattice field event");
}

static const sp_port event_input[] = {{"event", "lattice.field_event", 0}};
static const sp_port event_output[] = {
	{"event", "lattice.field_event", SP_OPTIONAL}};
static const sp_port info_outputs[] = {
	{"root_id", "u64", 0}, {"message_id", "u64", 0},
	{"parent_id", "u64", 0}, {"field_number", "u64", 0},
	{"kind", "u64", 0}, {"protobuf_type", "u64", 0},
	{"repeated_index", "i64", 0}, {"part_offset", "u64", 0},
	{"total_bytes", "u64", 0}, {"part", "octets", SP_OPTIONAL},
	{"signed", "i64", SP_OPTIONAL}, {"unsigned", "u64", SP_OPTIONAL},
	{"real", "f64", SP_OPTIONAL}, {"boolean", "bool", SP_OPTIONAL},
	{"real_bits", "u64", SP_OPTIONAL}};
static const sp_setting path_settings[] = {{"path", "text", 1}};
static const sp_action field_actions[] = {
	{"lattice.field.info", "Lattice Field Event", event_input, 1,
		info_outputs, SP_COUNT(info_outputs), nullptr, 0, 0, nullptr,
		nullptr, field_info, nullptr},
	{"lattice.field.path", "Lattice Field Path", event_input, 1,
		event_output, 1, path_settings, 1, 0, path_prepare, nullptr,
		path_filter, path_destroy}};

static sp_status plan_info(sp_settings, const char *const *,
	const sp_value_bound *, size_t inputs, const char *const *,
	sp_value_bound *outputs, size_t count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (inputs != 1 || count != SP_COUNT(info_outputs))
		return sp_fail(diag, "invalid Lattice field info ports");
	for (size_t i = 0; i < count; ++i)
		outputs[i] = {true, i == 9 ? LATTICE_FIELD_PART_BYTES : 0u};
	*memory = {};
	return SP_OK;
}

static sp_status plan_path(sp_settings settings, const char *const *,
	const sp_value_bound *inputs, size_t count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (count != 1 || output_count != 1 || !inputs[0].bounded ||
		settings.size > (SIZE_MAX - sizeof(path_state)) / sizeof(uint32_t))
		return sp_fail(diag, "invalid Lattice field path memory bounds");
	*memory = {};
	if (!sp_memory_required(sizeof(path_state) +
		settings.size * sizeof(uint32_t), 1, &memory->persistent_bytes))
		return sp_fail(diag, "Lattice field path exceeds memory limits");
	outputs[0] = inputs[0];
	return SP_OK;
}

sp_status lattice_field_register(const sp_host_v5 *host)
{
	if (host->add_backing_destructor(host->context, destroy_message) != SP_OK ||
		host->add_type(host->context, &field_type) != SP_OK ||
		host->add_type_memory(host->context, &field_type, &field_memory) !=
			SP_OK)
		return SP_ERROR;
	for (size_t i = 0; i < SP_COUNT(field_actions); ++i) {
		const sp_action *action = field_actions + i;
		const sp_action_memory memory = {};
		sp_plan_memory plan = i == 0 ? plan_info : plan_path;
		if (host->add_action(host->context, action) != SP_OK ||
			host->add_action_memory(host->context, action, &memory) != SP_OK ||
			host->add_memory_plan(host->context, action, plan) != SP_OK)
			return SP_ERROR;
		if (i == 0) {
			static const sp_allocation_class classes[] = {
				{sp_value_allocation_size(0), 0, 11},
				{sp_value_allocation_size(
					LATTICE_FIELD_PART_BYTES + 1u), 0, 1}};
			if (host->add_allocation_classes(host->context, action,
					classes, SP_COUNT(classes)) != SP_OK)
				return SP_ERROR;
			if (host->require_class_outputs(host->context, action) != SP_OK)
				return SP_ERROR;
		} else {
			static const sp_allocation_class classes[] = {
				{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0}};
			if (host->add_allocation_classes(host->context, action,
					classes, SP_COUNT(classes)) != SP_OK)
				return SP_ERROR;
		}
		if (host->require_class_allocations(host->context, action) != SP_OK)
			return SP_ERROR;
	}
	return SP_OK;
}
