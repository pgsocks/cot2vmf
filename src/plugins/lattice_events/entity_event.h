#ifndef STREAM_PIPELINE_LATTICE_ENTITY_EVENT_H
#define STREAM_PIPELINE_LATTICE_ENTITY_EVENT_H

#include <stream_pipeline/plugin.h>

#include <anduril/entitymanager/v1/entity_manager_api.pub.pb.h>

/* Both transports accept only complete, known entity change events. */
inline bool lattice_entity_event_valid(
	const anduril::entitymanager::v1::EntityEvent &event)
{
	namespace em = anduril::entitymanager::v1;
	if (!em::EventType_IsValid(event.event_type()) ||
		event.event_type() == em::EVENT_TYPE_INVALID ||
		!event.has_time() || event.entity().entity_id().empty())
		return false;
	const auto &time = event.time();
	return time.seconds() >= -62135596800LL &&
		time.seconds() <= 253402300799LL &&
		time.nanos() >= 0 && time.nanos() < 1000000000;
}

/* Consume a heap message detached from any Protobuf arena. Return one
 * owned native event, or NULL after deleting the message on failure.
 */
sp_value *lattice_entity_event_take(
	anduril::entitymanager::v1::EntityEvent *event, sp_diagnostic *diag);

/* Decode a complete binary EntityEvent. The input buffer is borrowed. */
sp_value *lattice_entity_event_parse(
	const char *data, size_t size, sp_diagnostic *diag);

/* Register the native type and accessors after the JSON type. */
sp_status lattice_entity_event_register(const sp_host_v4 *host);

#endif
