#include "internal.h"
#include "plugins/json/json_value.h"
#include <stream_pipeline/json_plugin.h>

#include <gtest/gtest.h>

#include <cstring>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace
{

struct producer_fixture {
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};

	producer_fixture()
	{
		EXPECT_EQ(SP_OK,
			sp_registry_init(&registry, true, &diagnostic));
	}

	~producer_fixture()
	{
		sp_graph_destroy(graph);
		sp_registry_destroy(&registry);
	}

	sp_status compile(const char *json)
	{
		return sp_compile(&registry, json, std::strlen(json), &graph,
			&diagnostic);
	}
};

static sp_status publish_u64(
	sp_event_writer *writer, sp_event_permit permit, uint64_t number)
{
	const sp_value *value = sp_make_u64_class(number, 0);
	if (!value)
		return SP_ERROR;
	sp_status result = sp_event_push(writer, permit, &value, 1);
	sp_value_release(value);
	return result;
}

static unsigned batch_polls;
static unsigned released_permits;
static bool saved_permit_rejected;
static sp_event_permit previous_flow_permit;
static unsigned destroyed_values;
static unsigned reset_calls;
static const sp_type_descriptor owned_type = {
	"fixture.owned", SP_LITERAL_NONE, nullptr};

static void destroy_owned(void *data)
{
	++destroyed_values;
	std::free(data);
}

static void reset_owned(void *)
{
	++reset_calls;
}

static sp_status produce_batch(void *state, uint64_t parent, bool first,
	const sp_value *const *inputs, size_t count, sp_event_writer *writer,
	sp_diagnostic *)
{
	EXPECT_EQ(0u, parent);
	EXPECT_EQ(0u, count);
	(void)inputs;
	if (!first)
		return SP_END;
	++batch_polls;
	for (uint64_t number = 1; number <= 4; ++number) {
		sp_event_permit permit;
		if (!sp_event_try_reserve(writer, &permit))
			return SP_END;
		if (publish_u64(writer, permit, number) != SP_OK)
			return SP_ERROR;
	}
	(void)state;
	return SP_END;
}

static sp_status leave_unused(void *, uint64_t, bool first,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	sp_event_permit reserved[3];
	for (size_t i = 0; i < 2; ++i)
		if (!sp_event_try_reserve(writer, reserved + i))
			return SP_ERROR;
	EXPECT_FALSE(sp_event_try_reserve(writer, reserved + 2));
	if (!first) {
		released_permits = 2;
		return SP_END;
	}
	return publish_u64(writer, reserved[1], 7);
}

static sp_status reuse_permit(void *, uint64_t, bool first,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	if (!first)
		return SP_END;
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit) ||
		publish_u64(writer, permit, 4) != SP_OK)
		return SP_ERROR;
	saved_permit_rejected = publish_u64(writer, permit, 5) == SP_ERROR;
	return SP_OK;
}

static sp_status reuse_on_another_flow(void *, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_ERROR;
	if (!previous_flow_permit.serial) {
		previous_flow_permit = permit;
		return SP_END;
	}
	saved_permit_rejected =
		publish_u64(writer, previous_flow_permit, 5) == SP_ERROR;
	return SP_END;
}

static sp_status produce_owned(void *, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	for (unsigned i = 0; i < 2; ++i) {
		sp_event_permit permit;
		if (!sp_event_try_reserve(writer, &permit))
			return SP_ERROR;
		void *data = std::malloc(1);
		if (!data)
			return SP_ERROR;
		sp_backing *backing =
		        sp_backing_create_class(data, destroy_owned, 0);
		if (!backing) {
			std::free(data);
			return SP_ERROR;
		}
		const sp_type_memory memory = {1, 1};
		const char payload = 0;
		const sp_value *value = sp_make_backed_object_class(
			&owned_type, &memory, &payload, backing, 1);
		sp_backing_release(backing);
		if (!value)
			return SP_ERROR;
		sp_status status = sp_event_push(writer, permit, &value, 1);
		sp_value_release(value);
		if (status != SP_OK)
			return status;
	}
	return SP_END;
}

static const sp_port output[] = {{"value", "u64", 0}};
static const sp_port owned_output[] = {{"value", "fixture.owned", 0}};
static sp_status consume_owned(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	EXPECT_NE(nullptr, inputs[0]);
	const sp_value *value = sp_make_u64_class(1, 0);
	sp_status status = emit(context, 0, value);
	sp_value_release(value);
	return status;
}

static sp_status check_owned_release(void *, uint64_t,
	const sp_value *const *, size_t, sp_emit, void *, sp_diagnostic *)
{
	EXPECT_EQ(1u, destroyed_values);
	return SP_OK;
}

static const sp_action owned_consumers[] = {
	{"fixture.consume-owned", "Consume owned", owned_output, 1,
		output, 1, nullptr, 0, 0, nullptr, nullptr, consume_owned,
		nullptr},
	{"fixture.check-release", "Check release", output, 1, nullptr, 0,
		nullptr, 0, 0, nullptr, nullptr, check_owned_release, nullptr}};

