#ifndef STREAM_PIPELINE_VMF_PLUGIN_H
#define STREAM_PIPELINE_VMF_PLUGIN_H

#include <stream_pipeline/plugin.h>

sp_status sp_vmf_register(const sp_host_v3 *host);
sp_status sp_vmf_register_v5(const sp_host_v5 *host);
bool sp_vmf_literal_memory_required(const sp_value *value, size_t *total);
sp_value *sp_vmf_literal_copy_to_current_pool(const sp_value *value);

/* Version 1 flows require startup layouts for VMF codecs. */
bool sp_vmf_requires_layout(const sp_action *action);
bool sp_vmf_field_batch(const sp_action *action);
bool sp_vmf_subcard_action(const sp_action *action);
bool sp_vmf_internal_action(const sp_action *action);
bool sp_vmf_is_encoder(const sp_action *action);
bool sp_vmf_payload_takes_layout(const sp_action *action);
const sp_value *sp_vmf_payload_layout(const sp_value *value);
sp_status sp_vmf_validate_subcard(const sp_action *action,
	const sp_value *layout, sp_settings settings,
	const sp_value *const *inputs, size_t count, sp_diagnostic *diag);

#endif
