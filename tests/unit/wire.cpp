#include "internal.h"
#include "plugins/support/plugin_support.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <string>
#include <vector>

namespace
{

std::vector<const sp_value *> values;

void clear_values()
{
	for (const sp_value *value : values)
		sp_value_release(value);
	values.clear();
}

struct source_state {
	bool emitted;
};

sp_status prepare_source(void **state, sp_settings, const sp_value *const *,
	size_t, sp_diagnostic *)
{
	*state = sp_allocate_class(2, sizeof(source_state));
	if (*state)
		*static_cast<source_state *>(*state) = {};
	return *state ? SP_OK : SP_ERROR;
}

sp_status source(void *state, uint64_t, bool, const sp_value *const *, size_t,
	sp_event_writer *writer, sp_diagnostic *)
{
	auto *source = static_cast<source_state *>(state);
	if (source->emitted)
		return SP_END;
	sp_event_permit permit = {};
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	const sp_value *values[] = {sp_make_u64_class(UINT64_C(0x1234), 0),
		sp_make_octets_class("\xab", 1, 1)};
	if (!values[0] || !values[1]) {
		sp_value_release(values[0]);
		sp_value_release(values[1]);
		return SP_ERROR;
	}
	sp_status status = sp_event_push(writer, permit, values, SP_COUNT(values));
	sp_value_release(values[0]);
	sp_value_release(values[1]);
	if (status == SP_OK)
		source->emitted = true;
	return status == SP_OK ? SP_END : status;
}

sp_status capture(void *, uint64_t, const sp_value *const *input, size_t,
	sp_emit, void *, sp_diagnostic *)
{
	const sp_value *value = sp_internal_value_retain(input[0]);
	if (!value)
		return SP_ERROR;
	values.push_back(value);
	return SP_OK;
}

const sp_port source_output[] = {
	{"number", "u64", 0}, {"data", "octets", 0}};
const sp_port captured_input[] = {{"value", "any", 0}};
const sp_producer fixture_source = {
	{"wire.source", "Wire source", nullptr, 0, source_output,
		SP_COUNT(source_output), nullptr, 0, SP_SOURCE, prepare_source,
		nullptr, nullptr, sp_deallocate},
	source, nullptr};
const sp_action fixture_capture = {"wire.capture", "Wire capture",
	captured_input, SP_COUNT(captured_input), nullptr, 0, nullptr, 0, 0,
	nullptr, nullptr, capture, nullptr};

sp_status plan_source(sp_settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *)
{
	if (!outputs || !memory || input_count || output_count != 2)
		return SP_ERROR;
	*memory = {};
	outputs[0] = {true, 0};
	outputs[1] = {true, 1};
	return sp_plan_fresh_output(0, 0) && sp_plan_fresh_output(1, 1) ?
		SP_OK : SP_ERROR;
}

sp_status plan_capture(sp_settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *)
{
	if (!memory || input_count != 1 || output_count)
		return SP_ERROR;
	*memory = {};
	return sp_plan_borrowed_input(0) ? SP_OK : SP_ERROR;
}

sp_status register_fixtures(const sp_host_v5 *host)
{
	static const sp_allocation_class source_classes[] = {
		{sp_value_allocation_size(0), 0, 1},
		{sp_value_allocation_size(2), 0, 1},
		{sizeof(source_state), 1, 0}};
	return host->add_producer(host->context, &fixture_source) == SP_OK &&
		host->add_memory_plan(host->context, &fixture_source.action,
			plan_source) == SP_OK &&
		host->add_allocation_classes(host->context, &fixture_source.action,
			source_classes, SP_COUNT(source_classes)) == SP_OK &&
		host->require_class_outputs(host->context, &fixture_source.action) ==
			SP_OK &&
		host->require_class_allocations(host->context,
			&fixture_source.action) == SP_OK &&
		host->add_action(host->context, &fixture_capture) == SP_OK &&
		host->add_memory_plan(host->context, &fixture_capture,
			plan_capture) == SP_OK &&
		host->require_class_allocations(host->context,
			&fixture_capture) == SP_OK ? SP_OK : SP_ERROR;
}

struct run {
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};

	run()
	{
		EXPECT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic))
			<< diagnostic.text;
		EXPECT_EQ(SP_OK, sp_registry_register_v5(&registry,
			register_fixtures, &diagnostic)) << diagnostic.text;
		clear_values();
	}

	~run()
	{
		sp_graph_destroy(graph);
		clear_values();
		sp_registry_destroy(&registry);
	}

	sp_status compile(const char *flow)
	{
		return sp_compile(&registry, flow, strlen(flow), &graph,
			&diagnostic);
	}

	sp_status execute()
	{
		if (sp_graph_open(graph, &diagnostic) != SP_OK)
			return SP_ERROR;
		return sp_graph_run(graph, 0, nullptr, nullptr, nullptr,
			&diagnostic);
	}
};

