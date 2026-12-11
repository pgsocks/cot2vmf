#ifndef STREAM_PIPELINE_VMF_PLUGIN_H
#define STREAM_PIPELINE_VMF_PLUGIN_H

#include <stream_pipeline/plugin.h>

struct sp_vmf_encoder_plan {
	size_t arena_bytes;
	size_t assignment_bytes;
	size_t report_bytes;
	size_t entries;
	bool header_input;
};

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
sp_status sp_vmf_size_encoder(const sp_action *action,
	const sp_value *literal, sp_settings layout, sp_vmf_encoder_plan *plan,
	sp_diagnostic *diag);
sp_status sp_vmf_apply_encoder_plan(sp_settings settings,
	size_t buffer_capacity, sp_vmf_encoder_plan *plan,
	size_t *classes, sp_diagnostic *diag);
sp_status sp_vmf_prepare_encoder(const sp_action *action, void **state,
	sp_settings settings, const sp_value *const *in,
	const sp_vmf_encoder_plan *plan, sp_diagnostic *diag);
sp_status sp_vmf_validate_subcard(const sp_action *action,
	const sp_value *layout, sp_settings settings,
	const sp_value *const *inputs, size_t count, sp_diagnostic *diag);

#endif
