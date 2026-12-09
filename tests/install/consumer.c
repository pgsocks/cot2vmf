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
	sp_value *value = sp_make_text(message, strlen(message));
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

static sp_status register_actions(const sp_host_v3 *host)
{
	if (host->abi_version != SP_ABI_V3 ||
		host->add_action(host->context, &producer) != SP_OK)
		return SP_ERROR;
	return host->add_action(host->context, &consumer);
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

int main(int argc, char **argv)
{
	if (argc != 2 && argc != 3) {
		fprintf(stderr, "Usage: %s JSON_MODULE [V2_FIXTURE]\n",
			argv[0]);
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
	CHECK(sp_runtime_register(runtime, register_actions, &diag) == SP_OK);
	CHECK(sp_runtime_register(runtime, register_actions, &diag) ==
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
			sizeof(legacy_json) - 1, &legacy, &diag) == SP_OK);
		CHECK(sp_flow_open(legacy, &diag) == SP_OK);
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
	if (legacy) {
		CHECK(sp_flow_pump(legacy, NULL, NULL, NULL, &event, &diag) ==
			SP_PUMP_EVENT);
		CHECK(event.id == 1 && !event.failed);
		CHECK(sp_flow_pump(legacy, NULL, NULL, NULL, &event, &diag) ==
			SP_PUMP_END);
	}
	result = 0;

done:
	sp_runtime_free(metadata);
	sp_flow_destroy(legacy);
	sp_flow_destroy(flow);
	sp_runtime_destroy(linked);
	sp_runtime_destroy(runtime);
	return result;
}