static const sp_producer producers[] = {
	{{"fixture.batch", "Batch", nullptr, 0, output, 1, nullptr, 0,
		 SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
		produce_batch, nullptr},
	{{"fixture.unused", "Unused", nullptr, 0, output, 1, nullptr, 0,
		 SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
		leave_unused, nullptr},
	{{"fixture.reuse", "Reuse", nullptr, 0, output, 1, nullptr, 0,
		 SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
		reuse_permit, nullptr},
	{{"fixture.cross-flow", "Cross-flow", nullptr, 0, output, 1,
		 nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
		reuse_on_another_flow, nullptr},
	{{"fixture.owned", "Own values", nullptr, 0, owned_output, 1,
		 nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
		produce_owned, reset_owned}};

static sp_status register_producers_v4(const sp_host_v4 *host)
{
	if (!host || host->abi_version != SP_ABI_V4)
		return SP_ERROR;
	const sp_type_memory owned_memory = {1, 1};
	if (host->add_type(host->context, &owned_type) != SP_OK)
		return SP_ERROR;
	if (host->add_type_memory(host->context, &owned_type, &owned_memory)
		!= SP_OK)
		return SP_ERROR;
	const sp_action_memory memory = {0, 0, 256};
	for (const auto &producer : producers) {
		if (host->add_producer(host->context, &producer) != SP_OK ||
			host->add_action_memory(host->context, &producer.action,
				&memory) != SP_OK)
			return SP_ERROR;
	}
	for (const auto &action : owned_consumers) {
		if (host->add_action(host->context, &action) != SP_OK ||
		    host->add_action_memory(host->context, &action, &memory) !=
		            SP_OK)
			return SP_ERROR;
	}
	return SP_OK;
}

static sp_status plan_fixture(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *)
{
	*memory = {};
	for (size_t i = 0; i < output_count; ++i)
		outputs[i] = {true, !strcmp(output_types[i], "fixture.owned")
		                            ? 1u
		                            : 0u};
	return SP_OK;
}

static sp_status register_producers(const sp_host_v5 *host)
{
	const sp_type_memory owned_memory = {1, 1};
	const sp_action_memory memory = {};
	static const sp_allocation_class number_class[] = {
		{sp_value_allocation_size(0), 0, 1}};
	static const sp_allocation_class owned_classes[] = {
		{sp_backing_allocation_size(), 0, 1},
		{sp_backed_object_allocation_size(1), 0, 1}};
	if (host->add_type(host->context, &owned_type) != SP_OK ||
	    host->add_type_memory(host->context, &owned_type, &owned_memory) !=
	            SP_OK ||
	    host->add_backing_destructor(host->context, destroy_owned) != SP_OK)
		return SP_ERROR;
	for (size_t i = 0; i < sizeof(producers) / sizeof(producers[0]); ++i) {
		const auto *producer = &producers[i];
		const auto *classes = i == 4 ? owned_classes : number_class;
		size_t count =
		        i == 4 ? sizeof(owned_classes) /
		                         sizeof(owned_classes[0])
		               : sizeof(number_class) / sizeof(number_class[0]);
		if (host->add_producer(host->context, producer) != SP_OK ||
		    host->add_action_memory(host->context, &producer->action,
		                            &memory) != SP_OK ||
		    host->add_memory_plan(host->context, &producer->action,
		                          plan_fixture) != SP_OK ||
		    host->add_allocation_classes(host->context,
		                                 &producer->action, classes,
		                                 count) != SP_OK ||
		    host->require_class_outputs(host->context,
		                                &producer->action) != SP_OK ||
		    host->require_class_allocations(host->context,
		                                    &producer->action) != SP_OK)
			return SP_ERROR;
	}
	for (const auto &action : owned_consumers) {
		if (host->add_action(host->context, &action) != SP_OK ||
		    host->add_action_memory(host->context, &action, &memory) !=
		            SP_OK ||
		    host->add_memory_plan(host->context, &action,
		                          plan_fixture) != SP_OK ||
		    host->require_class_allocations(host->context, &action) !=
		            SP_OK)
			return SP_ERROR;
		if (action.output_count &&
		    (host->add_allocation_classes(host->context, &action,
		                                  number_class, 1) != SP_OK ||
		     host->require_class_outputs(host->context, &action) !=
		             SP_OK))
			return SP_ERROR;
	}
	return SP_OK;
}

enum result_case {
	COMPLETE, MISSING_PORT, DUPLICATE_PORT, WRONG_TYPE, FAILURE
};
static result_case behavior;

static sp_status publish_result(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit emit, void *context,
	sp_diagnostic *)
{
	if (emit(context, 0, inputs[0]) != SP_OK)
		return SP_ERROR;
	switch (behavior) {
	case COMPLETE:
		return emit(context, 1, inputs[0]);
	case MISSING_PORT:
		break;
	case DUPLICATE_PORT:
		EXPECT_EQ(SP_ERROR, emit(context, 0, inputs[0]));
		break;
	case WRONG_TYPE:
		EXPECT_EQ(SP_ERROR, emit(context, 1, inputs[1]));
		break;
	case FAILURE:
		return SP_ERROR;
	}
	return SP_OK;
}

static sp_status register_result_fixture(const sp_host_v5 *host)
{
	static const sp_port inputs[] = {
		{"value", "u64", 0}, {"wrong", "bool", 0}};
	static const sp_port outputs[] = {
		{"first", "u64", 0}, {"second", "u64", 0}};
	static const sp_action action = {"fixture.result", "Result", inputs, 2,
		outputs, 2, nullptr, 0, 0, nullptr, nullptr, publish_result,
		nullptr};
	if (host->add_action(host->context, &action) != SP_OK ||
	    host->add_memory_plan(host->context, &action,
			plan_fixture) != SP_OK)
		return SP_ERROR;
	return host->require_class_allocations(host->context, &action);
}

static void check_result(result_case test, sp_pump_status expected)
{
	producer_fixture run;
	behavior = test;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_result_fixture, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"result","action":"fixture.result","inputs":{
			"value":{"node":"source","output":"value"},
			"wrong":{"type":"bool","value":true}}}]})"))
		<< run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	sp_pump_event event = {};
	EXPECT_EQ(expected, sp_graph_pump(run.graph, nullptr, nullptr, nullptr,
		&event, &run.diagnostic)) << run.diagnostic.text;
	if (expected == SP_PUMP_ERROR) {
		EXPECT_EQ(0u, event.id);
		EXPECT_NE(nullptr, std::strstr(run.diagnostic.text, "result"));
		EXPECT_EQ(SP_PUMP_ERROR, sp_graph_pump(run.graph, nullptr,
			nullptr, nullptr, &event, &run.diagnostic));
	} else {
		EXPECT_EQ(test == FAILURE, event.failed);
	}
}

TEST(ActionResults, PublishesAllPortsOrReturnsEventFailure)
{
	check_result(COMPLETE, SP_PUMP_EVENT);
	check_result(FAILURE, SP_PUMP_EVENT);
}

TEST(ActionResults, StopsForMalformedResultEvenWithUnwiredOutputs)
{
	check_result(MISSING_PORT, SP_PUMP_ERROR);
	check_result(DUPLICATE_PORT, SP_PUMP_ERROR);
	check_result(WRONG_TYPE, SP_PUMP_ERROR);
}

static sp_status missing_legacy_output(void *, uint64_t,
	const sp_value *const *, size_t, sp_emit, void *, sp_diagnostic *)
{
	return SP_OK;
}

static sp_status incomplete_batch(void *, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit) ||
		publish_u64(writer, permit, 1) != SP_OK ||
		!sp_event_try_reserve(writer, &permit))
		return SP_ERROR;
	const sp_value *missing = nullptr;
	EXPECT_EQ(SP_ERROR, sp_event_push(writer, permit, &missing, 1));
	return SP_END;
}

