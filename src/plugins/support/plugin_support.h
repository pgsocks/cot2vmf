#ifndef STREAM_PIPELINE_PLUGIN_SUPPORT_H
#define STREAM_PIPELINE_PLUGIN_SUPPORT_H

#include <stream_pipeline/plugin.h>
#include <yyjson.h>

#define SP_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define SP_VALUE_LIMIT SP_VALUE_MAX_BYTES
#define SP_PORT_LIMIT 64u

/* Helpers shared by the in-tree plug-in targets. */
sp_status sp_fail(sp_diagnostic *diag, const char *format, ...);
yyjson_doc *sp_parse(sp_settings settings);
const char *sp_string(yyjson_val *value);
sp_status sp_emit_owned(
	sp_emit emit, void *context, size_t port, sp_value *value);
yyjson_mut_val *sp_hex(yyjson_mut_doc *doc, const void *data, size_t size);
sp_status sp_register(
	const sp_host_v2 *host, const sp_action *actions, size_t count);
sp_status sp_register(
	const sp_host_v3 *host, const sp_action *actions, size_t count);

#endif
