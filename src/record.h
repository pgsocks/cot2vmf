#ifndef STREAM_PIPELINE_RECORD_H
#define STREAM_PIPELINE_RECORD_H

#include "project.h"

sp_value *sp_make_record(
	const sp_record *schema, const sp_value *const *fields);
sp_value *sp_make_record_class(const sp_record *schema,
	const sp_value *const *fields, size_t value_class, size_t data_class);
size_t sp_record_storage_size(size_t count);
const sp_value *sp_record_item(
	const sp_value *value, const char *type, size_t index);

#endif