static sp_status register_incomplete(const sp_host_v5 *host)
{
	static const sp_action legacy = {"fixture.legacy", "Legacy", nullptr,
		0, output, 1, nullptr, 0, SP_SOURCE, nullptr, nullptr,
		missing_legacy_output, nullptr};
	static const sp_producer producer = {
		{"fixture.incomplete", "Incomplete", nullptr, 0, output, 1,
			nullptr, 0, SP_SOURCE}, incomplete_batch, nullptr};
	static const sp_allocation_class numbers = {
		sp_value_allocation_size(0), 0, 1};
	if (host->add_action(host->context, &legacy) != SP_OK ||
		host->add_producer(host->context, &producer) != SP_OK ||
		host->add_allocation_classes(host->context, &producer.action,
			&numbers, 1) != SP_OK)
		return SP_ERROR;
	for (const sp_action *action : {&legacy, &producer.action})
		if (host->add_memory_plan(host->context, action, plan_fixture)
				!= SP_OK ||
			host->require_class_allocations(host->context, action)
				!= SP_OK)
			return SP_ERROR;
	return SP_OK;
}

TEST(ActionResults, DiscardsBatchAndStopsOnMissingRequiredSourceOutput)
{
	for (auto name : {"fixture.legacy", "fixture.incomplete"}) {
		producer_fixture run;
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
			register_incomplete, &run.diagnostic));
		std::string flow = R"({"format":"stream-pipeline/1",)"
			R"("event_queue_capacity":2,)"
			R"("nodes":[{"id":"source","action":")";
		flow += name;
		flow += R"("}]})";
		ASSERT_EQ(SP_OK, run.compile(flow.c_str()))
			<< run.diagnostic.text;
		ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
		size_t initial = sp_graph_live_allocations(run.graph);
		sp_pump_event event = {};
		EXPECT_EQ(SP_PUMP_ERROR, sp_graph_pump(run.graph, nullptr,
			nullptr, nullptr, &event, &run.diagnostic));
		EXPECT_NE(nullptr, std::strstr(run.diagnostic.text, "source"));
		EXPECT_NE(nullptr, std::strstr(run.diagnostic.text, "value"));
		EXPECT_EQ(0u, event.id);
		EXPECT_EQ(initial, sp_graph_live_allocations(run.graph));
	}
}

