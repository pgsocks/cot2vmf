#include "internal.h"
#include "memory.h"

#include <gtest/gtest.h>

#include <cstring>

namespace
{

struct pool_scope {
	sp_memory_pool *pool;
	sp_memory_pool *previous;

	explicit pool_scope(size_t bytes) :
		pool(sp_memory_pool_create(bytes)),
		previous(sp_memory_use(pool))
	{
	}

	~pool_scope()
	{
		sp_memory_use(previous);
		sp_memory_pool_release(pool);
	}
};

TEST(FlowMemory, ExhaustionDoesNotFallBackToTheHostAllocator)
{
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_reservation(sp_value_storage_size(), 2, &bytes));
	{
		pool_scope scope(bytes);
		ASSERT_NE(nullptr, scope.pool);
		const sp_value *first = sp_make_u64(12);
		const sp_value *second = sp_make_bool(true);
		EXPECT_NE(nullptr, first);
		EXPECT_NE(nullptr, second);
		EXPECT_EQ(nullptr, sp_make_u64(34));
		sp_value_release(first);
		first = sp_make_u64(56);
		EXPECT_NE(nullptr, first);
		EXPECT_EQ(56u, sp_get_u64(first));
		sp_value_release(first);
		sp_value_release(second);
	}
	const sp_value *standalone = sp_make_u64(78);
	EXPECT_NE(nullptr, standalone);
	sp_value_release(standalone);
}

TEST(FlowMemory, ReleasedBlocksCoalesceAndResizePreservesDataOnFailure)
{
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_reservation(128, 3, &bytes));
	pool_scope scope(bytes);
	ASSERT_NE(nullptr, scope.pool);
	auto *first = static_cast<char *>(sp_allocate(128));
	void *middle = sp_allocate(128);
	void *last = sp_allocate(128);
	ASSERT_NE(nullptr, first);
	ASSERT_NE(nullptr, middle);
	ASSERT_NE(nullptr, last);
	memcpy(first, "retained", sizeof("retained"));
	EXPECT_EQ(nullptr, sp_resize(first, 256));
	EXPECT_STREQ("retained", first);
	sp_deallocate(middle);
	sp_deallocate(last);
	auto *larger = static_cast<char *>(sp_resize(first, 256));
	EXPECT_NE(nullptr, larger);
	if (larger)
		EXPECT_STREQ("retained", larger);
	sp_deallocate(larger ? larger : first);
	void *merged = sp_allocate(3 * 128);
	EXPECT_NE(nullptr, merged);
	sp_deallocate(merged);
}

TEST(FlowMemory, AValueCanOutliveItsPoolOwner)
{
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_reservation(sp_value_storage_size(), 1, &bytes));
	const sp_value *value;
	{
		pool_scope scope(bytes);
		ASSERT_NE(nullptr, scope.pool);
		value = sp_make_u64(42);
		ASSERT_NE(nullptr, value);
	}
	EXPECT_EQ(42u, sp_get_u64(value));
	sp_value_release(value);
}

TEST(FlowMemory, SizeArithmeticRejectsOverflow)
{
	size_t bytes = 17;
	EXPECT_FALSE(sp_memory_reservation(SIZE_MAX, 1, &bytes));
	EXPECT_FALSE(sp_memory_reservation(4, SIZE_MAX, &bytes));
	EXPECT_FALSE(sp_memory_required(SIZE_MAX, 1, &bytes));
	EXPECT_FALSE(sp_memory_required(4, SIZE_MAX, &bytes));
	EXPECT_EQ(17u, bytes);
	EXPECT_EQ(nullptr, sp_allocate_zeroed(SIZE_MAX, 2));
	ASSERT_TRUE(sp_memory_required(21, 2, &bytes));
	pool_scope scope(bytes);
	void *one = sp_allocate(5);
	void *two = sp_allocate(16);
	EXPECT_NE(nullptr, one);
	EXPECT_NE(nullptr, two);
	sp_deallocate(one);
	sp_deallocate(two);
}

