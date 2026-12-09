#ifndef SP_VMF_DECODE_CARDS_H
#define SP_VMF_DECODE_CARDS_H

#include <stream_pipeline/plugin.h>
#include <vmf/wire.h>
#include <yyjson.h>

const vmf_schema_set *sp_vmf_layout_schema(const sp_value *value);
sp_status sp_vmf_decode_register(const sp_host_v3 *host);
sp_status sp_vmf_decode_plans(const sp_host_v5 *host);
bool sp_vmf_json_limit(sp_settings settings, size_t *limit);
bool sp_vmf_working_limit(sp_settings settings, size_t *limit);
yyjson_mut_val *sp_vmf_hex(yyjson_mut_doc *doc, const void *data, size_t size);
sp_status sp_vmf_json_plan(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *, sp_value_bound *,
	size_t, sp_action_memory *, sp_diagnostic *);
sp_status sp_vmf_emit_json_class(yyjson_mut_doc *doc, size_t limit,
	size_t port, size_t backing_class, size_t value_class, sp_emit emit,
	void *context, sp_diagnostic *diag);

#endif
