#ifndef STREAM_PIPELINE_JSON_PLUGIN_H
#define STREAM_PIPELINE_JSON_PLUGIN_H

#include <stream_pipeline/plugin.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register the JSON value type, actions and producer with an ABI v5 host. */
sp_status sp_json_register_v5(const sp_host_v5 *host);

/* Register the JSON value type, actions and producer with an ABI v4 host. */
sp_status sp_json_register_v4(const sp_host_v4 *host);

/* Register the compiled-in JSON value type and actions with an ABI v3 host. */
sp_status sp_json_register_v3(const sp_host_v3 *host);

/* Register the JSON actions with an ABI v2 host. */
sp_status sp_json_register_v2(const sp_host_v2 *host);

#ifdef __cplusplus
}
#endif
#endif
