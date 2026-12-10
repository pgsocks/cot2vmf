#include <stream_pipeline/plugin.h>

void fixture_destroy_backing(void *data)
{
	*(int *)data = 1;
}

#if defined(TEST_LEGACY_TYPE)
static void release_number(void *data)
{
	sp_value_release(data);
}

static sp_status emit_value(sp_emit emit, void *context, sp_value *value)
{
	if (!value)
		return SP_ERROR;
	sp_status status = emit(context, 0, value);
	sp_value_release(value);
	return status;
}

static sp_status produce(void *state, uint64_t id,
	const sp_value *const *inputs, size_t count, sp_emit emit,
	void *context, sp_diagnostic *diagnostic)
{
	(void)state;
	(void)inputs;
	(void)count;
	(void)diagnostic;
	if (id > 1)
		return SP_END;
	sp_value *number = sp_make_u64(17);
	sp_value *value = sp_make_object(
		"fixture.legacy", number, release_number);
	if (!value)
		sp_value_release(number);
	return emit_value(emit, context, value);
}

static const sp_port outputs[] = {{"value", "fixture.legacy", 0}};
static const sp_action action = {"fixture.legacy-source", "Legacy source",
	NULL, 0, outputs, 1, NULL, 0, SP_SOURCE, NULL, NULL, produce, NULL};

sp_status sp_register_v2(const sp_host_v2 *host)
{
	if (host->abi_version != SP_ABI_V2)
		return SP_ERROR;
	return host->add_action(host->context, &action);
}
#else
static sp_value *parse_reading(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag);

static const sp_type_descriptor reading = {
	"fixture.reading", SP_LITERAL_JSON, parse_reading};
static const sp_type_memory reading_memory = {
	sizeof(uint64_t), _Alignof(uint64_t)};

static sp_value *parse_reading(
	sp_settings json, const sp_literal_reader *reader, sp_diagnostic *diag)
{
	if (json.size < 3 || json.data[0] != '[' ||
		json.data[json.size - 1] != ']')
		return NULL;
	const sp_settings nested = {json.data + 1, json.size - 2};
	sp_value *number = reader->decode(
		reader->context, "u64", nested, diag);
	if (!number)
		return NULL;
	uint64_t payload = sp_get_u64(number);
	sp_value_release(number);
	sp_value *value =
	        sp_make_inline_object(&reading, &reading_memory, &payload);
	return value;
}

static sp_status read_number(void *state, uint64_t id,
	const sp_value *const *inputs, size_t count, sp_emit emit,
	void *context, sp_diagnostic *diagnostic)
{
	(void)state;
	(void)id;
	(void)count;
	(void)diagnostic;
	const uint64_t *payload = sp_get_object(inputs[0], reading.name);
	if (!payload)
		return SP_ERROR;
	sp_value *number = sp_make_u64_class(*payload, 0);
	if (!number)
		return SP_ERROR;
	sp_status status = emit(context, 0, number);
	sp_value_release(number);
	return status;
}

static const sp_port inputs[] = {{"reading", "fixture.reading", 0}};
static const sp_port outputs[] = {{"number", "u64", 0}};

#if defined(TEST_CONFLICTING_TYPE)
static const sp_type_descriptor extra = {
	"fixture.rollback", SP_LITERAL_NONE, NULL};
static const sp_action action = {"fixture.rollback-action", "Rollback",
	inputs, 1, outputs, 1, NULL, 0, 0, NULL, NULL, read_number, NULL};

sp_status sp_register_v3(const sp_host_v3 *host)
{
	if (host->abi_version != SP_ABI_V3 ||
		host->add_type(host->context, &extra) != SP_OK ||
		host->add_action(host->context, &action) != SP_OK)
		return SP_ERROR;
	/* Report success despite a conflict to test the host's rollback. */
	host->add_type(host->context, &reading);
	return SP_OK;
}
#else
static const sp_action action = {"fixture.read", "Read a number",
	inputs, 1, outputs, 1, NULL, 0, 0, NULL, NULL, read_number, NULL};

static sp_status plan_reading(sp_settings settings,
	const char *const *input_types, const sp_value_bound *input_bounds,
	size_t input_count, const char *const *output_types,
	sp_value_bound *output_bounds, size_t output_count,
	sp_action_memory *memory, sp_diagnostic *diag)
{
	(void)settings;
	(void)input_types;
	(void)input_bounds;
	(void)output_types;
	(void)diag;
	if (input_count != 1 || output_count != 1 || !output_bounds || !memory)
		return SP_ERROR;
	*memory = (sp_action_memory){0};
	output_bounds[0] = (sp_value_bound){.bounded = true, .bytes = 0};
	return SP_OK;
}

sp_status sp_register_v5(const sp_host_v5 *host)
{
	const sp_action_memory action_memory = {0};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	if (host->abi_version != SP_ABI_V5 ||
	    host->add_type(host->context, &reading) != SP_OK ||
	    host->add_type_memory(host->context, &reading, &reading_memory) !=
	            SP_OK ||
	    host->add_action(host->context, &action) != SP_OK ||
	    host->add_action_memory(host->context, &action, &action_memory) !=
	            SP_OK ||
	    host->add_memory_plan(host->context, &action, plan_reading) !=
	            SP_OK ||
	    host->add_allocation_classes(host->context, &action, classes, 1) !=
	            SP_OK ||
	    host->require_class_outputs(host->context, &action) != SP_OK ||
	    host->require_class_allocations(host->context, &action) != SP_OK)
		return SP_ERROR;
	return SP_OK;
}

sp_status sp_register_subcards_v1(const sp_host_subcards_v1 *host)
{
	static const char *const ports[] = {"reading"};
	static const sp_subcard form = {"fixture.read", "reading", "Reading",
		SP_SUBCARD_FORM, NULL, 0, ports, 1};
	if (host->abi_version != SP_SUBCARD_ABI_V1)
		return SP_ERROR;
	return host->add_subcard(host->context, &form);
}
#endif
#endif
