#include <stream_pipeline/json_plugin.h>

static sp_status check(void *state, const sp_action *action)
{
	unsigned *count = state;

	if (!action || !action->invoke)
		return SP_ERROR;
	++*count;
	return SP_OK;
}

int sp_check_c_header(void)
{
	unsigned count = 0;
	sp_host_v1 host = {SP_ABI_V1, &count, check};

	return sp_json_register_v1(&host) == SP_OK && count == 3;
}