TEST(ProducerAbi, RegistersLegacyProducerDescriptors)
{
	producer_fixture run;
	EXPECT_EQ(SP_OK, sp_registry_register_v4(&run.registry,
		register_producers_v4, &run.diagnostic));
}

TEST(ProducerAbi, DispatchesAWholeBatchBeforePollingTheNextRoot)
{
	producer_fixture run;
	batch_polls = 0;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/1","event_queue_capacity":2,"nodes":[
		{"id":"a","action":"fixture.batch"},
		{"id":"b","action":"fixture.batch"}]})"))
		<< run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	std::vector<std::string> reports;
	const auto report = [](void *user, const sp_outcome *outcome) {
		static_cast<std::vector<std::string> *>(user)->emplace_back(
			outcome->node);
	};
	for (uint64_t id = 1; id <= 4; ++id) {
		sp_pump_event event = {};
		ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr,
			report, &reports, &event, &run.diagnostic));
		EXPECT_EQ(id, event.id);
		EXPECT_FALSE(event.failed);
		EXPECT_EQ(id <= 2 ? 1u : 2u, batch_polls);
	}
	EXPECT_EQ((std::vector<std::string>{"a", "a", "b", "b"}), reports);
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, nullptr,
		nullptr, nullptr, &run.diagnostic));
}

TEST(ProducerAbi, ReturnsUnusedPermitsBeforeTheNextBatch)
{
	producer_fixture run;
	released_permits = 0;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/1","event_queue_capacity":2,"nodes":[
		{"id":"source","action":"fixture.unused"}]})"))
		<< run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_graph_run(run.graph, 0, nullptr, nullptr, nullptr,
		&run.diagnostic));
	EXPECT_EQ(2u, released_permits);
}

TEST(ProducerAbi, RejectsReusingAPermitAndDiscardsTheInvalidBatch)
{
	producer_fixture run;
	saved_permit_rejected = false;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"fixture.reuse"}]})"))
		<< run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
		nullptr, &event, &run.diagnostic));
	EXPECT_EQ(1u, event.id);
	EXPECT_TRUE(event.failed);
	EXPECT_TRUE(saved_permit_rejected);
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, nullptr,
		nullptr, nullptr, &run.diagnostic));
}

TEST(ProducerAbi, RejectsPermitsFromAnotherFlow)
{
	previous_flow_permit = {};
	saved_permit_rejected = false;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"fixture.cross-flow"}]})";
	producer_fixture first;
	producer_fixture second;
	for (auto *run : {&first, &second}) {
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&run->registry,
			register_producers, &run->diagnostic));
		ASSERT_EQ(SP_OK, run->compile(flow)) << run->diagnostic.text;
		ASSERT_EQ(SP_OK, sp_graph_open(run->graph, &run->diagnostic));
	}
	ASSERT_EQ(SP_PUMP_END, sp_graph_pump(first.graph, nullptr, nullptr,
		nullptr, nullptr, &first.diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(second.graph, nullptr, nullptr,
		nullptr, &event, &second.diagnostic));
	EXPECT_TRUE(event.failed);
	EXPECT_TRUE(saved_permit_rejected);
}

TEST(ProducerAbi, ClearsThePermitWhenThereIsNoWriter)
{
	sp_event_permit invalid = {1, 2};
	EXPECT_FALSE(sp_event_try_reserve(nullptr, &invalid));
	EXPECT_EQ(0u, invalid.slot);
	EXPECT_EQ(0u, invalid.serial);
}

TEST(ProducerAbi, ReleasesThePendingBatchAtTheRunLimit)
{
	producer_fixture run;
	destroyed_values = 0;
	reset_calls = 0;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/1","event_queue_capacity":2,"nodes":[
		{"id":"source","action":"fixture.owned"}]})"))
		<< run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_graph_run(run.graph, 1, nullptr, nullptr, nullptr,
		&run.diagnostic));
	EXPECT_EQ(2u, destroyed_values);
	EXPECT_EQ(1u, reset_calls);
}

TEST(ProducerAbi, ReleasesValuesAfterTheLastConsumer)
{
	producer_fixture run;
	destroyed_values = 0;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/1","event_queue_capacity":2,"nodes":[
		{"id":"source","action":"fixture.owned"},
		{"id":"consume","action":"fixture.consume-owned",
		 "inputs":{"value":{"node":"source","output":"value"}}},
		{"id":"check","action":"fixture.check-release",
		 "inputs":{"value":{"node":"consume","output":"value"}}}
		]})")) << run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
		nullptr, &event, &run.diagnostic));
	EXPECT_FALSE(event.failed);
}

static unsigned planned_cards;

static sp_status plan_text(sp_settings, const char *const *input_types,
	const sp_value_bound *inputs, size_t input_count,
	const char *const *output_types, sp_value_bound *outputs,
	size_t output_count, sp_action_memory *, sp_diagnostic *)
{
	EXPECT_EQ(1u, input_count);
	EXPECT_EQ(1u, output_count);
	EXPECT_STREQ("text", input_types[0]);
	EXPECT_STREQ("text", output_types[0]);
	EXPECT_TRUE(inputs[0].bounded);
	EXPECT_EQ(5u, inputs[0].bytes);
	outputs[0] = inputs[0];
	++planned_cards;
	return SP_OK;
}

