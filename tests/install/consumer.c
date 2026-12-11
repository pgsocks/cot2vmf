#include <stream_pipeline/runtime.h>
#include <stream_pipeline/json_plugin.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const messages[] = {"{\"value\":7}", "{\"value\":9}"};
static unsigned received;

static sp_status prepare(void **state, sp_settings settings,
	const sp_value *const *inputs, size_t count, sp_diagnostic *diag)
{
	(void)settings;
	(void)inputs;
	(void)count;
	(void)diag;
	*state = calloc(1, sizeof(unsigned));
	return *state ? SP_OK : SP_ERROR;
}

static sp_status produce(void *state, uint64_t id,
	const sp_value *const *inputs, size_t count, sp_emit emit,
	void *context, sp_diagnostic *diag)
{
	(void)id;
	(void)inputs;
	(void)count;
	(void)diag;
	unsigned turn = ++*(unsigned *)state;
	if (turn == 1)
		return SP_IDLE;
	if (turn > 3)
		return SP_END;
	const char *message = messages[turn - 2];
	sp_value *value = sp_make_text_class(message, strlen(message), 0);
	if (!value)
		return SP_ERROR;
	sp_status status = emit(context, 0, value);
	sp_value_release(value);
	return status;
}

static sp_status consume(void *state, uint64_t id,
	const sp_value *const *inputs, size_t count, sp_emit emit,
	void *context, sp_diagnostic *diag)
{
	(void)state;
	(void)count;
	(void)emit;
	(void)context;
	(void)diag;
	if (received >= 2 || id != received + 1)
		return SP_ERROR;
	sp_span bytes = sp_get_span(inputs[0]);
	const char *expected = messages[received];
	if (!bytes.data || bytes.size != strlen(expected) ||
		memcmp(bytes.data, expected, bytes.size))
		return SP_ERROR;
	++received;
	return SP_OK;
}

static const sp_port text[] = {{"text", "text", 0}};
static const sp_action producer = {
	"installed.produce", "Installed producer", NULL, 0, text, 1, NULL, 0,
	SP_SOURCE, prepare, NULL, produce, free
};
static const sp_action consumer = {
	"installed.consume", "Installed consumer", text, 1, NULL, 0, NULL, 0,
	0, NULL, NULL, consume, NULL
};
static const sp_action late_producer = {
	"installed.late", "Late producer", NULL, 0, text, 1, NULL, 0,
	SP_SOURCE, prepare, NULL, produce, free
};

static sp_status source_plan(sp_settings settings, const char *const *inputs,
	const sp_value_bound *input_bounds, size_t input_count,
	const char *const *outputs, sp_value_bound *output_bounds,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	(void)settings;
	(void)inputs;
	(void)input_bounds;
	(void)outputs;
	(void)diag;
	if (input_count || output_count != 1 || !output_bounds || !memory)
		return SP_ERROR;
	*memory = (sp_action_memory){0};
	output_bounds[0] = (sp_value_bound){.bounded = true, .bytes = 11};
	return SP_OK;
}

static sp_status sink_plan(sp_settings settings, const char *const *inputs,
	const sp_value_bound *input_bounds, size_t input_count,
	const char *const *outputs, sp_value_bound *output_bounds,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *diag)
{
	(void)settings; (void)inputs; (void)input_bounds; (void)input_count;
	(void)outputs; (void)output_bounds; (void)diag;
	if (output_count || !memory)
		return SP_ERROR;
	*memory = (sp_action_memory){0};
	return SP_OK;
}

static sp_status register_actions(const sp_host_v5 *host)
{
	static const sp_action_memory consumer_memory = {0};
	static const sp_allocation_class producer_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	if (host->abi_version != SP_ABI_V5 ||
	    host->add_action(host->context, &producer) != SP_OK ||
	    host->add_memory_plan(host->context, &producer, source_plan) !=
	            SP_OK ||
	    host->add_allocation_classes(host->context, &producer,
	                                 producer_classes, 1) != SP_OK ||
	    host->require_class_outputs(host->context, &producer) != SP_OK ||
	    host->require_class_allocations(host->context, &producer) != SP_OK)
		return SP_ERROR;
	return host->add_action(host->context, &consumer) == SP_OK &&
	                       host->add_action_memory(host->context, &consumer,
	                                               &consumer_memory) ==
	                               SP_OK &&
	                       host->add_memory_plan(host->context, &consumer,
	                                             sink_plan) == SP_OK
	               ? host->require_class_allocations(host->context,
	                                                 &consumer)
	               : SP_ERROR;
}

static sp_status register_late(const sp_host_v3 *host)
{
	return host->add_action(host->context, &late_producer);
}

