#include "internal.h"
#include "memory.h"
#include "plugins/json/json_value.h"
#include "buffer_plan.h"

#include <gtest/gtest.h>

#include <cstring>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace
{

TEST(MemoryPlanner, ResolvesIndependentClassCapacities)
{
	const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_PLANNED, 0, 1},
		{SP_ALLOCATION_CLASS_PLANNED, 1, 0}, {64, 1, 0}};
	size_t sizes[3] = {};
	sp_buffer_plan plan = {};
	plan.classes = classes;
	plan.class_count = 3;
	plan.class_sizes = sizes;
	auto *previous = sp_use_buffer_plan(&plan);
	EXPECT_TRUE(sp_plan_class_size(0, 48));
	EXPECT_TRUE(sp_plan_class_size(1, 1024));
	EXPECT_TRUE(sp_plan_class_size(1, 1024));
	EXPECT_EQ(48u, sizes[0]);
	EXPECT_EQ(1024u, sizes[1]);
	EXPECT_FALSE(plan.invalid);
	EXPECT_FALSE(sp_plan_class_size(1, 512));
	EXPECT_TRUE(plan.invalid);
	EXPECT_FALSE(sp_plan_class_size(0, 0));
	EXPECT_FALSE(sp_plan_class_size(2, 64));
	EXPECT_FALSE(sp_plan_class_size(3, 1));
	sp_use_buffer_plan(previous);
	EXPECT_FALSE(sp_plan_class_size(0, 32));
}

TEST(MemoryPlanner, PoolReservationIncludesControlHeader)
{
	sp_memory_pool *pool = sp_memory_pool_create(4096);
	ASSERT_NE(nullptr, pool);
	EXPECT_EQ(4096u + sp_memory_pool_control_size(),
		sp_memory_pool_reserved(pool));
	sp_memory_pool_release(pool);
}

TEST(MemoryPlanner, ReservesOneSharedByteBudgetAcrossPortsAndQueueSlots)
{
	const char *body = R"("event_queue_capacity":8,
		"records":{},"pipelines":{},"entry":{"name":"main","nodes":[
		{"id":"source","action":"file.read","settings":{"path":"input"}},
		{"id":"text","action":"core.cast","settings":{"type":"text"},
		 "inputs":{"value":{"node":"source","output":"data"}}},
		{"id":"json","action":"json.parse",
		 "inputs":{"text":{"node":"text","output":"value"}}},
		{"id":"out","action":"json.serialize",
		 "inputs":{"value":{"node":"json","output":"value"}}}
		]}})";
	sp_registry registry = {};
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, true, &diag));
	size_t fixed_bytes = 0;
	for (size_t capacity : {4096u, 65536u, 8u * 1024u * 1024u}) {
		std::string project = R"({"format":"stream-pipeline/3",)";
		if (capacity != 8u * 1024u * 1024u)
			project += "\"buffer_pool_bytes\":" +
				std::to_string(capacity) + ",";
		project += body;
		sp_graph *graph = nullptr;
		ASSERT_EQ(SP_OK, sp_compile(&registry, project.data(),
			project.size(), &graph, &diag)) << diag.text;
		size_t total = sp_graph_memory_bytes(graph);
		EXPECT_EQ(capacity, sp_graph_buffer_pool_bytes(graph));
		if (!fixed_bytes)
			fixed_bytes = total - capacity;
		EXPECT_EQ(capacity + fixed_bytes, total);
		sp_graph_destroy(graph);
	}
	sp_registry_destroy(&registry);
}

TEST(MemoryPlanner, SharesVmfReportScratchAndReservesRetainedDocuments)
{
	sp_registry registry = {};
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, true, &diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&registry, VMF_MODULE, &diag))
		<< diag.text;
	auto measure = [&](size_t report, size_t decode, size_t *total) {
		std::string project = R"({"format":"stream-pipeline/3",
			"records":{},"pipelines":{},
			"entry":{"name":"main","nodes":[
			{"id":"read","action":"file.read","settings":{
			 "path":"input","max_bytes":128}},
			{"id":"inspect","action":"vmf.inspect-envelope",
			 "settings":{"profile":"C","max_working_bytes":4096},
			 "inputs":{"data":{"node":"read","output":"data"}}},
			{"id":"report","action":"vmf.report",
			 "settings":{"max_json_bytes":)" +
			std::to_string(report) + R"(},"inputs":{
			 "pdu":{"node":"inspect","output":"pdu"}}},
			{"id":"layout","action":"vmf.layout","settings":{
			 "message_number":"K01.1","elements":[],
			 "message_standard":"MIL-STD-6017B"}},
			{"id":"decode","action":"vmf.decode",
			 "settings":{"profile":"C",
			 "max_working_bytes":4096,"max_json_bytes":)" +
			std::to_string(decode) + R"(},"inputs":{
			 "layout":{"node":"layout","output":"layout"},
			 "data":{"node":"read","output":"data"}}}]}})";
		sp_graph *graph = nullptr;
		ASSERT_EQ(SP_OK, sp_compile(&registry, project.data(),
			project.size(), &graph, &diag)) << diag.text;
		*total = sp_graph_memory_bytes(graph);
		sp_graph_destroy(graph);
	};
	size_t both = 0, report = 0, decode = 0, small = 0;
	ASSERT_NO_FATAL_FAILURE(measure(16384, 16384, &small));
	ASSERT_NO_FATAL_FAILURE(measure(32768, 32768, &both));
	ASSERT_NO_FATAL_FAILURE(measure(32768, 16384, &report));
	ASSERT_NO_FATAL_FAILURE(measure(16384, 32768, &decode));
	EXPECT_GT(both, report);
	EXPECT_GT(both, decode);
	EXPECT_LT(both - small, report - small + decode - small);
	sp_registry_destroy(&registry);
}

TEST(MemoryPlanner, BoundedJsonCopiesStringsAndReleasesFailedBuilders)
{
	const char input[] = {'\n', '\0', '"', 'x'};
	const std::string serialized = R"(["\n\u0000\"x"])";
	size_t scratch = 0, retained = 0;
	ASSERT_TRUE(sp_json_builder_sizes(serialized.size(), &scratch,
		&retained));
	const sp_memory_class_layout slots[] = {
		{0, 0, scratch, 1}, {0, 1, retained, 1},
		{0, 2, sp_backing_allocation_size(), 1},
		{0, 3, sp_json_view_allocation_size(), 2}};
	sp_registry registry = {};
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, true, &diag));
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 1, slots,
		SP_COUNT(slots));
	ASSERT_NE(nullptr, pool);
	auto *account = sp_memory_account_at(pool, 0, 4096);
	sp_memory_account_bind_backing_leases(account, registry.backing_leases,
		registry.backing_lease_count);
	auto *old_pool = sp_memory_use(pool);
	auto *old_account = sp_memory_use_account(account);
	sp_memory_account_require_classes(account);
	auto build = [&](size_t limit, const char *data, size_t len) {
		yyjson_mut_doc *doc = sp_json_builder_begin(limit, 0);
		EXPECT_NE(nullptr, doc);
		if (!doc)
			return static_cast<sp_value *>(nullptr);
		auto *root = yyjson_mut_arr(doc);
		yyjson_mut_doc_set_root(doc, root);
		EXPECT_TRUE(yyjson_mut_arr_add_strn(doc, root, data, len));
		return sp_json_builder_finish(doc, limit, 1, 2, 3, &diag);
	};
	EXPECT_EQ(nullptr, build(serialized.size() - 1, input, sizeof(input)));
	const char invalid[] = {static_cast<char>(0xff)};
	EXPECT_EQ(nullptr, build(serialized.size(), invalid, sizeof(invalid)));
	EXPECT_EQ(0u, sp_memory_live_allocations(pool));
	char bytes[sizeof(input)];
	memcpy(bytes, input, sizeof(input));
	sp_value *array = build(serialized.size(), bytes, sizeof(bytes));
	memset(bytes, 'z', sizeof(bytes));
	EXPECT_NE(nullptr, array) << diag.text;
	EXPECT_EQ(nullptr, build(serialized.size(), input, sizeof(input)));
	EXPECT_STREQ("could not allocate JSON report storage", diag.text);
	auto *str = yyjson_arr_get(sp_get_json(array), 0);
	sp_value *child = sp_json_child_class(array, str, 3);
	sp_value_release(array);
	sp_memory_use_account(old_account);
	sp_memory_use(old_pool);
	sp_memory_pool_release(pool);
	sp_registry_destroy(&registry);
	ASSERT_NE(nullptr, child);
	str = sp_get_json(child);
	EXPECT_TRUE(yyjson_equals_strn(str, input, sizeof(input)));
	sp_value_release(child);
}