static sp_status echo_text(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	sp_span text = sp_get_span(inputs[0]);
	return sp_emit_owned(emit, context, 0, sp_make_text_class(
		reinterpret_cast<const char *>(text.data), text.size, 0));
}

static sp_status register_planned_text(const sp_host_v5 *host)
{
	static const sp_port port[] = {{"value", "text", 0}};
	static const sp_action action = {"fixture.planned-text", "Planned text",
		port, 1, port, 1, nullptr, 0, 0, nullptr, nullptr,
		echo_text, nullptr};
	static const sp_action_memory memory = {};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	if (host->add_action(host->context, &action) != SP_OK ||
		host->add_action_memory(host->context, &action, &memory) !=
			SP_OK)
		return SP_ERROR;
	return host->add_memory_plan(host->context, &action, plan_text) ==
	                               SP_OK &&
	                       host->add_allocation_classes(host->context,
	                                                    &action, classes,
	                                                    1) == SP_OK &&
	                       host->require_class_outputs(host->context,
	                                                   &action) == SP_OK &&
	                       host->require_class_allocations(host->context,
	                                                       &action) == SP_OK
	               ? SP_OK
	               : SP_ERROR;
}

TEST(ProducerAbi, PlansOutputBoundsInDependencyOrder)
{
	producer_fixture run;
	planned_cards = 0;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_planned_text, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"second","action":"fixture.planned-text",
		 "inputs":{"value":{"node":"first","output":"value"}}},
		{"id":"first","action":"fixture.planned-text",
		 "inputs":{"value":{"type":"text","value":"hello"}}}
		]}})")) << run.diagnostic.text;
	EXPECT_EQ(2u, planned_cards);
}

TEST(ProducerAbi, PropagatesBoundsThroughForwardingCards)
{
	producer_fixture run;
	planned_cards = 0;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_planned_text, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"constant","action":"core.constant",
		 "settings":{"type":"text"},"inputs":{"value":{
		 "type":"text","value":"hello"}}},
		{"id":"condition","action":"core.condition",
		 "settings":{"type":"text"},"inputs":{
		 "test":{"type":"bool","value":true},
		 "value":{"node":"constant","output":"value"}}},
		{"id":"fallback","action":"core.fallback",
		 "settings":{"type":"text"},"inputs":{
		 "item.0":{"node":"condition","output":"true"},
		 "item.1":{"node":"condition","output":"false"}}},
		{"id":"present","action":"optional.default","inputs":{
		 "value":{"node":"fallback","output":"value"},
		 "fallback":{"type":"text","value":""}}},
		{"id":"result","action":"fixture.planned-text",
		 "inputs":{"value":{"node":"present","output":"value"}}}
		]}})")) << run.diagnostic.text;
	EXPECT_EQ(1u, planned_cards);
}

static sp_status plan_three_bytes(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *, sp_diagnostic *)
{
	outputs[0] = {true, 3};
	return SP_OK;
}

static sp_status produce_long_text(void *, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	const sp_value *value = sp_make_text_class("four", 4, 0);
	sp_status status = sp_event_push(writer, permit, &value, 1);
	sp_value_release(value);
	return status;
}

static sp_status register_short_text(const sp_host_v5 *host)
{
	static const sp_port port[] = {{"value", "text", 0}};
	static const sp_action action = {"fixture.short-text", "Short text",
		port, 1, port, 1, nullptr, 0, 0, nullptr, nullptr,
		echo_text, nullptr};
	static const sp_producer producer = {
		{"fixture.short-source", "Short source", nullptr, 0, port, 1,
			nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr,
			nullptr},
		produce_long_text, nullptr};
	static const sp_action_memory memory = {};
	static const sp_allocation_class classes[] = {
		{sp_value_allocation_size(5), 0, 1}};
	if (host->add_action(host->context, &action) != SP_OK ||
		host->add_action_memory(host->context, &action, &memory) !=
			SP_OK ||
		host->add_memory_plan(host->context, &action,
			plan_three_bytes) != SP_OK ||
		host->add_producer(host->context, &producer) != SP_OK ||
		host->add_action_memory(host->context, &producer.action,
			&memory) != SP_OK)
		return SP_ERROR;
	if (host->add_memory_plan(host->context, &producer.action,
	                          plan_three_bytes) != SP_OK ||
	    host->add_allocation_classes(host->context, &action, classes, 1) !=
	            SP_OK ||
	    host->require_class_outputs(host->context, &action) != SP_OK ||
	    host->require_class_allocations(host->context, &action) != SP_OK ||
	    host->add_allocation_classes(host->context, &producer.action,
	                                 classes, 1) != SP_OK)
		return SP_ERROR;
	return host->require_class_outputs(host->context, &producer.action) ==
	                               SP_OK &&
	                       host->require_class_allocations(
	                               host->context, &producer.action) == SP_OK
	               ? SP_OK
	               : SP_ERROR;
}

