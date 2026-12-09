#ifndef STREAM_PIPELINE_JSON_VALUE_H
#define STREAM_PIPELINE_JSON_VALUE_H

#include <stream_pipeline/plugin.h>
#include <yyjson.h>

/* Constructors take ownership of the document, including on failure. */
sp_value *sp_json_from_doc(yyjson_doc *doc);
sp_value *sp_json_from_mut(yyjson_mut_doc *doc);
yyjson_val *sp_get_json(const sp_value *value);
sp_value *sp_json_child(const sp_value *parent, yyjson_val *child);
sp_status sp_json_register_type(const sp_host_v3 *host);
sp_status sp_json_register_type_v4(const sp_host_v4 *host);

enum sp_json_scalar_kind {
	SP_JSON_NOT_SCALAR,
	SP_JSON_BOOL,
	SP_JSON_TEXT,
	SP_JSON_I64,
	SP_JSON_U64,
	SP_JSON_F64
};

sp_json_scalar_kind sp_json_scalar_type(const char *type);
bool sp_json_scalar_matches(sp_json_scalar_kind kind, yyjson_val *value);

/* Returns an owned native value, or NULL on mismatch or failure. */
sp_value *sp_json_to_scalar(sp_json_scalar_kind kind, yyjson_val *value);

#endif
