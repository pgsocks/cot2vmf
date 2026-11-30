#ifndef STREAM_PIPELINE_JSON_PLUGIN_H
#define STREAM_PIPELINE_JSON_PLUGIN_H

#include <stream_pipeline/plugin.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register the three JSON actions from the static JSON archive. */
sp_status sp_json_register_v1(const sp_host_v1 *host);

#ifdef __cplusplus
}
#endif
#endif
