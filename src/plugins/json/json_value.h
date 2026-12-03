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

#endif
