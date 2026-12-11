#ifndef STREAM_PIPELINE_VMF_PLUGIN_H
#define STREAM_PIPELINE_VMF_PLUGIN_H

#include "plugin_support.h"

struct sp_vmf_encoder_plan {
	size_t arena_bytes;
	size_t assignment_bytes;
	size_t entries;
	bool header_input;
};

/* Private compiler interface shared by the runtime and its VMF module.
 * The registry borrows the table for the lifetime of the loaded module.
 */
#define SP_VMF_COMPILER_ENTRY "sp_vmf_compiler_v1"

struct sp_vmf_compiler {
	sp_literal_handlers literals;
	/* Version 1 flows require startup layouts for VMF codecs. */
	bool (*requires_layout)(const sp_action *action);
	bool (*field_batch)(const sp_action *action);
	bool (*subcard_action)(const sp_action *action);
	bool (*internal_action)(const sp_action *action);
	bool (*is_encoder)(const sp_action *action);
	bool (*payload_takes_layout)(const sp_action *action);
	const sp_value *(*payload_layout)(const sp_value *value);
	sp_status (*size_encoder)(const sp_action *action,
		const sp_value *literal, sp_settings layout,
		sp_vmf_encoder_plan *plan, sp_diagnostic *diag);
	sp_status (*apply_encoder_plan)(sp_settings settings,
		size_t buffer_capacity, sp_vmf_encoder_plan *plan,
		size_t *classes, sp_diagnostic *diag);
	sp_status (*prepare_encoder)(const sp_action *action, void **state,
		sp_settings settings, const sp_value *const *in,
		const sp_vmf_encoder_plan *plan, sp_diagnostic *diag);
	sp_status (*validate_subcard)(const sp_action *action,
		const sp_value *layout, sp_settings settings,
		const sp_value *const *inputs, size_t count,
		sp_diagnostic *diag);
};

#endif