TEST(MemoryPlanner, AllocationAccountTracksLiveBlocksAcrossCallbacks)
{
	size_t limit = 0;
	ASSERT_TRUE(sp_memory_required(128, 2, &limit));
	sp_memory_pool *pool = sp_memory_pool_create_accounts(4096, 1);
	ASSERT_NE(nullptr, pool);
	EXPECT_GT(sp_memory_pool_reserved(pool), 4096u);
	sp_memory_account *account = sp_memory_account_at(pool, 0, limit);
	ASSERT_NE(nullptr, account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old_account = sp_memory_use_account(account);
	void *first = sp_allocate(64);
	void *second = sp_allocate(64);
	ASSERT_NE(nullptr, first);
	ASSERT_NE(nullptr, second);
	EXPECT_TRUE(sp_memory_owns_current(first));
	EXPECT_EQ(nullptr, sp_allocate(64));
	sp_memory_use_account(old_account);
	std::thread other_thread([first] { sp_deallocate(first); });
	other_thread.join();
	sp_memory_use_account(account);
	void *replacement = sp_allocate(64);
	EXPECT_NE(nullptr, replacement);
	sp_deallocate(second);
	sp_memory_use_account(old_account);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
	/* Outstanding blocks keep the pool and their account alive. */
	sp_deallocate(replacement);
}

TEST(MemoryPlanner, LinearConstructionFallsBackSafelyAfterAFree)
{
	sp_memory_pool *pool = sp_memory_pool_create(4096);
	ASSERT_NE(nullptr, pool);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_linear old = sp_memory_begin_linear(pool);
	void *first = sp_allocate(64);
	void *second = sp_allocate(64);
	ASSERT_NE(nullptr, first);
	ASSERT_NE(nullptr, second);
	sp_deallocate(first);
	void *reused = sp_allocate(64);
	EXPECT_EQ(first, reused);
	sp_memory_restore_linear(old);
	sp_deallocate(second);
	sp_deallocate(reused);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
}

TEST(MemoryPlanner, FixedAllocationClassesReuseOnlyTheirOwnSlots)
{
	const sp_memory_class_layout layouts[] = {
		{0, 0, 31, 2}, {0, 1, 128, 1}};
	EXPECT_EQ(nullptr, sp_memory_pool_create_classes(4096, SIZE_MAX,
		layouts, 2));
	const sp_memory_class_layout overflow[] = {{0, 0, SIZE_MAX, 1}};
	EXPECT_EQ(nullptr, sp_memory_pool_create_classes(4096, 1, overflow, 1));
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 1,
		layouts, 2);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old_account = sp_memory_use_account(account);
	void *first = sp_allocate_class(0, 31);
	void *second = sp_allocate_class(0, 31);
	void *other = sp_allocate_class(1, 128);
	ASSERT_NE(nullptr, first);
	ASSERT_NE(nullptr, second);
	ASSERT_NE(nullptr, other);
	EXPECT_EQ(nullptr, sp_allocate_class(0, 1));
	EXPECT_EQ(nullptr, sp_allocate_class(2, 1));
	EXPECT_EQ(nullptr, sp_resize(first, 32));
	sp_deallocate(first);
	void *reused = sp_allocate_class(0, 16);
	EXPECT_EQ(first, reused);
	EXPECT_EQ(nullptr, sp_allocate_class(1, 1));
	sp_deallocate(second);
	sp_deallocate(other);
	sp_memory_use_account(old_account);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
	sp_deallocate(reused);
}

TEST(MemoryPlanner, ClassOnlyAccountRejectsGeneralPoolAllocation)
{
	const sp_memory_class_layout layout[] = {{0, 0, 32, 1}};
	sp_memory_pool *pool =
	        sp_memory_pool_create_classes(4096, 1, layout, 1);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	void *general = sp_allocate(16);
	ASSERT_NE(nullptr, general);
	sp_memory_account_require_classes(account);
	EXPECT_EQ(nullptr, sp_allocate(16));
	EXPECT_EQ(nullptr, sp_allocate_zeroed(1, 16));
	EXPECT_EQ(nullptr, sp_resize(general, 1024));
	void *fixed = sp_allocate_class(0, 16);
	ASSERT_NE(nullptr, fixed);
	EXPECT_EQ(nullptr, sp_resize(fixed, 33));
	sp_deallocate(fixed);
	sp_deallocate(general);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
}

static sp_status plan_unbounded(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *, sp_diagnostic *)
{
	outputs[0] = {false, 0};
	return SP_OK;
}

static sp_status invoke_unused(void *, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *, sp_diagnostic *)
{
	return SP_END;
}

static sp_status register_unbounded(const sp_host_v5 *host)
{
	static const sp_port output[] = {{"data", "octets", 0}};
	static const sp_producer producer = {
		{"test.unbounded", "Unbounded", nullptr, 0, output, 1,
			nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr,
			nullptr},
		invoke_unused, nullptr};
	if (host->add_producer(host->context, &producer) != SP_OK)
		return SP_ERROR;
	return host->add_memory_plan(host->context, &producer.action,
		plan_unbounded);
}

TEST(MemoryPlanner, RejectsAnUnboundedEventOutput)
{
	static const char project[] = R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"entry":{"name":"main","nodes":[
			{"id":"unknown","action":"test.unbounded"}
		]}})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry, register_unbounded,
	                                         &diagnostic));
	EXPECT_EQ(SP_ERROR, sp_compile(&registry, project,
		std::strlen(project), &graph, &diagnostic));
	EXPECT_EQ(nullptr, graph);
	EXPECT_NE(nullptr, std::strstr(diagnostic.text,
	                               "unknown.data: output type octets "
	                               "requires a finite memory bound"));
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

static const sp_type_descriptor custom_type = {
	"test.inline", SP_LITERAL_NONE, nullptr};
static const sp_type_memory custom_memory = {sizeof(int), alignof(int)};

static const sp_type_descriptor large_type = {
	"test.large-inline", SP_LITERAL_NONE, nullptr};
static const sp_type_memory large_memory = {
	SP_VALUE_MAX_BYTES + 1u, alignof(char)};

static sp_status plan_large(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *, sp_diagnostic *)
{
	outputs[0] = {true, SP_VALUE_MAX_BYTES + 1u};
	return SP_OK;
}