TEST(ProducerAbi, RejectsProducerEventsBeyondTheirPlannedByteBound)
{
	producer_fixture run;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_short_text, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"fixture.short-source"}]}})"))
		<< run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
		nullptr, &event, &run.diagnostic));
	EXPECT_TRUE(event.failed);
}

TEST(ProducerAbi, RejectsActionOutputsBeyondTheirPlannedByteBound)
{
	producer_fixture run;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_short_text, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"output","action":"fixture.short-text",
		 "inputs":{"value":{"type":"text","value":"four"}}}]}})"))
		<< run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
		nullptr, &event, &run.diagnostic));
	EXPECT_TRUE(event.failed);
}

TEST(JsonProducer, NestedViewsKeepTheirSharedDocumentAlive)
{
	const char input[] = R"({"a":[{"b":5},null]})";
	unsigned frees = 0;
	yyjson_alc allocator = {
		[](void *, size_t size) { return malloc(size); },
		[](void *, void *data, size_t, size_t size) {
			return realloc(data, size);
		},
		[](void *context, void *data) {
			if (data)
				++*static_cast<unsigned *>(context);
			free(data);
		},
		&frees};
	yyjson_doc *doc = yyjson_read_opts(const_cast<char *>(input),
		sizeof(input) - 1, 0, &allocator, nullptr);
	ASSERT_NE(nullptr, doc);
	sp_value *root = sp_json_from_doc(doc);
	ASSERT_NE(nullptr, root);
	yyjson_doc *other = yyjson_read("0", 1, 0);
	ASSERT_NE(nullptr, other);
	EXPECT_EQ(nullptr, sp_json_child(root, yyjson_doc_get_root(other)));
	yyjson_doc_free(other);
	yyjson_val *object = yyjson_ptr_get(sp_get_json(root), "/a/0");
	ASSERT_NE(nullptr, object);
	sp_value *child = sp_json_child(root, object);
	ASSERT_NE(nullptr, child);
	sp_value *leaf = sp_json_child(child, yyjson_obj_get(sp_get_json(child),
		"b"));
	ASSERT_NE(nullptr, leaf);
	EXPECT_EQ(sp_unsafe_get_backing(root, "json"),
		sp_unsafe_get_backing(leaf, "json"));
	const unsigned initial_frees = frees;
	sp_value_release(root);
	sp_value_release(child);
	EXPECT_EQ(initial_frees, frees);
	EXPECT_EQ(5u, yyjson_get_uint(sp_get_json(leaf)));
	sp_value_release(leaf);
	EXPECT_GT(frees, initial_frees);
}

TEST(JsonProducer, ContentBoundCoversMutableDocumentsAndEscaping)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	ASSERT_NE(nullptr, doc);
	yyjson_mut_val *root = yyjson_mut_obj(doc);
	ASSERT_NE(nullptr, root);
	yyjson_mut_doc_set_root(doc, root);
	const char escaped[] = {'\1', '\2', '\n', '"', '\\'};
	ASSERT_TRUE(yyjson_mut_obj_add_strn(doc, root, "escaped", escaped,
		sizeof(escaped)));
	ASSERT_TRUE(yyjson_mut_obj_add_real(doc, root, "number",
		std::numeric_limits<double>::max()));
	sp_value *value = sp_json_from_mut(doc);
	ASSERT_NE(nullptr, value);
	size_t content = 0;
	ASSERT_TRUE(sp_json_content_bound(value, &content));
	size_t serialized_size = 0;
	char *serialized = yyjson_val_write(sp_get_json(value), 0,
		&serialized_size);
	ASSERT_NE(nullptr, serialized);
	EXPECT_LE(serialized_size, content * 32u + 32u);
	free(serialized);
	sp_value *child = sp_json_child(value,
		yyjson_obj_get(sp_get_json(value), "escaped"));
	ASSERT_NE(nullptr, child);
	size_t child_content = 0;
	ASSERT_TRUE(sp_json_content_bound(child, &child_content));
	EXPECT_EQ(content, child_content);
	EXPECT_LE(yyjson_get_len(sp_get_json(child)), child_content);
	sp_value_release(value);
	sp_value_release(child);
}

