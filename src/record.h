#ifndef STREAM_PIPELINE_RECORD_H
#define STREAM_PIPELINE_RECORD_H

#include "project.h"

sp_value *sp_make_record(
	const sp_record *schema, const sp_value *const *fields);
const sp_value *sp_record_item(
	const sp_value *value, const char *type, size_t index);

#endif