struct program_scope {
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diag = {};

	~program_scope()
	{
		sp_graph_destroy(graph);
		sp_registry_destroy(&registry);
	}

	sp_status compile(const char *document)
	{
		return sp_compile(
			&registry, document, strlen(document), &graph, &diag);
	}
};

static unsigned prepares;

static sp_status before_open(void **, sp_settings,
	const sp_value *const *, size_t, sp_diagnostic *)
{
	++prepares;
	return SP_OK;
}

static sp_status nothing(void *, uint64_t,
	const sp_value *const *, size_t, sp_emit, void *, sp_diagnostic *)
{
	return SP_OK;
}

static sp_status add_unbounded(const sp_host_v3 *host)
{
	static const sp_action action = {"test.unbounded", "Unbounded",
		nullptr, 0, nullptr, 0, nullptr, 0, 0, before_open, nullptr,
		nothing, nullptr};
	return host->add_action(host->context, &action);
}

static sp_status add_oversized(const sp_host_v4 *host)
{
	static const sp_port output = {
		"value", "text[1048576][1048576][1048576]", 0};
	static const sp_action action = {"test.oversized", "Oversized",
		nullptr, 0, &output, 1, nullptr, 0, 0, before_open, nullptr,
		nothing, nullptr};
	static const sp_action_memory memory = {};
	if (host->add_action(host->context, &action) != SP_OK)
		return SP_ERROR;
	return host->add_action_memory(host->context, &action, &memory);
}

TEST(FlowMemory, CompileRejectsMissingBoundsBeforePrepare)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(&program.registry, false,
				 &program.diag));
	ASSERT_EQ(SP_OK, sp_registry_register(
		&program.registry, add_unbounded, &program.diag));
	prepares = 0;
	EXPECT_EQ(SP_ERROR, program.compile(R"({
		"format":"stream-pipeline/3",
		"records":{},"pipelines":{},
		"entry":{"name":"run","nodes":[
			{"id":"input","action":"file.read",
			 "settings":{"path":"/unopened"}},
			{"id":"bad","action":"test.unbounded"}
		]}
	})"));
	EXPECT_NE(nullptr, strstr(program.diag.text,
		"requires v4 memory bounds")) << program.diag.text;
	EXPECT_EQ(0u, prepares);
}

TEST(FlowMemory, CompileRejectsExactShapeOverflowBeforePrepare)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(
				 &program.registry, false, &program.diag));
	ASSERT_EQ(SP_OK, sp_registry_register_v4(
		&program.registry, add_oversized, &program.diag));
	prepares = 0;
	EXPECT_EQ(SP_ERROR, program.compile(R"({
		"format":"stream-pipeline/3",
		"records":{},"pipelines":{},
		"entry":{"name":"run","nodes":[
			{"id":"input","action":"file.read",
			 "settings":{"path":"/unopened"}},
			{"id":"huge","action":"test.oversized"}
		]}
	})"));
	EXPECT_NE(nullptr, strstr(program.diag.text,
		"output memory exceeds limits")) << program.diag.text;
	EXPECT_EQ(0u, prepares);
}

TEST(FlowMemory, CompileRejectsUnboundedRecursiveTupleArguments)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(
		&program.registry, false, &program.diag));
	EXPECT_EQ(SP_ERROR, program.compile(R"({
		"format":"stream-pipeline/3",
		"records":{},
		"pipelines":{"walk":{
			"inputs":{"items":{"type":"u64[N]"},
				  "acc":{"type":"tuple"}},
			"result":{"type":"tuple"},
			"decreases":"items",
			"clauses":[
				{"patterns":{"items":{"tag":"empty"}},
				 "nodes":[],"return":{"var":"acc"}},
				{"patterns":{"items":{"tag":"cons",
						"tail":"rest"}},
				 "nodes":[],"tailcall":{"pipeline":"walk",
				 "inputs":{"items":{"var":"rest"},
					   "acc":{"var":"acc"}}}}
			]
		}},
		"entry":{"name":"run","nodes":[
			{"id":"input","action":"file.read",
			 "settings":{"path":"/unopened"}}
		]}
	})"));
	EXPECT_NE(nullptr, strstr(program.diag.text,
		"recursive input has no bounded tuple shape"))
		<< program.diag.text;
}