static sp_status emit_large(void *, uint64_t, bool, const sp_value *const *,
	size_t, sp_event_writer *writer, sp_diagnostic *)
{
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	void *data = std::calloc(1, large_memory.size);
	if (!data)
		return SP_ERROR;
	sp_value *value = sp_make_inline_object_class(&large_type,
	                                              &large_memory, data, 0);
	std::free(data);
	if (!value)
		return SP_ERROR;
	const sp_value *outputs[] = {value};
	sp_status status = sp_event_push(writer, permit, outputs, 1);
	sp_value_release(value);
	return status;
}

static sp_status register_large(const sp_host_v5 *host)
{
	static const sp_port output[] = {{"data", "test.large-inline", 0}};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	static const sp_producer producer = {
		{"test.large-source", "Large", nullptr, 0, output, 1, nullptr,
			0, SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
		emit_large, nullptr};
	return host->add_type(host->context, &large_type) == SP_OK &&
	                       host->add_type_memory(host->context, &large_type,
	                                             &large_memory) == SP_OK &&
	                       host->add_producer(host->context, &producer) ==
	                               SP_OK &&
	                       host->add_memory_plan(host->context,
	                                             &producer.action,
	                                             plan_large) == SP_OK &&
	                       host->add_allocation_classes(
	                               host->context, &producer.action, classes,
	                               1) == SP_OK &&
	                       host->require_class_outputs(
	                               host->context, &producer.action) == SP_OK
	               ? host->require_class_allocations(host->context,
	                                                 &producer.action)
	               : SP_ERROR;
}

TEST(MemoryPlanner, RegisteredInlineValueCanExceedEightMiB)
{
	static const char project[] = R"({"format":"stream-pipeline/3",
		"records":{},"pipelines":{},"event_queue_capacity":1,
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.large-source"}]}})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry, register_large,
		&diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&graph, &diagnostic)) << diagnostic.text;
	EXPECT_GT(sp_graph_memory_bytes(graph), SP_VALUE_MAX_BYTES);
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr, nullptr,
		&event, &diagnostic));
	EXPECT_FALSE(event.failed);
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

static sp_status plan_inline(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *, sp_diagnostic *)
{
	outputs[0] = {true, sizeof(int)};
	return SP_OK;
}

static sp_status emit_inline(void *, uint64_t, bool, const sp_value *const *,
	size_t, sp_event_writer *writer, sp_diagnostic *)
{
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	int data = 42;
	sp_value *value = sp_make_inline_object_class(&custom_type,
	                                              &custom_memory, &data, 0);
	if (!value)
		return SP_ERROR;
	const sp_value *outputs[] = {value};
	sp_status status = sp_event_push(writer, permit, outputs, 1);
	sp_value_release(value);
	return status;
}

static sp_status emit_pointer(void *, uint64_t, bool, const sp_value *const *,
	size_t, sp_event_writer *writer, sp_diagnostic *)
{
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	void *data = std::malloc(sizeof(int));
	if (!data)
		return SP_ERROR;
	sp_value *value = sp_make_typed_object(&custom_type, data, std::free);
	if (!value) {
		std::free(data);
		return SP_ERROR;
	}
	const sp_value *outputs[] = {value};
	sp_status status = sp_event_push(writer, permit, outputs, 1);
	sp_value_release(value);
	return status;
}

static sp_status register_inline(const sp_host_v5 *host)
{
	static const sp_port output[] = {{"data", "test.inline", 0}};
	static const sp_producer producers[] = {
		{{"test.inline-source", "Inline", nullptr, 0, output, 1,
			nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr,
			nullptr}, emit_inline, nullptr},
		{{"test.pointer-source", "Pointer", nullptr, 0, output, 1,
			nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr,
			nullptr}, emit_pointer, nullptr}};
	static const sp_action_memory action_memory = {};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	if (host->add_type(host->context, &custom_type) != SP_OK ||
		host->add_type_memory(host->context, &custom_type,
			&custom_memory) != SP_OK)
		return SP_ERROR;
	for (const auto &producer : producers)
		if (host->add_producer(host->context, &producer) != SP_OK ||
		    host->add_action_memory(host->context, &producer.action,
		                            &action_memory) != SP_OK ||
		    host->add_memory_plan(host->context, &producer.action,
		                          plan_inline) != SP_OK ||
		    host->add_allocation_classes(host->context,
		                                 &producer.action, classes,
		                                 1) != SP_OK ||
		    host->require_class_outputs(host->context,
		                                &producer.action) != SP_OK ||
		    host->require_class_allocations(host->context,
		                                    &producer.action) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}

TEST(MemoryPlanner, RequiresInlineStorageForBoundedCustomOutput)
{
	const char *projects[] = {
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
			"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.inline-source"}]}})",
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
			"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.pointer-source"}]}})"};
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry, register_inline,
	                                         &diagnostic));
	for (size_t i = 0; i < 2; ++i) {
		sp_graph *graph = nullptr;
		ASSERT_EQ(SP_OK, sp_compile(&registry, projects[i],
			std::strlen(projects[i]), &graph, &diagnostic))
			<< diagnostic.text;
		ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
		sp_pump_event event = {};
		ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr,
			nullptr, nullptr, &event, &diagnostic));
		EXPECT_EQ(i == 1, event.failed);
		sp_graph_destroy(graph);
	}
	sp_registry_destroy(&registry);
}

static size_t planned_limit;
static size_t planned_resident;
static size_t planned_scratch;
static size_t planned_output;

static sp_status plan_sized(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *memory,
	sp_diagnostic *)
{
	outputs[0] = {true, planned_limit};
	*memory = {planned_resident, planned_scratch, planned_output};
	return SP_OK;
}

static sp_status register_sized(const sp_host_v5 *host)
{
	static const sp_port output[] = {{"data", "octets", 0}};
	static const sp_action_memory memory = {0, 0, SP_VALUE_MAX_BYTES};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	static const sp_producer producer = {
		{"test.sized", "Sized", nullptr, 0, output, 1, nullptr, 0,
			SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
		invoke_unused, nullptr};
	if (host->add_producer(host->context, &producer) != SP_OK)
		return SP_ERROR;
	if (host->add_action_memory(host->context, &producer.action, &memory) !=
	            SP_OK ||
	    host->add_memory_plan(host->context, &producer.action,
	                          plan_sized) != SP_OK ||
	    host->add_allocation_classes(host->context, &producer.action,
	                                 classes, 1) != SP_OK ||
	    host->require_class_outputs(host->context, &producer.action) !=
	            SP_OK)
		return SP_ERROR;
	return host->require_class_allocations(host->context, &producer.action);
}

TEST(MemoryPlanner, IncludesPlannedBoundsInPoolAndQueueReservation)
{
	static const char project[] = R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":3,"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.sized"}]}})";
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry, register_sized,
	                                         &diagnostic));
	planned_limit = 1;
	planned_resident = planned_scratch = planned_output = 0;
	sp_graph *small = nullptr;
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&small, &diagnostic)) << diagnostic.text;
	size_t baseline = sp_graph_memory_bytes(small);
	sp_graph_destroy(small);

	constexpr size_t extra = 16u * 1024u * 1024u;
	planned_limit = extra;
	planned_resident = planned_scratch = planned_output = extra;
	sp_graph *large = nullptr;
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&large, &diagnostic)) << diagnostic.text;
	EXPECT_GE(sp_graph_memory_bytes(large), baseline + 4u * extra);
	sp_graph_destroy(large);

	planned_limit = SIZE_MAX;
	sp_graph *overflow = nullptr;
	EXPECT_EQ(SP_ERROR, sp_compile(&registry, project,
		std::strlen(project), &overflow, &diagnostic));
	EXPECT_EQ(nullptr, overflow);
	sp_graph_destroy(overflow);
	sp_registry_destroy(&registry);
}