static const char flow_json[] =
	"{\"format\":\"stream-pipeline/1\",\"nodes\":["
	"{\"id\":\"source\",\"action\":\"installed.produce\"},"
	"{\"id\":\"parse\",\"action\":\"json.parse\",\"inputs\":{"
	"\"text\":{\"node\":\"source\",\"output\":\"text\"}}},"
	"{\"id\":\"serialize\",\"action\":\"json.serialize\",\"inputs\":{"
	"\"value\":{\"node\":\"parse\",\"output\":\"value\"}}},"
	"{\"id\":\"sink\",\"action\":\"installed.consume\",\"inputs\":{"
	"\"text\":{\"node\":\"serialize\",\"output\":\"text\"}}}]}";
static const char legacy_json[] =
	"{\"format\":\"stream-pipeline/1\",\"nodes\":["
	"{\"id\":\"source\",\"action\":\"fixture.legacy-source\"}]}";

#define CHECK(condition)						\
	do {								\
		if (!(condition)) {					\
			fprintf(stderr, "line %d: %s (%s)\n", __LINE__,	\
				#condition, diag.text);			\
			goto done;					\
		}							\
	} while (0)

static int transport_modules(const char *xml, const char *tak)
{
	sp_runtime *runtime = NULL;
	sp_flow *flow = NULL;
	sp_diagnostic diag = {0};
	char *catalog = NULL;
	int result = 1;
	static const char parse[] =
		"{\"format\":\"stream-pipeline/1\",\"nodes\":["
		"{\"id\":\"source\",\"action\":\"file.read\","
		"\"settings\":{\"path\":\"/dev/null\",\"max_bytes\":32}},"
		"{\"id\":\"xml\",\"action\":\"xml.parse\","
		"\"inputs\":{\"text\":{\"type\":\"text\","
		"\"value\":\"<item>7</item>\"}}}]}";

	CHECK(sp_runtime_create(false, &runtime, &diag) == SP_OK);
	catalog = sp_runtime_catalog(runtime);
	CHECK(catalog && !strstr(catalog, "\"xml.parse\"") &&
		!strstr(catalog, "\"tak.datagram\""));
	sp_runtime_free(catalog);
	catalog = NULL;
	CHECK(sp_runtime_load_module(runtime, xml, &diag) == SP_OK);
	CHECK(sp_runtime_load_module(runtime, tak, &diag) == SP_OK);
	catalog = sp_runtime_catalog(runtime);
	CHECK(catalog && strstr(catalog, "\"xml.parse\"") &&
		strstr(catalog, "\"tak.datagram\""));
	CHECK(sp_flow_compile(runtime, parse, sizeof(parse) - 1, &flow,
		&diag) == SP_OK);
	result = 0;

done:
	sp_runtime_free(catalog);
	sp_flow_destroy(flow);
	sp_runtime_destroy(runtime);
	return result;
}

static void count_encoded(void *user, const sp_outcome *outcome)
{
	if (!strcmp(outcome->node, "encode") &&
	    !strcmp(outcome->status, "ok"))
		++*(unsigned *)user;
}

static int vmf_module(const char *module)
{
	sp_runtime *runtime = NULL;
	sp_flow *flow = NULL;
	sp_diagnostic diag = {0};
	char *catalog = NULL;
	unsigned encoded = 0;
	int result = 1;
	static const char project[] =
		"{\"format\":\"stream-pipeline/1\",\"nodes\":["
		"{\"id\":\"source\",\"action\":\"installed.produce\"},"
		"{\"id\":\"layout\",\"action\":\"vmf.layout\",\"settings\":{"
		"\"message_number\":\"K01.1\","
		"\"message_standard\":\"MIL-STD-6017B\","
		"\"elements\":[{\"key\":\"code\",\"number_of_bits\":5}]}},"
		"{\"id\":\"encode\",\"action\":\"vmf.encode-c\","
		"\"settings\":{\"max_encoded_bytes\":1024,"
		"\"max_working_bytes\":2097152},"
		"\"inputs\":{\"layout\":{\"node\":\"layout\","
		"\"output\":\"layout\"},\"payload\":{\"type\":\"payload\","
		"\"value\":{\"fields\":[{\"key\":\"code\",\"type\":\"u64\","
		"\"value\":3}]}}}}]}";

	CHECK(sp_runtime_create(false, &runtime, &diag) == SP_OK);
	catalog = sp_runtime_catalog(runtime);
	CHECK(catalog && !strstr(catalog, "\"vmf.encode-c\""));
	sp_runtime_free(catalog);
	catalog = NULL;
	CHECK(sp_runtime_load_module(runtime, module, &diag) == SP_OK);
	catalog = sp_runtime_catalog(runtime);
	CHECK(catalog && strstr(catalog, "\"vmf.encode-c\"") &&
		strstr(catalog, "\"editor\":\"vmf-layout\""));
	CHECK(sp_runtime_register_v5(runtime, register_actions, &diag) ==
		SP_OK);
	CHECK(sp_flow_compile(runtime, project, sizeof(project) - 1, &flow,
		&diag) == SP_OK);
	sp_runtime_destroy(runtime);
	runtime = NULL;
	CHECK(sp_flow_open(flow, &diag) == SP_OK);
	CHECK(sp_flow_run(flow, 0, NULL, count_encoded, &encoded, &diag) ==
		SP_OK);
	CHECK(encoded == 2);
	result = 0;

done:
	sp_runtime_free(catalog);
	sp_flow_destroy(flow);
	sp_runtime_destroy(runtime);
	return result;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "--transport-modules"))
		return transport_modules(argv[2], argv[3]);
	if (argc == 3 && !strcmp(argv[1], "--vmf-module"))
		return vmf_module(argv[2]);
	if (argc != 2 && argc != 3) {
		fprintf(stderr,
			"Usage: %s JSON_MODULE [V2_FIXTURE]\n"
			"       %s --transport-modules XML_MODULE TAK_MODULE\n"
			"       %s --vmf-module VMF_MODULE\n",
			argv[0], argv[0], argv[0]);
		return 2;
	}

	sp_runtime *runtime = NULL;
	sp_runtime *linked = NULL;
	sp_flow *flow = NULL;
	sp_flow *legacy = NULL;
	sp_diagnostic diag = {0};
	char *metadata = NULL;
	int result = 1;
	CHECK(sp_runtime_create(false, &linked, &diag) == SP_OK);
	CHECK(sp_runtime_register(linked, sp_json_register_v3, &diag) == SP_OK);
	metadata = sp_runtime_catalog(linked);
	CHECK(metadata && strstr(metadata, "\"json.parse\""));
	sp_runtime_free(metadata);
	metadata = NULL;
	sp_runtime_destroy(linked);
	linked = NULL;
	CHECK(sp_runtime_create(false, &runtime, &diag) == SP_OK);
	CHECK(sp_runtime_register_v5(runtime, register_actions, &diag) ==
	      SP_OK);
	CHECK(sp_runtime_register_v5(runtime, register_actions, &diag) ==
		SP_ERROR);
	CHECK(sp_runtime_load_module(runtime, argv[1], &diag) == SP_OK);
	if (argc == 3)
		CHECK(sp_runtime_load_module(runtime, argv[2], &diag) == SP_OK);
	metadata = sp_runtime_catalog(runtime);
	CHECK(metadata && strstr(metadata, "\"json.parse\""));
	sp_runtime_free(metadata);
	metadata = sp_runtime_types(runtime);
	CHECK(metadata && strstr(metadata, "\"json\""));
	CHECK(sp_flow_compile(runtime, flow_json, sizeof(flow_json) - 1,
		&flow, &diag) == SP_OK);
	CHECK(sp_flow_memory_bytes(NULL) == 0);
	size_t memory_bytes = sp_flow_memory_bytes(flow);
	CHECK(memory_bytes > 0);
	CHECK(sp_runtime_register(runtime, register_late, &diag) == SP_ERROR);
	CHECK(sp_flow_open(flow, &diag) == SP_OK);
	CHECK(sp_flow_memory_bytes(flow) == memory_bytes);
	if (argc == 3) {
		CHECK(sp_flow_compile(runtime, legacy_json,
			sizeof(legacy_json) - 1, &legacy, &diag) == SP_ERROR);
		CHECK(!legacy);
	}
	sp_runtime_destroy(runtime);
	runtime = NULL;

	sp_pump_event event = {0};
	CHECK(sp_flow_pump(flow, NULL, NULL, NULL, &event, &diag) ==
		SP_PUMP_IDLE);
	CHECK(!event.id && !event.failed && !received);
	CHECK(sp_flow_pump(flow, NULL, NULL, NULL, &event, &diag) ==
		SP_PUMP_EVENT);
	CHECK(event.id == 1 && !event.failed && received == 1);
	CHECK(sp_flow_run(flow, 0, NULL, NULL, NULL, &diag) == SP_OK);
	CHECK(received == 2);
	sp_flow_destroy(flow);
	flow = NULL;
	result = 0;

done:
	sp_runtime_free(metadata);
	sp_flow_destroy(legacy);
	sp_flow_destroy(flow);
	sp_runtime_destroy(linked);
	sp_runtime_destroy(runtime);
	return result;
}
