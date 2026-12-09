#include "internal.h"

#include <gtest/gtest.h>

#include <cstring>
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
	const sp_value *value = sp_make_u64(number);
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
	sp_deallocate(data);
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
		void *data = sp_allocate(1);
		const sp_value *value =
			sp_make_typed_object(&owned_type, data, destroy_owned);
		if (!value) {
			sp_deallocate(data);
			return SP_ERROR;
		}
		sp_status status = sp_event_push(writer, permit, &value, 1);
		sp_value_release(value);
		if (status != SP_OK)
			return status;
	}
	return SP_END;
}

static const sp_port output[] = {{"value", "u64", 0}};
static const sp_port owned_output[] = {{"value", "fixture.owned", 0}};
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

static sp_status register_producers(const sp_host_v4 *host)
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
	return SP_OK;
}

TEST(ProducerAbi, DispatchesAWholeBatchBeforePollingTheNextRoot)
{
	producer_fixture run;
	batch_polls = 0;
	ASSERT_EQ(SP_OK, sp_registry_register_v4(&run.registry,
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
	ASSERT_EQ(SP_OK, sp_registry_register_v4(&run.registry,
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
	ASSERT_EQ(SP_OK, sp_registry_register_v4(&run.registry,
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
		ASSERT_EQ(SP_OK, sp_registry_register_v4(&run->registry,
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
	ASSERT_EQ(SP_OK, sp_registry_register_v4(&run.registry,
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

TEST(JsonProducer, YieldsAfterABoundedBatchEvenWhenTheQueueHasRoom)
{
	producer_fixture run;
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
	ASSERT_EQ(SP_OK, sp_registry_register_v4(&run.registry,
		register_producers, &run.diagnostic));
	EXPECT_EQ(SP_ERROR, run.compile(R"({
		"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"fixture.batch"},
		{"id":"items","action":"json.array-items",
		"inputs":{"value":{"type":"json","value":[1,2]}}},
		{"id":"join","action":"core.join","inputs":{
		"item.0":{"node":"source","output":"value"},
		"item.1":{"node":"items","output":"value"}}}]})"));
	EXPECT_NE(nullptr, std::strstr(run.diagnostic.text, "event domains"));
}

}