static bool denied_prepare;
static bool denied_open;
static bool denied_poll;
static bool denied_reset;
static bool denied_destroy;
static bool class_full_open;

static bool allocation_denied()
{
	void *first = sp_allocate_class(2, 1);
	void *second = sp_allocate_class(2, 1);
	void *value = sp_allocate(65536);
	sp_deallocate(first);
	sp_deallocate(second);
	sp_deallocate(value);
	return first && !second && !value;
}

static sp_status account_prepare(void **state, sp_settings,
	const sp_value *const *, size_t, sp_diagnostic *)
{
	denied_prepare = allocation_denied();
	*state = sp_allocate_class(0, 1);
	return *state ? SP_OK : SP_ERROR;
}

static sp_status account_open(void *, sp_diagnostic *)
{
	denied_open = allocation_denied();
	void *value = sp_allocate_class(0, 1);
	class_full_open = value == nullptr;
	sp_deallocate(value);
	return SP_OK;
}

static sp_status account_poll(void *, uint64_t, bool first,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	denied_poll = allocation_denied();
	if (!first)
		return SP_END;
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	sp_value *value = sp_make_u64_class(1, 1);
	const sp_value *outputs[] = {value};
	sp_status status = value ? sp_event_push(writer, permit, outputs, 1) :
		SP_ERROR;
	sp_value_release(value);
	return status;
}

static void account_reset(void *)
{
	denied_reset = allocation_denied();
}

static void account_destroy(void *state)
{
	denied_destroy = allocation_denied();
	sp_deallocate(state);
}

static sp_status account_plan(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *memory,
	sp_diagnostic *)
{
	*memory = {};
	outputs[0] = {true, 0};
	return sp_memory_required(1, 1, &memory->scratch_bytes) ?
		SP_OK : SP_ERROR;
}

static sp_status account_padding(void *, uint64_t,
	const sp_value *const *, size_t, sp_emit, void *, sp_diagnostic *)
{
	return SP_OK;
}

static sp_status plan_empty(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *, sp_value_bound *,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *)
{
	*memory = {};
	return output_count ? SP_ERROR : SP_OK;
}

static sp_status register_account(const sp_host_v5 *host)
{
	static const sp_port output[] = {{"value", "u64", 0}};
	static const sp_producer producer = {
		{"test.account-source", "Account source", nullptr, 0,
			output, 1, nullptr, 0, SP_SOURCE, account_prepare,
			account_open, nullptr, account_destroy},
		account_poll, account_reset};
	static const sp_action padding = {"test.account-padding", "Padding",
		nullptr, 0, nullptr, 0, nullptr, 0, 0, nullptr, nullptr,
		account_padding, nullptr};
	static const sp_action_memory padding_memory = {1048576, 0, 0};
	static const sp_allocation_class classes[] = {
		{1, 1, 0}, {sp_value_allocation_size(0), 0, 1}, {1, 1, 0}};
	if (host->add_producer(host->context, &producer) != SP_OK ||
	    host->add_memory_plan(host->context, &producer.action,
	                          account_plan) != SP_OK ||
	    host->add_allocation_classes(host->context, &producer.action,
	                                 classes, SP_COUNT(classes)) != SP_OK ||
	    host->require_class_outputs(host->context, &producer.action) !=
	            SP_OK ||
	    host->require_class_allocations(host->context, &producer.action) !=
	            SP_OK ||
	    host->add_action(host->context, &padding) != SP_OK)
		return SP_ERROR;
	return host->add_action_memory(host->context, &padding,
	                               &padding_memory) == SP_OK &&
	                       host->add_memory_plan(host->context, &padding,
	                                             plan_empty) == SP_OK
	               ? host->require_class_allocations(host->context,
	                                                 &padding)
	               : SP_ERROR;
}

TEST(MemoryPlanner, EnforcesAccountAcrossTheCardLifecycle)
{
	static const char project[] = R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.account-source"},
			{"id":"padding","action":"test.account-padding"}
		]}})";
	denied_prepare = denied_open = denied_poll = denied_reset = false;
	denied_destroy = class_full_open = false;
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry, register_account,
	                                         &diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&graph, &diagnostic)) << diagnostic.text;
	EXPECT_TRUE(denied_prepare);
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic)) << diagnostic.text;
	EXPECT_TRUE(denied_open);
	EXPECT_TRUE(class_full_open);
	sp_pump_event event = {};
	EXPECT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr,
		nullptr, &event, &diagnostic));
	EXPECT_FALSE(event.failed);
	EXPECT_TRUE(denied_poll);
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(graph, nullptr, nullptr,
		nullptr, &event, &diagnostic));
	EXPECT_TRUE(denied_reset);
	sp_graph_destroy(graph);
	EXPECT_TRUE(denied_destroy);
	sp_registry_destroy(&registry);
}

static sp_status class_plan(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *memory,
	sp_diagnostic *)
{
	*memory = {};
	outputs[0] = {true, 16};
	return SP_OK;
}

static sp_status class_produce(void *, uint64_t, bool first,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *)
{
	EXPECT_EQ(nullptr, sp_allocate(1));
	if (!first)
		return SP_END;
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	sp_value *value = sp_make_octets_class("x", 1, 0);
	const sp_value *outputs[] = {value};
	sp_status status = value ? sp_event_push(writer, permit, outputs, 1) :
		SP_ERROR;
	sp_value_release(value);
	return status;
}

static sp_status class_forward(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit emit, void *context,
	sp_diagnostic *)
{
	return emit(context, 0, inputs[0]);
}

