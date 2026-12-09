#include "entity_event.h"

#include "json_value.h"
#include "plugin_support.h"

#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include <google/protobuf/json/json.h>

#include <math.h>
#include <new>

namespace em = anduril::entitymanager::v1;

struct lattice_event_value {
	em::EntityEvent *message;
};

static const char event_type_name[] = "lattice.entity_event";
static const sp_type_descriptor event_type = {
	event_type_name, SP_LITERAL_NONE, nullptr};
static constexpr size_t json_capacity = SP_VALUE_MAX_BYTES + 1u;

static void destroy_event_value(void *object)
{
	auto *value = static_cast<lattice_event_value *>(object);
	delete value->message;
	sp_deallocate(value);
}

static sp_value *wrap_event(em::EntityEvent *event, sp_diagnostic *diag)
{
	auto *value = static_cast<lattice_event_value *>(
		sp_allocate(sizeof(lattice_event_value)));
	if (!value) {
		delete event;
		sp_fail(diag, "could not allocate Lattice entity event");
		return nullptr;
	}
	value->message = event;
	sp_value *native =
		sp_make_typed_object(&event_type, value, destroy_event_value);
	if (!native) {
		destroy_event_value(value);
		sp_fail(diag, "could not make Lattice entity event value");
	}
	return native;
}

sp_value *lattice_entity_event_take(em::EntityEvent *event, sp_diagnostic *diag)
{
	if (!event || !lattice_entity_event_valid(*event)) {
		delete event;
		sp_fail(diag, "invalid Lattice entity event");
		return nullptr;
	}
	if (event->ByteSizeLong() > SP_VALUE_MAX_BYTES) {
		delete event;
		sp_fail(diag, "Lattice entity event exceeds the value limit");
		return nullptr;
	}
	return wrap_event(event, diag);
}

sp_value *lattice_entity_event_parse(
	const char *data, size_t size, sp_diagnostic *diag)
{
	if (!data || !size || size > SP_VALUE_MAX_BYTES) {
		sp_fail(diag, "invalid Lattice entity event size");
		return nullptr;
	}
	auto *event = new (std::nothrow) em::EntityEvent;
	if (!event) {
		sp_fail(diag, "could not allocate Lattice event message");
		return nullptr;
	}
	if (!event->ParseFromArray(data, static_cast<int>(size)) ||
		!lattice_entity_event_valid(*event)) {
		delete event;
		sp_fail(diag, "invalid Protobuf Lattice entity event");
		return nullptr;
	}
	return wrap_event(event, diag);
}

static const em::EntityEvent *get_event(
	const sp_value *input, sp_diagnostic *diag)
{
	const auto *value = static_cast<const lattice_event_value *>(
		sp_get_object(input, event_type_name));
	if (!value)
		sp_fail(diag, "invalid Lattice entity event value");
	return value ? value->message : nullptr;
}

static sp_status entity_id(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *event = get_event(inputs[0], diag);
	if (!event)
		return SP_ERROR;
	const auto &id = event->entity().entity_id();
	return sp_emit_owned(
		emit, context, 0, sp_make_text(id.data(), id.size()));
}

static sp_status event_kind(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *event = get_event(inputs[0], diag);
	if (!event)
		return SP_ERROR;
	const auto &kind = em::EventType_Name(event->event_type());
	return sp_emit_owned(
		emit, context, 0, sp_make_text(kind.data(), kind.size()));
}

static sp_status event_timestamp(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	const auto *event = get_event(inputs[0], diag);
	if (!event)
		return SP_ERROR;
	const auto &time = event->time();
	if (sp_emit_owned(emit, context, 0, sp_make_i64(time.seconds())) !=
		SP_OK)
		return SP_ERROR;
	return sp_emit_owned(emit, context, 1, sp_make_u64(time.nanos()));
}

static sp_status entity_name(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *event = get_event(inputs[0], diag);
	if (!event)
		return SP_ERROR;
	const auto &name = event->entity().aliases().name();
	if (name.empty())
		return SP_OK;
	return sp_emit_owned(
		emit, context, 0, sp_make_text(name.data(), name.size()));
}