TEST(JsonProducer, YieldsAfterABoundedBatchEvenWhenTheQueueHasRoom)
{
	producer_fixture run;
	/* This directly calls the producer without a graph allocation scope.
	 * Exercise the shared batching logic through the legacy registration.
	 */
	sp_registry_destroy(&run.registry);
	ASSERT_EQ(SP_OK,
	          sp_registry_init(&run.registry, false, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v4(&run.registry,
		sp_json_register_v4, &run.diagnostic));
	const sp_producer *producer = nullptr;
	for (size_t i = 0; i < run.registry.count; ++i) {
		const sp_action *action = run.registry.actions[i];
		if (!std::strcmp(action->name, "json.array-items"))
			producer = sp_registry_producer(&run.registry, action);
	}
	ASSERT_NE(nullptr, producer);
	const char input[] = "[0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17]";
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> document(
		yyjson_read(input, sizeof(input) - 1, 0), yyjson_doc_free);
	ASSERT_NE(nullptr, document);
	std::unique_ptr<sp_value, decltype(&sp_value_release)> array(
		sp_from_json(&run.registry, "json",
			yyjson_doc_get_root(document.get()), &run.diagnostic),
		sp_value_release);
	ASSERT_NE(nullptr, array);
	const sp_value *inputs[] = {array.get()};
	void *state = nullptr;
	ASSERT_EQ(SP_OK, producer->action.prepare(&state, {}, nullptr, 0,
		&run.diagnostic));
	std::unique_ptr<void, sp_destroy> cursor(
		state, producer->action.destroy);
	struct queue {
		size_t room;
		uint64_t next;
	} pending = {18, 0};
	sp_event_writer writer = {&pending,
		[](void *context, sp_event_permit *permit) {
			auto *queue = static_cast<struct queue *>(context);
			if (!queue->room)
				return false;
			--queue->room;
			*permit = {1, 1};
			return true;
		},
		[](void *context, sp_event_permit, const sp_value *const *out,
			size_t count) {
			auto *queue = static_cast<struct queue *>(context);
			EXPECT_EQ(2u, count);
			if (count != 2)
				return SP_ERROR;
			EXPECT_EQ(queue->next++, sp_get_u64(out[1]));
			return SP_OK;
		}};
	EXPECT_EQ(SP_OK, producer->poll(cursor.get(), 1, true, inputs, 1,
		&writer, &run.diagnostic));
	EXPECT_EQ(16u, pending.next);
	EXPECT_EQ(2u, pending.room);
	pending.room = 0;
	EXPECT_EQ(SP_IDLE, producer->poll(cursor.get(), 1, false, inputs, 1,
		&writer, &run.diagnostic));
	EXPECT_EQ(16u, pending.next);
	pending.room = 2;
	EXPECT_EQ(SP_END, producer->poll(cursor.get(), 1, false, inputs, 1,
		&writer, &run.diagnostic));
	EXPECT_EQ(18u, pending.next);
}

TEST(ProducerCompiler, RejectsConnectionsAcrossEventDomains)
{
	producer_fixture run;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	EXPECT_EQ(SP_ERROR, run.compile(R"({
		"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"items","action":"json.array-items",
		"inputs":{"value":{"type":"json","value":[1,2]}}},
		{"id":"join","action":"tuple.pack2","inputs":{
		"first":{"node":"source","output":"value"},
		"second":{"node":"items","output":"value"}}}]})"));
	EXPECT_NE(nullptr, std::strstr(run.diagnostic.text, "event domains"));
}

struct observed_item {
	uint64_t id;
	uint64_t index;
	uint64_t value;
};

static std::vector<observed_item> observed_items;

static sp_status observe_item(void *, uint64_t id, const sp_value *const *in,
	size_t, sp_emit, void *, sp_diagnostic *)
{
	observed_items.push_back({id, sp_get_u64(sp_get_item(in[0], 0)),
		sp_get_u64(sp_get_item(in[0], 1))});
	return SP_OK;
}

static sp_status register_item_sink(const sp_host_v5 *host)
{
	static const sp_port pair[] = {{"item", "tuple<u64,u64>", 0}};
	static const sp_action action = {"fixture.observe-item", "Observe item",
		pair, 1, nullptr, 0, nullptr, 0, 0, nullptr, nullptr,
		observe_item, nullptr};
	if (host->add_action(host->context, &action) != SP_OK ||
	    host->add_memory_plan(host->context, &action, plan_fixture) != SP_OK)
		return SP_ERROR;
	return host->require_class_allocations(host->context, &action);
}

TEST(ArrayProducer, ReusesCapacityOneAcrossNestedRows)
{
	producer_fixture run;
	observed_items.clear();
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_item_sink, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"rows","action":"array.each","inputs":{"array":{
		  "type":"u64[2][2]","value":[[11,12],[13,14]]}}},
		{"id":"row","action":"tuple.unpack2","inputs":{
		  "tuple":{"node":"rows","output":"value"}}},
		{"id":"cells","action":"array.each","inputs":{
		  "array":{"node":"row","output":"second"}}},
		{"id":"seen","action":"fixture.observe-item","inputs":{
		  "item":{"node":"cells","output":"value"}}},
		{"id":"empty","action":"array.each","inputs":{"array":{
		  "type":"u64[0]","value":[]}}},
		{"id":"empty_sink","action":"fixture.observe-item","inputs":{
		  "item":{"node":"empty","output":"value"}}}
		]}})")) << run.diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
	ASSERT_EQ(SP_OK, sp_graph_run(run.graph, 0, nullptr, nullptr, nullptr,
		&run.diagnostic)) << run.diagnostic.text;
	ASSERT_EQ(4u, observed_items.size());
	for (size_t i = 0; i < observed_items.size(); ++i) {
		EXPECT_EQ(11 + i, observed_items[i].value);
		EXPECT_EQ(i % 2, observed_items[i].index);
		if (i)
			EXPECT_GT(observed_items[i].id, observed_items[i - 1].id);
	}
}