static sp_status register_class_source(const sp_host_v5 *host)
{
	static const sp_port port[] = {{"value", "octets", 0}};
	static const sp_producer source = {
	        {"test.class-source", "Class source", nullptr, 0, port, 1,
	         nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
	        class_produce,
	        nullptr};
	static const sp_action forward = {"test.class-forward", "Class forward",
		port, 1, port, 1, nullptr, 0, 0, nullptr, nullptr,
		class_forward, nullptr};
	static const sp_allocation_class classes[] = {
		{sp_value_allocation_size(17), 0, 1}};
	if (host->add_producer(host->context, &source) != SP_OK ||
		host->add_action(host->context, &forward) != SP_OK)
		return SP_ERROR;
	const sp_action *actions[] = {&source.action, &forward};
	for (const auto *action : actions) {
		if (host->add_memory_plan(host->context, action, class_plan) !=
		            SP_OK ||
		    host->add_allocation_classes(host->context, action, classes,
		                                 1) != SP_OK ||
		    host->require_class_outputs(host->context, action) !=
		            SP_OK ||
		    host->require_class_allocations(host->context, action) !=
		            SP_OK)
			return SP_ERROR;
	}
	return SP_OK;
}

static sp_status register_legacy_sized(const sp_host_v4 *host)
{
	static const sp_port output[] = {{"data", "octets", 0}};
	static const sp_producer producer = {
	        {"test.legacy-sized", "Legacy sized", nullptr, 0, output, 1,
	         nullptr, 0, SP_SOURCE, nullptr, nullptr, nullptr, nullptr},
	        invoke_unused,
	        nullptr};
	static const sp_action_memory memory = {};
	return host->add_producer(host->context, &producer) == SP_OK
	               ? host->add_action_memory(host->context,
	                                         &producer.action, &memory)
	               : SP_ERROR;
}

TEST(MemoryPlanner, OpeningAFlowDoesNotAllocateSchedulerStorage)
{
	static const char project[] = R"({"format":"stream-pipeline/3",
		"records":{},"pipelines":{},"event_queue_capacity":4,
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.class-source"}]}})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&graph, &diagnostic)) << diagnostic.text;
	size_t reserved = sp_graph_memory_bytes(graph);
	size_t live = sp_graph_live_allocations(graph);
	EXPECT_GE(live, 3u);
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
	EXPECT_EQ(reserved, sp_graph_memory_bytes(graph));
	EXPECT_EQ(live, sp_graph_live_allocations(graph));
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

TEST(MemoryPlanner, ClassOutputsAreBoundedAndRejectForeignSlots)
{
	const char *projects[] = {
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
			"event_queue_capacity":1,
			"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.legacy-sized"}]}})",
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
			"event_queue_capacity":1,
			"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.class-source"}]}})",
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
			"event_queue_capacity":1,
			"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.class-source"},
			{"id":"forward","action":"test.class-forward","inputs":{
			"value":{"node":"source","output":"value"}}}]}})"};
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK,
	          sp_registry_register_v4(&registry, register_legacy_sized,
	                                  &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry, register_sized,
		&diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	planned_limit = 16;
	planned_resident = planned_scratch = planned_output = 0;
	for (size_t i = 0; i < 3; ++i) {
		sp_graph *graph = nullptr;
		if (!i) {
			EXPECT_EQ(SP_ERROR, sp_compile(&registry, projects[i],
				std::strlen(projects[i]), &graph, &diagnostic));
			EXPECT_EQ(nullptr, graph);
			EXPECT_NE(nullptr, std::strstr(diagnostic.text,
				"requires a v5 finite memory plan"));
		} else {
			ASSERT_EQ(SP_OK, sp_compile(&registry, projects[i],
				std::strlen(projects[i]), &graph, &diagnostic))
				<< diagnostic.text;
			EXPECT_LT(sp_graph_memory_bytes(graph),
			          SP_VALUE_MAX_BYTES);
			ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
			sp_pump_event event = {};
			ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr,
				nullptr, nullptr, &event, &diagnostic));
			EXPECT_EQ(i == 2, event.failed);
		}
		sp_graph_destroy(graph);
	}
	sp_registry_destroy(&registry);
}

TEST(MemoryPlanner, ForwardingCardsDoNotReserveDuplicateValues)
{
	std::string project =
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
			"event_queue_capacity":1,
			"entry":{"name":"main","nodes":[
			{"id":"source","action":"test.sized"},
			{"id":"constant","action":"core.constant",
			 "settings":{"type":"text"},"inputs":{"value":{
			 "type":"text","value":"abc"}}},
			{"id":"condition","action":"core.condition",
			 "settings":{"type":"text"},"inputs":{
			 "test":{"type":"bool","value":true},
			 "value":{"node":"constant","output":"value"}}},
			{"id":"fallback","action":"core.fallback",
			 "settings":{"type":"text"},"inputs":{
			 "item.0":{"node":"condition","output":"true"},
			 "item.1":{"node":"condition","output":"false"}}}
			]}})";
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry, register_sized,
		&diagnostic));
	planned_limit = 16;
	planned_resident = planned_scratch = planned_output = 0;
	size_t baseline = 0;
	for (size_t i = 0; i < 2; ++i) {
		sp_graph *graph = nullptr;
		if (i)
			project.insert(project.find("abc"), 65536, 'x');
		ASSERT_EQ(SP_OK, sp_compile(&registry, project.data(),
			project.size(), &graph, &diagnostic))
			<< diagnostic.text;
		if (!i)
			baseline = sp_graph_memory_bytes(graph);
		else
			EXPECT_EQ(baseline + 65536,
			          sp_graph_memory_bytes(graph));
		sp_graph_destroy(graph);
	}
	sp_registry_destroy(&registry);
}

static sp_status check_cast_output(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit, void *, sp_diagnostic *)
{
	sp_span bytes = sp_get_span(inputs[0]);
	return bytes.data && bytes.size == 1 && bytes.data[0] == 'x' ?
		SP_OK : SP_ERROR;
}

static sp_status register_cast_check(const sp_host_v5 *host)
{
	static const sp_port input[] = {{"value", "octets", 0}};
	static const sp_action action = {"test.cast-check", "Cast check",
		input, 1, nullptr, 0, nullptr, 0, 0, nullptr, nullptr,
		check_cast_output, nullptr};
	static const sp_action_memory memory = {};
	return host->add_action(host->context, &action) == SP_OK &&
	                       host->add_action_memory(host->context, &action,
	                                               &memory) == SP_OK &&
	                       host->add_memory_plan(host->context, &action,
	                                             plan_empty) == SP_OK
	               ? host->require_class_allocations(host->context, &action)
	               : SP_ERROR;
}

TEST(MemoryPlanner, BoundedCastsUseClassesAndPreserveValues)
{
	static const char project[] = R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"same-octets","action":"core.cast",
		 "settings":{"type":"octets"},"inputs":{"value":{
		 "node":"source","output":"value"}}},
		{"id":"text","action":"core.cast",
		 "settings":{"type":"text"},"inputs":{"value":{
		 "node":"same-octets","output":"value"}}},
		{"id":"same-text","action":"core.cast",
		 "settings":{"type":"text"},"inputs":{"value":{
		 "node":"text","output":"value"}}},
		{"id":"bytes","action":"core.cast",
		 "settings":{"type":"octets"},"inputs":{"value":{
		 "node":"same-text","output":"value"}}},
		{"id":"check","action":"test.cast-check","inputs":{"value":{
		 "node":"bytes","output":"value"}}}
		]}})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_cast_check, &diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&graph, &diagnostic)) << diagnostic.text;
	EXPECT_LT(sp_graph_memory_bytes(graph), SP_VALUE_MAX_BYTES);
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr, nullptr,
		&event, &diagnostic));
	EXPECT_FALSE(event.failed);
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

TEST(MemoryPlanner, LargeFlowLiteralsAreNotLimitedToEightMiB)
{
	std::string project = R"({"format":"stream-pipeline/3",
		"records":{},"pipelines":{},"event_queue_capacity":1,
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"constant","action":"core.constant",
		"settings":{"type":"text"},"inputs":{"value":{
		"type":"text","value":")";
	project.append(SP_VALUE_MAX_BYTES + 1u, 'x');
	project += R"("}}}]}})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project.data(), project.size(),
		&graph, &diagnostic)) << diagnostic.text;
	EXPECT_GT(sp_graph_memory_bytes(graph), SP_VALUE_MAX_BYTES);
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

static sp_status check_literal_pool(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit, void *, sp_diagnostic *)
{
	return sp_memory_owns_current(inputs[0]) &&
	                       sp_memory_owns_current(
	                               sp_get_item(inputs[0], 0)) &&
	                       sp_memory_owns_current(sp_get_item(inputs[0], 1))
	               ? SP_OK
	               : SP_ERROR;
}

static sp_status register_literal_check(const sp_host_v5 *host)
{
	static const sp_port input[] = {{"value", "text[2]", 0}};
	static const sp_action action = {"test.literal-check", "Literal check",
		input, 1, nullptr, 0, nullptr, 0, 0, nullptr, nullptr,
		check_literal_pool, nullptr};
	static const sp_action_memory memory = {};
	return host->add_action(host->context, &action) == SP_OK &&
	                       host->add_action_memory(host->context, &action,
	                                               &memory) == SP_OK &&
	                       host->add_memory_plan(host->context, &action,
	                                             plan_empty) == SP_OK
	               ? host->require_class_allocations(host->context, &action)
	               : SP_ERROR;
}

