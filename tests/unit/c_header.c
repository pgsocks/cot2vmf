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
	sp_host_v2 host = {SP_ABI_V2, &count, check};

	sp_value *number = sp_make_i64(-3);
	int works = number && sp_get_i64(number) == -3;

	sp_value_release(number);
	return works && sp_json_register_v2(&host) == SP_OK && count == 3;
}
