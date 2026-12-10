#include <stream_pipeline/json_plugin.h>
#include <string.h>

struct registration_counts {
	unsigned actions;
	unsigned types;
};

static sp_status check_action(void *state, const sp_action *action)
{
	struct registration_counts *count = state;

	if (!action || !action->invoke)
		return SP_ERROR;
	++count->actions;
	return SP_OK;
}

static sp_status check_type(void *state, const sp_type_descriptor *type)
{
	struct registration_counts *count = state;

	if (!type || !type->name || strcmp(type->name, "json") ||
		type->literal_form != SP_LITERAL_JSON || !type->parse_literal)
		return SP_ERROR;
	++count->types;
	return SP_OK;
}

int sp_check_c_header(void)
{
	struct registration_counts count = {0};
	sp_host_v3 host = {SP_ABI_V3, &count, check_action, check_type};
	struct registration_counts legacy_count = {0};
	sp_host_v2 legacy = {SP_ABI_V2, &legacy_count, check_action};

	sp_value *number = sp_make_i64(-3);
	int works = number && sp_get_i64(number) == -3;

	sp_value_release(number);
	return works && !sp_plan_callback_scratch(0) &&
		!sp_plan_fresh_output(0, 0) && !sp_plan_borrowed_input(0) &&
		sp_json_register_v3(&host) == SP_OK &&
		count.actions == 4 && count.types == 1 &&
		sp_json_register_v2(&legacy) == SP_OK &&
		legacy_count.actions == count.actions &&
		legacy_count.types == 0;
}