TEST(MemoryPlanner, NestedLiteralsLiveInTheReservedPool)
{
	static const char project[] = R"({"format":"stream-pipeline/3",
		"records":{},"pipelines":{},"event_queue_capacity":1,
		"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"check","action":"test.literal-check","inputs":{
		"value":{"type":"text[2]","value":["a","b"]}}}]}})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_literal_check, &diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&graph, &diagnostic)) << diagnostic.text;
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr, nullptr,
		&event, &diagnostic));
	EXPECT_FALSE(event.failed);
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

TEST(MemoryPlanner, ListsAndRecordsReuseReferencedMemberStorage)
{
	const char *projects[] = {
		R"({"format":"stream-pipeline/3",
		"records":{"sample":{"items":{"type":"text[2]"}}},
		"pipelines":{},"event_queue_capacity":1,"entry":{
		"name":"main","nodes":[
		{"id":"source","action":"test.class-source"}]}})",
		R"({"format":"stream-pipeline/3",
		"records":{"sample":{"items":{"type":"text[2]"}}},
		"pipelines":{},"event_queue_capacity":1,"entry":{
		"name":"main","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"constant","action":"core.constant",
		 "settings":{"type":"text"},"inputs":{"value":{
		 "type":"text","value":"abc"}}},
		{"id":"list","action":"array.make","settings":{"type":"text"},
		 "inputs":{"item.0":{"node":"constant","output":"value"},
		 "item.1":{"node":"constant","output":"value"}}},
		{"id":"record","action":"record.make",
		 "settings":{"type":"record<sample>"},"inputs":{"items":{
		 "node":"list","output":"array"}}},
		{"id":"get","action":"record.get",
		 "settings":{"type":"record<sample>","field":"items"},
		 "inputs":{"record":{"node":"record","output":"value"}}}
		]}})"};
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	size_t baseline = 0;
	for (size_t i = 0; i < 2; ++i) {
		sp_graph *graph = nullptr;
		ASSERT_EQ(SP_OK, sp_compile(&registry, projects[i],
			std::strlen(projects[i]), &graph, &diagnostic))
			<< diagnostic.text;
		if (!i)
			baseline = sp_graph_memory_bytes(graph);
		else
			EXPECT_LT(sp_graph_memory_bytes(graph),
			          baseline + 65536u);
		ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
		sp_pump_event event = {};
		ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr,
			nullptr, &event, &diagnostic));
		EXPECT_FALSE(event.failed);
		sp_graph_destroy(graph);
	}
	sp_registry_destroy(&registry);
}

static sp_status check_array_item(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit, void *, sp_diagnostic *)
{
	return sp_get_u64(inputs[0]) == 17 ? SP_OK : SP_ERROR;
}

static sp_status register_array_check(const sp_host_v5 *host)
{
	static const sp_port input[] = {{"value", "u64", 0}};
	static const sp_action action = {"test.array-check", "Array check",
		input, 1, nullptr, 0, nullptr, 0, 0, nullptr, nullptr,
		check_array_item, nullptr};
	static const sp_action_memory memory = {};
	return host->add_action(host->context, &action) == SP_OK &&
	                       host->add_action_memory(host->context, &action,
	                                               &memory) == SP_OK &&
	                       host->add_memory_plan(host->context, &action,
	                                             plan_empty) == SP_OK
	               ? host->require_class_allocations(host->context, &action)
	               : SP_ERROR;
}

TEST(MemoryPlanner, PrimitiveFixedArraysUseBoundedClasses)
{
	static const char project[] = R"({
		"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"array","action":"array.make","settings":{"type":"u64"},
		 "inputs":{"item.0":{"type":"u64","value":5},
		 "item.1":{"type":"u64","value":17}}},
		{"id":"index","action":"array.index","settings":{"type":"u64"},
		 "inputs":{"array":{"node":"array","output":"array"},
		 "index":{"type":"u64","value":1}}},
		{"id":"get","action":"optional.default","inputs":{
		 "value":{"node":"index","output":"value"},
		 "fallback":{"type":"u64","value":0}}},
		{"id":"check","action":"test.array-check","inputs":{"value":{
		 "node":"get","output":"value"}}}
		]}})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_array_check, &diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&graph, &diagnostic)) << diagnostic.text;
	EXPECT_LT(sp_graph_memory_bytes(graph), SP_VALUE_MAX_BYTES);
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr, nullptr,
		&event, &diagnostic));
	EXPECT_FALSE(event.failed);
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

TEST(MemoryPlanner, LegacyDynamicArraysUseBoundedClasses)
{
	static const char project[] = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"array","action":"array.make","settings":{"type":"text"},
		"inputs":{"item.0":{"type":"text","value":"a"},
		"item.1":{"type":"text","value":"b"}}}]})";
	sp_registry registry = {};
	sp_graph *graph = nullptr;
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
		register_class_source, &diagnostic));
	ASSERT_EQ(SP_OK, sp_compile(&registry, project, std::strlen(project),
		&graph, &diagnostic)) << diagnostic.text;
	EXPECT_LT(sp_graph_memory_bytes(graph), SP_VALUE_MAX_BYTES);
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr, nullptr,
		&event, &diagnostic));
	EXPECT_FALSE(event.failed);
	sp_graph_destroy(graph);
	sp_registry_destroy(&registry);
}

static size_t transform_bound;
static size_t transform_scratch;
static bool declare_lifetimes;
static bool fail_transform;
static std::vector<unsigned> observed_bytes;
static std::vector<size_t> observed_bounds;
static std::vector<uintptr_t> output_addresses;
static std::vector<const sp_value *> retained_results;

static sp_status plan_transform(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *output, size_t, sp_action_memory *memory,
	sp_diagnostic *)
{
	output[0] = {true, transform_bound};
	memory->scratch_bytes = transform_scratch;
	if (declare_lifetimes && (!sp_plan_callback_scratch(1) ||
		!sp_plan_borrowed_input(0) || !sp_plan_fresh_output(0, 0)))
		return SP_ERROR;
	return SP_OK;
}

static sp_status plan_wide_transform(sp_settings settings,
	const char *const *types, const sp_value_bound *inputs, size_t count,
	const char *const *results, sp_value_bound *outputs, size_t ports,
	sp_action_memory *memory, sp_diagnostic *diag)
{
	sp_status status = plan_transform(settings, types, inputs, count,
		results, outputs, ports, memory, diag);
	memory->scratch_bytes *= 2;
	return status;
}

static sp_status advance_byte(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	sp_span bytes = sp_get_span(inputs[0]);
	if (bytes.size != 1)
		return SP_ERROR;
	auto *left = static_cast<uint8_t *>(sp_allocate_class(1, 1));
	auto *right = static_cast<uint8_t *>(sp_allocate_class(1, 1));
	bool valid = left && right && left != right;
	if (valid) {
		*left = bytes.data[0];
		*right = *left + 1;
	}
	uint8_t result = valid ? *right : 0;
	sp_deallocate(left);
	sp_deallocate(right);
	if (!valid || (fail_transform && result == 'z'))
		return SP_ERROR;
	sp_value *value = sp_make_octets_class(&result, 1, 0);
	if (!value)
		return SP_ERROR;
	output_addresses.push_back(reinterpret_cast<uintptr_t>(value));
	sp_status status = emit(context, 0, value);
	sp_value_release(value);
	return status;
}