static sp_status entity_position(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	const auto *event = get_event(inputs[0], diag);
	if (!event)
		return SP_ERROR;
	const auto &location = event->entity().location();
	if (!location.has_position())
		return SP_OK;
	const auto &position = location.position();
	double latitude = position.latitude_degrees();
	double longitude = position.longitude_degrees();
	double altitude = position.altitude_hae_meters().value();
	bool has_altitude = position.has_altitude_hae_meters();
	if (!isfinite(latitude) || !isfinite(longitude) ||
		(has_altitude && !isfinite(altitude)))
		return sp_fail(diag, "Lattice position has a nonfinite value");
	if (sp_emit_owned(emit, context, 0, sp_make_f64(latitude)) != SP_OK ||
		sp_emit_owned(emit, context, 1, sp_make_f64(longitude)) !=
			SP_OK)
		return SP_ERROR;
	return has_altitude ?
		sp_emit_owned(emit, context, 2, sp_make_f64(altitude)) : SP_OK;
}

static sp_status event_json(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *event = get_event(inputs[0], diag);
	if (!event)
		return SP_ERROR;
	auto *json = static_cast<char *>(sp_allocate(json_capacity));
	if (!json)
		return sp_fail(diag, "could not allocate Lattice JSON buffer");
	bool converted;
	size_t size;
	{
		google::protobuf::io::ArrayOutputStream output(
			json, json_capacity);
		converted = google::protobuf::json::MessageToJsonStream(
			*event, &output).ok();
		size = static_cast<size_t>(output.ByteCount());
	}
	/* Protobuf does not propagate stream exhaustion. The extra byte
	 * distinguishes valid output at the limit from truncated output.
	 */
	yyjson_doc *doc = converted && size <= SP_VALUE_MAX_BYTES ?
		yyjson_read(json, size, 0) : nullptr;
	sp_deallocate(json);
	if (size > SP_VALUE_MAX_BYTES)
		return sp_fail(diag, "Lattice event JSON exceeds value limit");
	if (!converted)
		return sp_fail(diag, "could not serialize Lattice event");
	if (!doc)
		return sp_fail(diag, "could not decode Lattice event JSON");
	return sp_emit_owned(emit, context, 0, sp_json_from_doc(doc));
}

static const sp_port input[] = {{"event", event_type_name, 0}};
static const sp_port text_output[] = {{"value", "text", 0}};
static const sp_port time_outputs[] = {
	{"seconds", "i64", 0}, {"nanoseconds", "u64", 0}};
static const sp_port position_outputs[] = {{"latitude_degrees", "f64", 0},
	{"longitude_degrees", "f64", 0}, {"altitude_hae_meters", "f64", 0}};
static const sp_port json_output[] = {{"value", "json", 0}};

static const sp_action actions[] = {
	{"lattice.event.entity-id", "Lattice Entity ID", input, 1, text_output,
		1, nullptr, 0, 0, nullptr, nullptr, entity_id, nullptr},
	{"lattice.event.kind", "Lattice Event Kind", input, 1, text_output, 1,
		nullptr, 0, 0, nullptr, nullptr, event_kind, nullptr},
	{"lattice.event.timestamp", "Lattice Event Timestamp", input, 1,
		time_outputs, SP_COUNT(time_outputs), nullptr, 0, 0, nullptr,
		nullptr, event_timestamp, nullptr},
	{"lattice.event.name", "Lattice Entity Name", input, 1, text_output, 1,
		nullptr, 0, 0, nullptr, nullptr, entity_name, nullptr},
	{"lattice.event.position", "Lattice Entity Position", input, 1,
		position_outputs, SP_COUNT(position_outputs), nullptr, 0, 0,
		nullptr, nullptr, entity_position, nullptr},
	{"lattice.event.to-json", "Lattice Event to JSON", input, 1,
		json_output, 1, nullptr, 0, 0, nullptr, nullptr, event_json,
		nullptr}};

sp_status lattice_entity_event_register(const sp_host_v4 *host)
{
	const sp_type_memory type_memory = {
		sizeof(lattice_event_value), alignof(lattice_event_value)};
	sp_status status = host->add_type(host->context, &event_type);
	if (status == SP_OK)
		status = host->add_type_memory(
			host->context, &event_type, &type_memory);
	if (status != SP_OK)
		return status;
	const sp_action_memory action_memory = {};
	sp_action_memory json_memory = {};
	if (!sp_memory_required(json_capacity, 1, &json_memory.scratch_bytes))
		return SP_ERROR;
	for (const auto &action : actions) {
		const sp_action_memory *memory = action.invoke == event_json ?
			&json_memory : &action_memory;
		if (host->add_action(host->context, &action) != SP_OK ||
			host->add_action_memory(
				host->context, &action, memory) != SP_OK)
			return SP_ERROR;
	}
	return SP_OK;
}
