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

#endif
