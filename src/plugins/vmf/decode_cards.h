#ifndef SP_VMF_DECODE_CARDS_H
#define SP_VMF_DECODE_CARDS_H

#include <stream_pipeline/plugin.h>
#include <vmf/wire.h>

const vmf_schema_set *sp_vmf_layout_schema(const sp_value *value);
sp_status sp_vmf_decode_register(const sp_host_v3 *host);

#endif