TEST(ArrayProducer, ReservesTheSameProducerStorageForLongerInputs)
{
	size_t overhead = 0;
	for (size_t length : {2u, 128u}) {
		std::string type = "u64[" + std::to_string(length) + "]";
		std::string numbers = "1";
		for (size_t i = 1; i < length; ++i)
			numbers += ",1";
		std::string flow = R"({"format":"stream-pipeline/3",
			"records":{},"pipelines":{},"event_queue_capacity":1,
			"entry":{"name":"main","nodes":[
			{"id":"source","action":"fixture.batch"},
			{"id":"data","action":"core.constant","settings":{
			"type":")" + type + R"("},"inputs":{"value":{"type":")" +
			type + R"(","value":[)" + numbers + "]}}}";
		size_t baseline = 0;
		for (bool iterator : {false, true}) {
			producer_fixture run;
			ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
				register_producers, &run.diagnostic));
			if (iterator)
				flow += R"(,{"id":"each","action":"array.each",
					"inputs":{"array":{
					"node":"data","output":"value"}}})";
			ASSERT_EQ(SP_OK, run.compile((flow + "]}}").c_str()))
				<< run.diagnostic.text;
			size_t bytes = sp_graph_memory_bytes(run.graph);
			if (!iterator) {
				baseline = bytes;
				continue;
			}
			ASSERT_GT(bytes, baseline);
			if (!overhead)
				overhead = bytes - baseline;
			else
				EXPECT_EQ(overhead, bytes - baseline);
		}
	}
}

TEST(ArrayProducer, ForwardsMaximumTextItemBoundFromLiteralsAndBuiltLists)
{
	for (bool assemble : {false, true}) {
		producer_fixture run;
		planned_cards = 0;
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
			register_producers, &run.diagnostic));
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
			register_planned_text, &run.diagnostic));
		std::string flow = R"({"format":"stream-pipeline/3",
			"records":{},"pipelines":{},"entry":{
			"name":"main","nodes":[
			{"id":"source","action":"fixture.batch"},)";
		if (assemble)
			flow += R"({"id":"list","action":"array.make",
				"settings":{"type":"text"},"inputs":{
				"item.0":{"type":"text","value":"1"},
				"item.1":{"type":"text","value":"12345"}}},)";
		flow += R"({"id":"each","action":"array.each","inputs":{
			"array":)";
		flow += assemble ? R"({"node":"list","output":"array"})" :
			R"({"type":"text[2]","value":["1","12345"]})";
		flow += R"(}},{"id":"pair","action":"tuple.unpack2","inputs":{
			"tuple":{"node":"each","output":"value"}}},
			{"id":"check","action":"fixture.planned-text","inputs":{
			"value":{"node":"pair","output":"second"}}},
			{"id":"bytes","action":"core.cast",
			"settings":{"type":"octets"},"inputs":{
			"value":{"node":"pair","output":"second"}}}]}})";
		ASSERT_EQ(SP_OK, run.compile(flow.c_str()))
			<< run.diagnostic.text;
		EXPECT_EQ(1u, planned_cards);
		EXPECT_EQ(0u, sp_graph_buffer_pool_bytes(run.graph));
		ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diagnostic));
		EXPECT_EQ(SP_OK, sp_graph_run(run.graph, 0, nullptr, nullptr,
			nullptr, &run.diagnostic)) << run.diagnostic.text;
	}
}

TEST(ArrayProducer, EmptyTextListNeedsNoBufferForItsChildren)
{
	producer_fixture run;
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
		register_producers, &run.diagnostic));
	ASSERT_EQ(SP_OK, run.compile(R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"each","action":"array.each","inputs":{"array":{
			"type":"text[0]","value":[]}}},
		{"id":"parts","action":"tuple.unpack2","inputs":{
			"tuple":{"node":"each","output":"value"}}},
		{"id":"cast","action":"core.cast","settings":{"type":"octets"},
			"inputs":{"value":{"node":"parts","output":"second"}}}
		]}})")) << run.diagnostic.text;
	EXPECT_EQ(0u, sp_graph_buffer_pool_bytes(run.graph));
}

TEST(ArrayProducer, RequiresExactItemsInLegacyFlows)
{
	const char *head = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"items","action":"array.each","inputs":{"array":{
			"type":")";
	for (const char *type : {"u64[1]", "u64[]"}) {
		producer_fixture run;
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&run.registry,
			register_producers, &run.diagnostic));
		std::string flow = std::string(head) + type +
			R"(","value":[42]}}}]})";
		if (!strcmp(type, "u64[1]"))
			EXPECT_EQ(SP_OK, run.compile(flow.c_str()))
				<< run.diagnostic.text;
		else {
			EXPECT_EQ(SP_ERROR, run.compile(flow.c_str()));
			EXPECT_NE(nullptr, strstr(run.diagnostic.text,
				"requires an exact list"));
		}
	}
}

}
