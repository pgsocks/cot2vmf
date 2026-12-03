#ifndef SP_VMF_HEADER_CARD_H
#define SP_VMF_HEADER_CARD_H

#include <stream_pipeline/plugin.h>
#include <vmf/wire.h>

sp_status sp_vmf_header_register(const sp_host_v3 *host);
sp_status sp_vmf_apply_header(const sp_value *value,
	vmf_envelope_version profile, vmf_header_fields *fields,
	vmf_message_header *message, sp_diagnostic *diag);

#endif