TEST(CoreWire, ComposesPaddedOctets)
{
	run pipeline;
	const char *flow = R"({"format":"stream-pipeline/3","records":{},
		"pipelines":{},"entry":{"name":"main","nodes":[
		{"id":"source","action":"wire.source"},
		{"id":"integer","action":"core.u64.octets",
		 "settings":{"bytes":2,"byte_order":"big"},"inputs":{
		 "value":{"node":"source","output":"number"}}},
		{"id":"join","action":"core.octets.concat","inputs":{
		 "part.0":{"node":"integer","output":"data"},
		 "part.1":{"type":"octets","value":"ab"}}},
		{"id":"align","action":"core.octets.align",
		 "settings":{"alignment":4},"inputs":{
		 "data":{"node":"join","output":"data"}}},
		{"id":"capture","action":"wire.capture","inputs":{
		 "value":{"node":"align","output":"data"}}
		}]}})";
	ASSERT_EQ(SP_OK, pipeline.compile(flow)) << pipeline.diagnostic.text;
	ASSERT_EQ(SP_OK, pipeline.execute()) << pipeline.diagnostic.text;
	ASSERT_EQ(1u, values.size());
	sp_span data = sp_get_span(values[0]);
	const uint8_t expected[] = {0x12, 0x34, 0xab, 0x00};
	ASSERT_EQ(sizeof(expected), data.size);
	EXPECT_EQ(0, memcmp(expected, data.data, sizeof(expected)));
}

TEST(CoreWire, EncodesLittleEndianAndMeasuresOctets)
{
	run pipeline;
	const char *flow = R"({"format":"stream-pipeline/3","records":{},
		"pipelines":{},"entry":{"name":"main","nodes":[
		{"id":"source","action":"wire.source"},
		{"id":"integer","action":"core.u64.octets",
		 "settings":{"bytes":2,"byte_order":"little"},"inputs":{
		 "value":{"node":"source","output":"number"}}},
		{"id":"length","action":"core.octets.length","inputs":{
		 "data":{"node":"integer","output":"data"}}},
		{"id":"pair","action":"tuple.pack2","inputs":{
		 "first":{"node":"integer","output":"data"},
		 "second":{"node":"length","output":"value"}}},
		{"id":"capture","action":"wire.capture","inputs":{
		 "value":{"node":"pair","output":"tuple"}}
		}]}})";
	ASSERT_EQ(SP_OK, pipeline.compile(flow)) << pipeline.diagnostic.text;
	ASSERT_EQ(SP_OK, pipeline.execute()) << pipeline.diagnostic.text;
	ASSERT_EQ(1u, values.size());
	sp_span data = sp_get_span(sp_get_item(values[0], 0));
	const uint8_t expected[] = {0x34, 0x12};
	ASSERT_EQ(sizeof(expected), data.size);
	EXPECT_EQ(0, memcmp(expected, data.data, sizeof(expected)));
	EXPECT_EQ(UINT64_C(2), sp_get_u64(sp_get_item(values[0], 1)));
}

TEST(CoreWire, SendsOctetsOverTcp)
{
	int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	ASSERT_GE(listener, 0);
	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	ASSERT_EQ(0, bind(listener, reinterpret_cast<sockaddr *>(&address),
		sizeof(address)));
	socklen_t address_size = sizeof(address);
	ASSERT_EQ(0, getsockname(listener,
		reinterpret_cast<sockaddr *>(&address), &address_size));
	ASSERT_EQ(0, listen(listener, 1));

	run pipeline;
	std::string flow = R"({"format":"stream-pipeline/3","records":{},
		"pipelines":{},"entry":{"name":"main","nodes":[
		{"id":"source","action":"wire.source"},
		{"id":"send","action":"core.tcp.send","settings":{
		 "address":"127.0.0.1","port":)" +
		std::to_string(ntohs(address.sin_port)) + R"(},"inputs":{
		 "data":{"node":"source","output":"data"}}
		}]}})";
	ASSERT_EQ(SP_OK, pipeline.compile(flow.c_str())) << pipeline.diagnostic.text;
	ASSERT_EQ(SP_OK, pipeline.execute()) << pipeline.diagnostic.text;

	int client = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
	ASSERT_GE(client, 0);
	uint8_t byte = 0;
	ASSERT_EQ(1, recv(client, &byte, sizeof(byte), 0));
	EXPECT_EQ(0xab, byte);
	close(client);
	close(listener);
}

TEST(CoreWire, RejectsInvalidIntegerWireSettings)
{
	run pipeline;
	const char *flow = R"({"format":"stream-pipeline/3","records":{},
		"pipelines":{},"entry":{"name":"main","nodes":[
		{"id":"source","action":"wire.source"},
		{"id":"integer","action":"core.u64.octets",
		 "settings":{"bytes":9,"byte_order":"middle"},"inputs":{
		 "value":{"node":"source","output":"number"}}
		}]}})";
	EXPECT_EQ(SP_ERROR, pipeline.compile(flow));
	EXPECT_NE(nullptr, strstr(pipeline.diagnostic.text,
		"integer octets"));
}

} // namespace