static sp_status observe_byte(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit, void *, sp_diagnostic *)
{
	sp_span bytes = sp_get_span(inputs[0]);
	if (bytes.size != 1)
		return SP_ERROR;
	observed_bytes.push_back(bytes.data[0]);
	return SP_OK;
}

static sp_status plan_observer(sp_settings, const char *const *,
	const sp_value_bound *inputs, size_t, const char *const *,
	sp_value_bound *,
	size_t, sp_action_memory *, sp_diagnostic *)
{
	observed_bounds.push_back(inputs[0].bounded ? inputs[0].bytes : 0);
	return !declare_lifetimes || sp_plan_borrowed_input(0) ?
		SP_OK : SP_ERROR;
}

static sp_status retain_result(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit, void *, sp_diagnostic *)
{
	retained_results.push_back(sp_internal_value_retain(inputs[0]));
	return SP_OK;
}

static sp_status register_transform_checks(const sp_host_v5 *host)
{
	static const sp_port port[] = {{"value", "octets", 0}};
	static const sp_action actions[] = {
		{"test.advance", "Advance", port, 1, port, 1, nullptr, 0, 0,
		 nullptr, nullptr, advance_byte, nullptr},
		{"test.wide", "Wide", port, 1, port, 1, nullptr, 0, 0,
		 nullptr, nullptr, advance_byte, nullptr},
		{"test.observe", "Observe", port, 1, nullptr, 0, nullptr, 0, 0,
		 nullptr, nullptr, observe_byte, nullptr},
		{"test.retain", "Retain", port, 1, nullptr, 0, nullptr, 0, 0,
		 nullptr, nullptr, retain_result, nullptr}};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1},
		{SP_ALLOCATION_CLASS_SCRATCH, 0, 2}};
	static const sp_plan_memory plans[] = {
		plan_transform, plan_wide_transform, plan_observer, plan_empty};
	for (size_t i = 0; i < SP_COUNT(actions); ++i) {
		const sp_action *action = actions + i;
		if (host->add_action(host->context, action) != SP_OK ||
		    host->add_memory_plan(host->context, action, plans[i]) !=
			    SP_OK ||
		    host->require_class_allocations(host->context, action) !=
			    SP_OK)
			return SP_ERROR;
		if (action->output_count &&
			(host->add_allocation_classes(host->context, action,
				classes, SP_COUNT(classes)) != SP_OK ||
			 host->require_class_outputs(host->context, action) !=
				SP_OK))
			return SP_ERROR;
	}
	return SP_OK;
}

enum class ChainUse { Linear, Branch, Alias, Retain, Cancel };

static std::string transform_chain(ChainUse use = ChainUse::Linear)
{
	std::string project = R"({"format":"stream-pipeline/3","records":{},
		"event_queue_capacity":4,"pipelines":)";
	if (use == ChainUse::Cancel)
		project += R"({"last":{"inputs":{"v":{"type":"octets"}},
			"result":{"type":"octets"},"clauses":[{"nodes":[],
			"return":{"var":"v"}}]}})";
	else
		project += "{}";
	project += R"(,"entry":{"name":"main","nodes":[)";
	if (use == ChainUse::Retain)
		project += R"({"id":"a","action":"test.class-source"},
			{"id":"b","action":"test.class-source"},
			{"id":"pick","action":"core.fallback",
			 "settings":{"type":"octets"},"inputs":{
			 "item.0":{"node":"a","output":"value"},
			 "item.1":{"node":"b","output":"value"}}},
			{"id":"start","action":"optional.default","inputs":{
			 "value":{"node":"pick","output":"value"},
			 "fallback":{"type":"octets","value":""}}})";
	else
		project += R"({"id":"start","action":"test.class-source"})";
	std::string previous = "start";
	for (unsigned i = 0; i < 8; ++i) {
		std::string id = "step" + std::to_string(i);
		std::string action = i == 2 ? "test.wide" : "test.advance";
		project += ",{\"id\":\"" + id + "\",\"action\":\"" + action +
			"\",\"inputs\":{\"value\":{\"node\":\"" + previous +
			"\",\"output\":\"value\"}}}";
		previous = id;
		if (!i && use == ChainUse::Alias)
			project += R"(,{"id":"alias",
				"action":"optional.default",
				"inputs":{"value":{"node":"step0",
				"output":"value"},
				"fallback":{"type":"octets","value":""}}})";
	}
	const char *sink = use == ChainUse::Retain ? "test.retain" :
		"test.observe";
	project += std::string(R"(,{"id":"done","action":")") + sink +
		R"(","inputs":{"value":{"node":"step7","output":"value"}}})";
	if (use == ChainUse::Cancel)
		project += R"(,{"id":"call","call":"last","inputs":{
			"v":{"node":"step7","output":"value"}}})";
	if (use == ChainUse::Branch || use == ChainUse::Alias) {
		std::string saved = use == ChainUse::Alias ? "alias" : "step0";
		project += R"(,{"id":"saved","action":"test.observe","inputs":{
			"value":{"node":")" + saved +
			R"(","output":"value"}}})";
	}
	return project + "]}}";
}

class TransformStorage : public testing::Test {
protected:
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	sp_graph *graph = nullptr;
	sp_pump_event event = {};

	void SetUp() override
	{
		ASSERT_EQ(SP_OK, sp_registry_init(&registry, false,
			&diagnostic));
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
			register_class_source, &diagnostic));
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
			register_transform_checks, &diagnostic));
		transform_bound = 1024;
		transform_scratch = 1024;
		declare_lifetimes = true;
		fail_transform = false;
	}

	void TearDown() override
	{
		for (auto *value : retained_results)
			sp_value_release(value);
		retained_results.clear();
		sp_graph_destroy(graph);
		sp_registry_destroy(&registry);
	}

	void compile(const std::string &json)
	{
		sp_graph_destroy(graph);
		graph = nullptr;
		ASSERT_EQ(SP_OK, sp_compile(&registry, json.data(), json.size(),
			&graph, &diagnostic)) << diagnostic.text;
	}

	void run()
	{
		observed_bytes.clear();
		output_addresses.clear();
		ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
		ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr,
			nullptr, &event, &diagnostic)) << diagnostic.text;
	}
};

TEST_F(TransformStorage, ReservesTwoOutputSlotsForEightTransforms)
{
	auto json = transform_chain();
	ASSERT_NO_FATAL_FAILURE(compile(json));
	size_t small = sp_graph_memory_bytes(graph);
	transform_bound += 65536;
	ASSERT_NO_FATAL_FAILURE(compile(json));
	EXPECT_EQ(small + 2 * 65536, sp_graph_memory_bytes(graph));
	run();
	EXPECT_FALSE(event.failed);
	EXPECT_EQ((std::vector<unsigned>{'x' + 8}), observed_bytes);
	ASSERT_EQ(8u, output_addresses.size());
	EXPECT_NE(output_addresses[0], output_addresses[1]);
	for (size_t i = 2; i < 8; ++i)
		EXPECT_EQ(output_addresses[i % 2], output_addresses[i]);
}

