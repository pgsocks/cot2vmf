#ifndef STREAM_PIPELINE_COMPOSITE_H
#define STREAM_PIPELINE_COMPOSITE_H

#include <stddef.h>

struct sp_type_part {
	const char *data;
	size_t size;
};

/* Split a structural port signature. Parts borrow the input spelling.
 * Optional has one member; a tuple has two or three. */
bool sp_composite_parts(const char *type, sp_type_part parts[3], size_t *count);
bool sp_composite_path(const char *type, const char *path, char *member);
size_t sp_composite_arity(const char *type);
bool sp_composite_member(const char *type, size_t index, char *out,
	size_t capacity);

/* Compiled graphs hold references for the concrete types their callbacks
 * construct. Values independently retain names after graph destruction. */
const char *sp_type_intern(const char *type);
void sp_type_release(const char *interned);

#endif
