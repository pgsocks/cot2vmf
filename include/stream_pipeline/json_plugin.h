#ifndef STREAM_PIPELINE_JSON_PLUGIN_H
#define STREAM_PIPELINE_JSON_PLUGIN_H

#include <stream_pipeline/plugin.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register the JSON value type and actions from the static JSON archive. */
sp_status sp_json_register_v3(const sp_host_v3 *host);

/* Register the JSON actions with an ABI v2 host. */
sp_status sp_json_register_v2(const sp_host_v2 *host);

#ifdef __cplusplus
}
#endif
#endif
