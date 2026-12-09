#ifndef STREAM_PIPELINE_LATTICE_FIELD_EVENT_H
#define STREAM_PIPELINE_LATTICE_FIELD_EVENT_H

#include <stream_pipeline/plugin.h>

#include <anduril/entitymanager/v1/entity_manager_api.pub.pb.h>

struct lattice_field_walk;

/* A part is small enough to be copied in one producer poll. */
enum { LATTICE_FIELD_PART_BYTES = 4096 };

enum lattice_field_kind {
	LATTICE_MESSAGE_BEGIN,
	LATTICE_MESSAGE_END,
	LATTICE_FIELD_VALUE,
	LATTICE_FIELD_PART,
	LATTICE_MESSAGE_ABORT
};

struct lattice_field_value {
	uint64_t root_id;
	uint64_t message_id;
	uint64_t parent_id;
	uint64_t part_offset;
	uint64_t total_bytes;
	uint64_t real_bits;
	int64_t repeated_index;
	uint32_t field_number;
	uint32_t protobuf_type;
	lattice_field_kind kind;
	uint32_t part_size;
	union {
		bool boolean;
		int64_t signed_value;
		uint64_t unsigned_value;
		double real_value;
	} scalar;
	char part[LATTICE_FIELD_PART_BYTES];
};

/* Takes ownership of event only on success. */
lattice_field_walk *lattice_field_walk_create(
	anduril::entitymanager::v1::EntityEvent *event, bool fixed_classes,
	sp_diagnostic *diag);
sp_status lattice_field_walk_next(lattice_field_walk *walk, sp_value **output,
	sp_diagnostic *diag);
sp_status lattice_field_walk_abort(lattice_field_walk *walk, sp_value **output,
	sp_diagnostic *diag);
void lattice_field_walk_destroy(lattice_field_walk *walk);

size_t lattice_field_event_size();
sp_status lattice_field_register(const sp_host_v5 *host);

#endif