static sp_status prepare_probe(void **state, sp_settings,
	const sp_value *const *, size_t, sp_diagnostic *)
{
	*state = sp_allocate_zeroed(1, 1);
	return *state ? SP_OK : SP_ERROR;
}

static sp_status probe_open(void *state, sp_diagnostic *)
{
	EXPECT_NE(nullptr, state);
	void *unexpected = sp_allocate(SP_VALUE_MAX_BYTES);
	EXPECT_EQ(nullptr, unexpected);
	sp_deallocate(unexpected);
	return SP_OK;
}

static sp_status probe_poll(void *state, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	EXPECT_NE(nullptr, state);
	void *unexpected = sp_allocate(SP_VALUE_MAX_BYTES);
	EXPECT_EQ(nullptr, unexpected);
	sp_deallocate(unexpected);
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	const sp_value *value = sp_make_u64(42);
	if (!value)
		return SP_ERROR;
	sp_status status = sp_event_push(writer, permit, &value, 1);
	sp_value_release(value);
	return status == SP_OK ? SP_END : status;
}

static sp_status add_probe(const sp_host_v4 *host)
{
	static const sp_port output = {"value", "u64", 0};
	static const sp_producer probe = {
		{"test.pool", "Pool probe", nullptr, 0, &output, 1, nullptr, 0,
			SP_SOURCE, prepare_probe, probe_open, nullptr,
			sp_deallocate},
		probe_poll, nullptr};
	sp_action_memory memory = {};
	if (!sp_memory_required(1, 1, &memory.persistent_bytes) ||
		host->add_producer(host->context, &probe) != SP_OK)
		return SP_ERROR;
	return host->add_action_memory(host->context, &probe.action, &memory);
}

TEST(FlowMemory, OpenAndDispatchUseTheCompiledPool)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(
		&program.registry, false, &program.diag));
	ASSERT_EQ(SP_OK, sp_registry_register_v4(
		&program.registry, add_probe, &program.diag));
	ASSERT_EQ(SP_OK, program.compile(R"({
		"format":"stream-pipeline/3",
		"records":{},"pipelines":{},
		"entry":{"name":"run","nodes":[
			{"id":"probe","action":"test.pool"}
		]}
	})")) << program.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(program.graph, &program.diag));
	sp_pump_event event = {};
	EXPECT_EQ(SP_PUMP_EVENT,
		sp_graph_pump(program.graph, nullptr, nullptr, nullptr, &event,
			&program.diag));
	EXPECT_FALSE(event.failed);
}

TEST(FlowMemory, PublicQueryReportsTheCompiledReservation)
{
	static const char project[] = R"({
		"format":"stream-pipeline/3",
		"records":{},"pipelines":{},
		"entry":{"name":"run","nodes":[
			{"id":"probe","action":"test.pool"}
		]}
	})";
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(
		&program.registry, false, &program.diag));
	ASSERT_EQ(SP_OK, sp_registry_register_v4(
		&program.registry, add_probe, &program.diag));
	ASSERT_EQ(SP_OK, program.compile(project)) << program.diag.text;
	size_t bytes = sp_graph_memory_bytes(program.graph);
	EXPECT_GT(bytes, 0u);
	ASSERT_EQ(SP_OK, sp_graph_open(program.graph, &program.diag));
	EXPECT_EQ(bytes, sp_graph_memory_bytes(program.graph));
}

}