TEST_F(TransformStorage, KeepsBranchedAndForwardedResultsReadable)
{
	for (auto use : {ChainUse::Branch, ChainUse::Alias}) {
		auto json = transform_chain(use);
		ASSERT_NO_FATAL_FAILURE(compile(json));
		size_t small = sp_graph_memory_bytes(graph);
		transform_bound += 65536;
		ASSERT_NO_FATAL_FAILURE(compile(json));
		size_t delta = sp_graph_memory_bytes(graph) - small;
		if (use == ChainUse::Alias)
			EXPECT_GE(delta, 3 * 65536u);
		else
			EXPECT_EQ(delta, 3 * 65536u);
		run();
		EXPECT_FALSE(event.failed);
		EXPECT_EQ((std::vector<unsigned>{'x' + 8, 'y'}),
			observed_bytes);
	}
}

TEST_F(TransformStorage, ReusesAnUnusedNestedTupleMemberSlot)
{
	std::string project = R"({"format":"stream-pipeline/3","records":{},
		"pipelines":{},"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"first","action":"test.advance","inputs":{
		 "value":{"node":"source","output":"value"}}},
		{"id":"second","action":"test.advance","inputs":{
		 "value":{"node":"source","output":"value"}}},
		{"id":"inner","action":"tuple.pack2","inputs":{
		 "first":{"node":"first","output":"value"},
		 "second":{"node":"second","output":"value"}}},
		{"id":"outer","action":"tuple.pack2","inputs":{
		 "first":{"node":"inner","output":"tuple"},
		 "second":{"type":"bool","value":true}}},
		{"id":"outer-split","action":"tuple.unpack2","inputs":{
		 "tuple":{"node":"outer","output":"tuple"}}},
		{"id":"split","action":"tuple.unpack2","inputs":{
		 "tuple":{"node":"outer-split","output":"first"}}},
		{"id":"next","action":"test.advance","inputs":{
		 "value":{"node":"split","output":"first"}}},
		{"id":"done","action":"test.observe","inputs":{
		 "value":{"node":"next","output":"value"}}},
		{"id":"saved","action":"test.observe","inputs":{
		 "value":{"node":"split","output":"first"}}}
		]}})";
	ASSERT_NO_FATAL_FAILURE(compile(project));
	size_t baseline = sp_graph_memory_bytes(graph);
	transform_bound += 65536;
	observed_bounds.clear();
	ASSERT_NO_FATAL_FAILURE(compile(project));
	EXPECT_EQ((std::vector<size_t>{transform_bound, transform_bound}),
		observed_bounds);
	EXPECT_EQ(baseline + 2 * 65536u, sp_graph_memory_bytes(graph));
	ASSERT_NO_FATAL_FAILURE(run());
	EXPECT_FALSE(event.failed);
	EXPECT_EQ((std::vector<unsigned>{'z', 'y'}), observed_bytes);
	ASSERT_EQ(3u, output_addresses.size());
	EXPECT_NE(output_addresses[0], output_addresses[2]);
	EXPECT_EQ(output_addresses[1], output_addresses[2]);

	project.insert(project.rfind("]}}"), R"(,
		{"id":"keep-second","action":"test.observe","inputs":{
		 "value":{"node":"split","output":"second"}}})");
	ASSERT_NO_FATAL_FAILURE(compile(project));
	baseline = sp_graph_memory_bytes(graph);
	transform_bound += 65536;
	ASSERT_NO_FATAL_FAILURE(compile(project));
	EXPECT_EQ(baseline + 3 * 65536u, sp_graph_memory_bytes(graph));
	ASSERT_NO_FATAL_FAILURE(run());
	EXPECT_FALSE(event.failed);
	EXPECT_EQ((std::vector<unsigned>{'z', 'y', 'y'}), observed_bytes);
	ASSERT_EQ(3u, output_addresses.size());
	EXPECT_NE(output_addresses[0], output_addresses[2]);
	EXPECT_NE(output_addresses[1], output_addresses[2]);
}

TEST_F(TransformStorage, KnownNoneKeepsTheFallbacksFiniteBound)
{
	const char *project = R"({"format":"stream-pipeline/3","records":{},
		"pipelines":{},"entry":{"name":"main","nodes":[
		{"id":"source","action":"test.class-source"},
		{"id":"none","action":"core.constant",
		 "settings":{"type":"optional<octets>"},
		 "inputs":{"value":{"type":"optional<octets>",
		 "value":{"none":true}}}},
		{"id":"pick","action":"optional.default","inputs":{
		 "value":{"node":"none","output":"value"},
		 "fallback":{"type":"octets","value":"79"}}},
		{"id":"saved","action":"test.observe","inputs":{
		 "value":{"node":"pick","output":"value"}}}
		]}})";
	observed_bounds.clear();
	ASSERT_NO_FATAL_FAILURE(compile(project));
	EXPECT_EQ((std::vector<size_t>{1}), observed_bounds);
	ASSERT_NO_FATAL_FAILURE(run());
	EXPECT_FALSE(event.failed);
	EXPECT_EQ((std::vector<unsigned>{'y'}), observed_bytes);
}

TEST_F(TransformStorage, OpaqueConsumerMayRetainResultsAcrossRootEvents)
{
	ASSERT_NO_FATAL_FAILURE(compile(transform_chain(ChainUse::Retain)));
	run();
	ASSERT_FALSE(event.failed);
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr, nullptr,
		&event, &diagnostic)) << diagnostic.text;
	ASSERT_FALSE(event.failed);
	ASSERT_EQ(2u, retained_results.size());
	EXPECT_NE(retained_results[0], retained_results[1]);
	for (auto *value : retained_results) {
		auto bytes = sp_get_span(value);
		ASSERT_EQ(1u, bytes.size);
		EXPECT_EQ('x' + 8, bytes.data[0]);
	}
}

TEST_F(TransformStorage, ReservesScratchForLargestSingleCallback)
{
	auto json = transform_chain();
	ASSERT_NO_FATAL_FAILURE(compile(json));
	size_t small = sp_graph_memory_bytes(graph);
	transform_scratch += 65536;
	ASSERT_NO_FATAL_FAILURE(compile(json));
	/* The wide callback requests two blocks, each twice as large. */
	EXPECT_EQ(small + 4 * 65536, sp_graph_memory_bytes(graph));
	declare_lifetimes = false;
	ASSERT_NO_FATAL_FAILURE(compile(json));
	EXPECT_GT(sp_graph_memory_bytes(graph), small + 8 * 65536);
}

TEST_F(TransformStorage, ReleasesSharedStorageAfterFailureAndCancellation)
{
	ASSERT_NO_FATAL_FAILURE(compile(transform_chain(ChainUse::Retain)));
	size_t baseline = sp_graph_live_allocations(graph);
	fail_transform = true;
	run();
	EXPECT_TRUE(event.failed);
	EXPECT_TRUE(retained_results.empty());
	EXPECT_EQ(baseline, sp_graph_live_allocations(graph));
	fail_transform = false;
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(graph, nullptr, nullptr, nullptr,
		&event, &diagnostic)) << diagnostic.text;
	EXPECT_FALSE(event.failed);
	ASSERT_EQ(1u, retained_results.size());
	sp_value_release(retained_results.back());
	retained_results.clear();
	ASSERT_NO_FATAL_FAILURE(compile(transform_chain(ChainUse::Cancel)));
	output_addresses.clear();
	ASSERT_EQ(SP_OK, sp_graph_open(graph, &diagnostic));
	size_t live = sp_graph_live_allocations(graph);
	auto stop = [](void *) { return !output_addresses.empty(); };
	EXPECT_EQ(SP_PUMP_CANCELLED, sp_graph_pump(graph, stop, nullptr,
		nullptr, &event, &diagnostic));
	EXPECT_EQ(8u, output_addresses.size());
	EXPECT_EQ(live, sp_graph_live_allocations(graph));
}

} // namespace
