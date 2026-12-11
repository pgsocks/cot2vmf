#ifndef STREAM_PIPELINE_LATTICE_MESSAGE_H
#define STREAM_PIPELINE_LATTICE_MESSAGE_H

#include "provider.h"

#include <anduril/entitymanager/v1/entity_manager_api.pub.pb.h>

/* The pinned wire parser admits 100 nested messages. A view can also
 * select a scalar item at the leaf.
 */
enum { LATTICE_PATH_LIMIT = 101 };

struct lattice_path {
	const google::protobuf::Descriptor *scope;
	const google::protobuf::FieldDescriptor *scalar_scope;
	const google::protobuf::FieldDescriptor *fields[LATTICE_PATH_LIMIT];
	const google::protobuf::FieldDescriptor *component;
	size_t count;
	size_t max_bytes;
	bool all_components;
};

/* Consumes the decoded event, including on failure. On success the source
 * owns both the returned root value and a separate reference in owner.
 * Classes 0 and 1 provide the backing and root view, respectively.
 */
sp_value *lattice_message_root(anduril::entitymanager::v1::EntityEvent *event,
	sp_backing **owner, sp_diagnostic *diag);

/* Resolve an optional root-relative scope and a path within that scope.
 * type is a Lattice accessor type, or NULL to accept any item type.
 */
sp_status lattice_resolve_path(sp_settings settings, bool repeated,
	const char *type, lattice_path *path, sp_diagnostic *diag);

/* A missing enclosing message is an empty collection. */
sp_status lattice_collection_size(const sp_value *input,
	const lattice_path *path, int *count, sp_diagnostic *diag);

/* Return one backed view from a resolved collection in the caller's
 * value class. The input is borrowed and index must be within the count.
 */
sp_value *lattice_item_view(const sp_value *input, const lattice_path *path,
	int index, size_t value_class, sp_diagnostic *diag);

#endif
