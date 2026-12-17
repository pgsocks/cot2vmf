#include "internal.h"
#include "file.h"
#include "memory.h"

#include <gtest/gtest.h>
#include <vmf/decode.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>

extern "C" int sp_check_c_header(void);

namespace
{

using std::string;
using std::vector;

struct item {
	uint64_t id;
	const sp_value *value;
};

vector<item> samples;
vector<uint64_t> indexes;
bool literal_value_in_pool;
bool literal_metadata_in_pool;
unsigned opened;
unsigned destroyed;
unsigned chunk_polls;

void clear_samples()
{
	for (const auto &sample : samples)
		sp_value_release(sample.value);
	samples.clear();
}

string text(const sp_value *value)
{
	sp_span span = sp_get_span(value);
	return span.data ?
		string(reinterpret_cast<const char *>(span.data), span.size) :
		string();
}

sp_status source(void *, uint64_t id, const sp_value *const *, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	if (id > 3)
		return SP_END;
	const char *value = id == 2 ? "invalid" : "17";
	if (sp_emit_owned(emit, context, 0,
		    sp_make_text_class(value, strlen(value), 0)) != SP_OK)
		return SP_ERROR;
	if (id == 3)
		return sp_emit_owned(emit, context, 1,
		                     sp_make_text_class("yes", 3, 1));
	return SP_OK;
}

void destroy_record(void *data)
{
	++destroyed;
	free(data);
}

const sp_type_descriptor record_type = {
	"test.record", SP_LITERAL_NONE, nullptr};

sp_status record_source(void *, uint64_t id, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	if (id > 1)
		return SP_END;
	auto *number = static_cast<uint64_t *>(malloc(sizeof(uint64_t)));
	if (!number)
		return SP_ERROR;
	*number = 42;
	sp_backing *backing =
	        sp_backing_create_class(number, destroy_record, 0);
	if (!backing) {
		free(number);
		return SP_ERROR;
	}
	const sp_type_memory memory = {sizeof(*number), alignof(uint64_t)};
	sp_value *value = sp_make_backed_object_class(&record_type, &memory,
		number, backing, 1);
	sp_backing_release(backing);
	return sp_emit_owned(emit, context, 0, value);
}

sp_status failed_source(void *state, uint64_t id, const sp_value *const *in,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	sp_status result = record_source(state, id, in, count, emit, context,
		diag);
	return result == SP_OK ? SP_ERROR : result;
}

sp_status on_open(void *, sp_diagnostic *)
{
	++opened;
	return SP_OK;
}

sp_status sample(void *, uint64_t id, const sp_value *const *in, size_t,
	sp_emit, void *, sp_diagnostic *)
{
	samples.push_back({id, sp_internal_value_retain(in[0])});
	return SP_OK;
}

sp_status sample_index(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit, void *, sp_diagnostic *)
{
	indexes.push_back(sp_get_u64(in[0]));
	return SP_OK;
}

sp_status sample_literal_pool(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit, void *, sp_diagnostic *)
{
	literal_value_in_pool = sp_memory_owns_current(in[0]);
	literal_metadata_in_pool = sp_memory_owns_current(
		sp_unsafe_get_backing(in[0], sp_value_type(in[0])));
	return SP_OK;
}

struct chunk_state {
	char data[2];
	size_t used;
};

sp_status prepare_chunks(void **state, sp_settings, const sp_value *const *,
	size_t, sp_diagnostic *)
{
	*state = sp_allocate_class(0, sizeof(chunk_state));
	if (*state)
		memset(*state, 0, sizeof(chunk_state));
	return *state ? SP_OK : SP_ERROR;
}

sp_status poll_chunks(void *state, uint64_t, const sp_value *const *, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	auto *buffer = static_cast<chunk_state *>(state);
	++chunk_polls;
	if (buffer->used == sizeof(buffer->data))
		return SP_END;
	buffer->data[buffer->used] = "AB"[buffer->used];
	if (++buffer->used < sizeof(buffer->data))
		return SP_IDLE;
	return sp_emit_owned(emit, context, 0,
		sp_make_text_class(buffer->data, buffer->used, 1));
}

const sp_port source_ports[] = {{"out", "text", 0},
	{"optional", "text", SP_OPTIONAL}};
const sp_port record_ports[] = {{"out", "test.record", 0}};
const sp_port probe_ports[] = {{"in", "any", SP_OPTIONAL}};
const sp_port index_ports[] = {{"in", "u64", 0}};
const sp_action fixture[] = {
	{"test.source", "Source", nullptr, 0, source_ports, 2, nullptr, 0,
		SP_SOURCE, nullptr, on_open, source, nullptr},
	{"test.probe", "Probe", probe_ports, 1, nullptr, 0, nullptr, 0, 0,
		nullptr, nullptr, sample, nullptr},
	{"test.index", "Index probe", index_ports, 1, nullptr, 0, nullptr, 0,
		0, nullptr, nullptr, sample_index, nullptr},
	{"test.literal-pool", "Literal pool probe", probe_ports, 1, nullptr, 0,
		nullptr, 0, 0, nullptr, nullptr, sample_literal_pool, nullptr},
	{"test.record-source", "Record source", nullptr, 0, record_ports,
		1, nullptr, 0, SP_SOURCE, nullptr, nullptr, record_source,
		nullptr},
	{"test.failed-source", "Failed source", nullptr, 0, record_ports,
		1, nullptr, 0, SP_SOURCE, nullptr, nullptr, failed_source,
		nullptr},
	{"test.chunks", "Chunked source", nullptr, 0, source_ports, 1,
		nullptr, 0, SP_SOURCE, prepare_chunks, nullptr, poll_chunks,
		sp_deallocate}};

static sp_status plan_fixture(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	*memory = {};
	if (output_count && !strcmp(output_types[0], "test.record"))
		outputs[0] = {true, sizeof(uint64_t), false, 0};
	else if (output_count) {
		outputs[0] = {true, output_count == 2 ? 7u : 2u, false, 0};
		if (output_count == 2)
			outputs[1] = {true, 3, false, 0};
		if (output_count == 1 &&
		    !sp_memory_required(sizeof(chunk_state), 1,
		                        &memory->persistent_bytes))
			return sp_fail(diag, "chunk state bound overflow");
	}
	return SP_OK;
}

static sp_status register_fixtures(const sp_host_v5 *host)
{
	static const sp_type_memory record_memory = {
		sizeof(uint64_t), alignof(uint64_t)};
	static const sp_allocation_class source_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT_AT(0), 0, 1},
		{SP_ALLOCATION_CLASS_OUTPUT_AT(1), 0, 1}};
	static const sp_allocation_class record_classes[] = {
		{sp_backing_allocation_size(), 0, 1},
		{sp_backed_object_allocation_size(sizeof(uint64_t)), 0, 1}};
	static const sp_allocation_class chunk_classes[] = {
	        {sizeof(chunk_state), 1, 0},
	        {SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	if (host->add_type(host->context, &record_type) != SP_OK ||
	    host->add_type_memory(host->context, &record_type,
	                          &record_memory) != SP_OK ||
	    host->add_backing_destructor(host->context, destroy_record) !=
	            SP_OK)
		return SP_ERROR;
	for (size_t i = 0; i < SP_COUNT(fixture); ++i) {
		const sp_action *action = fixture + i;
		if (host->add_action(host->context, action) != SP_OK ||
		    host->add_memory_plan(host->context, action,
		                          plan_fixture) != SP_OK ||
		    host->require_class_allocations(host->context, action) !=
		            SP_OK)
			return SP_ERROR;
		const sp_allocation_class *classes = i == 0 ? source_classes
		                                     : (i == 4 || i == 5)
		                                             ? record_classes
		                                     : i == 6 ? chunk_classes
		                                              : nullptr;
		if (classes &&
		    (host->add_allocation_classes(host->context, action,
		                                  classes, 2) != SP_OK ||
		     host->require_class_outputs(host->context, action) !=
		             SP_OK))
			return SP_ERROR;
	}
	return SP_OK;
}

struct Graph {
	sp_registry registry = {};
	sp_diagnostic diag = {};
	sp_graph *graph = nullptr;

	explicit Graph(const char *module = nullptr)
	{
		EXPECT_EQ(SP_OK, sp_registry_init(&registry, true, &diag));
		if (module)
			EXPECT_EQ(SP_OK, sp_registry_load(&registry, module,
				&diag)) << diag.text;
		EXPECT_EQ(SP_OK, sp_registry_register_v5(&registry,
			register_fixtures, &diag));
		opened = 0;
		destroyed = 0;
		chunk_polls = 0;
		indexes.clear();
		literal_value_in_pool = false;
		literal_metadata_in_pool = false;
	}
	~Graph()
	{
		sp_graph_destroy(graph);
		clear_samples();
		sp_registry_destroy(&registry);
	}
	sp_status compile(const char *json)
	{
		return sp_compile(&registry, json, strlen(json), &graph, &diag);
	}
	sp_status run()
	{
		EXPECT_EQ(SP_OK, sp_graph_open(graph, &diag)) << diag.text;
		return sp_graph_run(graph, 0, nullptr, nullptr, nullptr, &diag);
	}
};

TEST(Registry, SameV3DescriptorsFromCStaticAndSharedClients)
{
	EXPECT_TRUE(sp_check_c_header());
	sp_registry linked, shared;
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&linked, true, &diag));
	ASSERT_EQ(SP_OK, sp_registry_init(&shared, false, &diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&shared, JSON_MODULE, &diag))
		<< diag.text;
	char *static_catalog = sp_catalog(&linked);
	char *shared_catalog = sp_catalog(&shared);
	EXPECT_STREQ(static_catalog, shared_catalog);
	free(static_catalog);
	free(shared_catalog);
	char *static_types = sp_types_catalog(&linked);
	char *shared_types = sp_types_catalog(&shared);
	EXPECT_STREQ(static_types, shared_types);
	free(static_types);
	free(shared_types);
	EXPECT_NE(nullptr, sp_registry_find_type(&linked, "json"));
	EXPECT_EQ(SP_ERROR, sp_registry_load(&shared, JSON_MODULE, &diag));
	EXPECT_EQ(linked.count, shared.count);
	EXPECT_EQ(linked.type_count, shared.type_count);
	sp_registry_destroy(&linked);
	sp_registry_destroy(&shared);
}

TEST(Registry, MaterializesRegisteredValuesThroughNestedLiterals)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/2",
	 "entry":{"name":"main","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"pick","action":"array.index",
		 "settings":{"type":"fixture.reading"},
		 "inputs":{"array":{"type":"fixture.reading[]",
		  "value":[[18446744073709551615]]},
		  "index":{"type":"u64","value":0}}},
		{"id":"selected","action":"optional.default","inputs":{
		 "value":{"node":"pick","output":"value"},
		 "fallback":{"type":"fixture.reading","value":[0]}}},
		{"id":"read","call":"unwrap","inputs":{"item":{
		 "node":"selected","output":"value"}}},
		{"id":"probe","action":"test.probe","inputs":{"in":{
		 "node":"read","output":"value"}}}
	 ]},
	 "records":{"sample":{"reading":{"type":"fixture.reading"}}},
	 "pipelines":{"unwrap":{"inputs":{"item":{"type":"fixture.reading"}},
	  "result":{"type":"u64"},"clauses":[
		{"nodes":[{"id":"inspect","action":"fixture.read",
		 "inputs":{"reading":{"var":"item"}}}],
		 "return":{"node":"inspect","output":"number"}}
	  ]}}})";
	EXPECT_FALSE(sp_registry_type(&run.registry, "fixture.reading[]"));
	EXPECT_EQ(SP_ERROR, run.compile(flow));
	EXPECT_EQ(0u, opened);
	sp_status loaded = sp_registry_load(&run.registry, TYPE_MODULE,
		&run.diag);
	ASSERT_EQ(SP_OK, loaded) << run.diag.text;
	EXPECT_TRUE(sp_registry_type(&run.registry, "fixture.reading[]"));
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	for (const auto &sample : samples) {
		EXPECT_STREQ("u64", sp_value_type(sample.value));
		EXPECT_EQ(UINT64_MAX, sp_get_u64(sample.value));
	}
}

TEST(Registry, ListsViewsFromSharedModulesInCatalog)
{
	sp_registry registry;
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, true, &diag)) << diag.text;
	char *catalog = sp_catalog(&registry);
	EXPECT_NE(nullptr, catalog);
	if (catalog)
		EXPECT_EQ(nullptr, std::strstr(catalog, "vmf."));
	free(catalog);
	const char *types[] = {"layout", "field", "payload", "vmf.pdu"};
	for (const char *type : types)
		EXPECT_EQ(nullptr, sp_registry_find_type(&registry, type))
			<< type;
	EXPECT_EQ(SP_OK, sp_registry_load(&registry, TYPE_MODULE, &diag))
		<< diag.text;
	ASSERT_EQ(SP_OK, sp_registry_load(&registry, VMF_MODULE, &diag))
		<< diag.text;
	for (const char *type : types)
		EXPECT_NE(nullptr, sp_registry_find_type(&registry, type))
			<< type;
	catalog = sp_catalog(&registry);
	EXPECT_NE(nullptr, catalog);
	if (catalog) {
		EXPECT_NE(nullptr, std::strstr(catalog,
			R"("editor":"form","settings":[],"inputs":["reading"])"));
		EXPECT_NE(nullptr, std::strstr(catalog,
			R"("editor":"vmf-layout","settings":["elements"])"));
		EXPECT_EQ(nullptr, std::strstr(catalog, "vmf.message-assembly"));
	}
	free(catalog);
	sp_registry_destroy(&registry);
}

static const sp_subcard probe_form = {
	"test.probe", "inspect", "Inspect input", SP_SUBCARD_FORM,
	nullptr, 0, nullptr, 0};

sp_status register_probe_form(const sp_host_subcards_v1 *host)
{
	return host->add_subcard(host->context, &probe_form);
}

sp_status register_duplicate_probe_form(const sp_host_subcards_v1 *host)
{
	if (register_probe_form(host) != SP_OK)
		return SP_ERROR;
	/* Report success despite a rejected descriptor to test rollback. */
	register_probe_form(host);
	return SP_OK;
}

TEST(Registry, RejectsInvalidViewAndRollsBackStaticModule)
{
	sp_registry registry;
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, true, &diag)) << diag.text;
	EXPECT_EQ(SP_ERROR, sp_registry_register_v5_with_subcards(&registry,
		register_fixtures, register_duplicate_probe_form, &diag));
	char *catalog = sp_catalog(&registry);
	EXPECT_NE(nullptr, catalog);
	if (catalog) {
		EXPECT_EQ(nullptr, std::strstr(catalog, "test.probe"));
		EXPECT_EQ(nullptr, std::strstr(catalog, "Inspect input"));
	}
	free(catalog);
	EXPECT_EQ(SP_OK, sp_registry_register_v5_with_subcards(&registry,
		register_fixtures, register_probe_form, &diag)) << diag.text;
	sp_registry_destroy(&registry);
}

TEST(Registry, RollsBackActionsAndTypesOnConflict)
{
	Graph run;
	sp_status loaded = sp_registry_load(&run.registry, TYPE_MODULE,
		&run.diag);
	ASSERT_EQ(SP_OK, loaded) << run.diag.text;
	const sp_type_descriptor *reading =
		sp_registry_find_type(&run.registry, "fixture.reading");
	ASSERT_NE(nullptr, reading);
	const size_t actions = run.registry.count;
	const size_t types = run.registry.type_count;
	const size_t modules = run.registry.module_count;
	loaded = sp_registry_load(&run.registry, CONFLICT_MODULE, &run.diag);
	EXPECT_EQ(SP_ERROR, loaded);
	EXPECT_EQ(actions, run.registry.count);
	EXPECT_EQ(types, run.registry.type_count);
	EXPECT_EQ(modules, run.registry.module_count);
	EXPECT_FALSE(sp_registry_type(&run.registry, "fixture.rollback"));
	EXPECT_EQ(reading,
		sp_registry_find_type(&run.registry, "fixture.reading"));
}

TEST(Registry, ResolvesOpaqueTypesFromAbiV2Modules)
{
	Graph run;
	EXPECT_FALSE(sp_registry_type(&run.registry, "fixture.legacy"));
	sp_status loaded = sp_registry_load(&run.registry, LEGACY_MODULE,
		&run.diag);
	ASSERT_EQ(SP_OK, loaded) << run.diag.text;
	EXPECT_TRUE(sp_registry_type(&run.registry, "fixture.legacy[]"));
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"fixture.legacy-source"},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"value"}}}
	]})";
	EXPECT_EQ(SP_ERROR, run.compile(flow));
	EXPECT_NE(nullptr, std::strstr(run.diag.text,
		"requires a v5 finite memory plan"));
}

TEST(Registry, ExposesConcreteVmfFieldPorts)
{
	Graph run(VMF_MODULE);
	const char *types[] = {
		"bool", "u64", "i64", "text", "bits", "octets"};
	for (const char *type : types) {
		string name = string("vmf.field.") + type;
		SCOPED_TRACE(name);
		const sp_action *card = nullptr;
		for (size_t i = 0; i < run.registry.count; ++i)
			if (name == run.registry.actions[i]->name)
				card = run.registry.actions[i];
		ASSERT_NE(nullptr, card);
		ASSERT_EQ(3u, card->input_count);
		EXPECT_STREQ("value", card->inputs[0].name);
		EXPECT_STREQ(type, card->inputs[0].type);
		EXPECT_TRUE(card->inputs[0].flags & SP_OPTIONAL);
		EXPECT_STREQ("occurrence", card->inputs[1].name);
		EXPECT_STREQ("u64[]", card->inputs[1].type);
		EXPECT_TRUE(card->inputs[1].flags & SP_OPTIONAL);
		EXPECT_STREQ("layout", card->inputs[2].name);
		EXPECT_STREQ("layout", card->inputs[2].type);
		EXPECT_TRUE(card->inputs[2].flags & SP_OPTIONAL);
		ASSERT_EQ(1u, card->output_count);
		EXPECT_STREQ("field", card->outputs[0].name);
		EXPECT_STREQ("field", card->outputs[0].type);
	}
}

TEST(Compiler, RejectsIncompatibleVmfFieldBindingsAndSettings)
{
	Graph run(VMF_MODULE);
	const char *mismatch = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"field","action":"vmf.field.u64",
		 "settings":{"key":"code"},
		 "inputs":{"value":{"node":"source","output":"out"}}}
	]})";
	EXPECT_EQ(SP_ERROR, run.compile(mismatch));
	EXPECT_NE(string::npos, string(run.diag.text).find("expected u64"));
	const char *setting = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"field","action":"vmf.field.u64",
		 "settings":{"key":"code","type":"text"}}
	]})";
	EXPECT_EQ(SP_ERROR, run.compile(setting));
	EXPECT_NE(string::npos,
		string(run.diag.text).find("unknown or duplicate setting"));
	EXPECT_EQ(0u, opened);
}

TEST(Compiler, PlansVmfFieldStateFromTheKeyAndOccurrenceDepth)
{
	auto measure = [](const string &key, const string &path,
		size_t *bytes) {
		Graph run(VMF_MODULE);
		string flow = R"({"format":"stream-pipeline/1","nodes":[
			{"id":"source","action":"test.source"},
			{"id":"field","action":"vmf.field.text",
			 "inputs":{"value":{"node":"source","output":"out"}},
			 "settings":{"key":")" + key + R"(","occurrence":)" +
			path + "}}]}";
		ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
		*bytes = sp_graph_memory_bytes(run.graph);
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	};
	size_t small = 0, wide = 0, long_key = 0;
	ASSERT_NO_FATAL_FAILURE(measure("note", "[0,1]", &small));
	ASSERT_NO_FATAL_FAILURE(measure("note",
		"[18446744073709551615,18446744073709551614]", &wide));
	EXPECT_EQ(small, wide);
	ASSERT_NO_FATAL_FAILURE(measure(string(4096, 'k'), "[0,1]", &long_key));
	EXPECT_GT(long_key, small);
}

TEST(Events, AssignsTypedVmfFieldsAndAcceptsAbsentValues)
{
	Graph run(VMF_MODULE);
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"field","action":"vmf.field.text",
		 "settings":{"key":"note","occurrence":[0]},
		 "inputs":{"value":{"node":"source","output":"optional"}}},
		{"id":"legacy","action":"vmf.field",
		 "settings":{"key":"code","type":"text"},
		 "inputs":{"value":{"node":"source","output":"out"}}},
		{"id":"join","action":"tuple.pack2","inputs":{
		 "first":{"node":"field","output":"field"},
		 "second":{"node":"legacy","output":"field"}}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"tuple"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	for (const auto &sample : samples) {
		ASSERT_EQ(2u, sp_get_count(sample.value));
		const sp_value *fixed = sp_get_item(
			sp_get_item(sample.value, 0), 0);
		if (sample.id == 3)
			EXPECT_STREQ("field", sp_value_type(fixed));
		else
			EXPECT_EQ(nullptr, fixed);
		EXPECT_STREQ(
			"field", sp_value_type(
				sp_get_item(sp_get_item(sample.value, 1), 0)));
	}
}

TEST(Compiler, RejectsIncompatiblePortsAndCyclesBeforeOpen)
{
	Graph run;
	const char *mismatch = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"send","action":"udp.send",
		"settings":{"address":"127.0.0.1","port":15501},
		"inputs":{"data":{"node":"source","output":"out"}}}
	]})";
	EXPECT_EQ(SP_ERROR, run.compile(mismatch));
	EXPECT_NE(string::npos, string(run.diag.text).find("expected octets"));
	const char *cycle = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"a","action":"core.cast","settings":{"type":"u64"},
		"inputs":{"value":{"node":"b","output":"value"}}},
		{"id":"b","action":"core.cast","settings":{"type":"u64"},
		"inputs":{"value":{"node":"a","output":"value"}}}
	]})";
	EXPECT_EQ(SP_ERROR, run.compile(cycle));
	EXPECT_NE(string::npos, string(run.diag.text).find("cycle"));
	EXPECT_EQ(0u, opened);
}

TEST(Compiler, RequiresEveryTupleMemberBeforeOpening)
{
	for (size_t n : {2u, 3u}) {
		const char *ports[] = {"first", "second", "third"};
		for (size_t missing = 0; missing < n; ++missing) {
			Graph run;
			string flow = R"({"format":"stream-pipeline/1",)"
				R"("nodes":[{"id":"read",)"
				R"("action":"test.source"},)"
				R"({"id":"pack","action":"tuple.pack)" +
				std::to_string(n) + R"(","inputs":{)";
			bool first = true;
			for (size_t i = 0; i < n; ++i) {
				if (i == missing)
					continue;
				if (!first)
					flow += ",";
				first = false;
				flow += string("\"") + ports[i] +
					R"(":{"node":"read","output":"out"})";
			}
			flow += "}}]}";
			EXPECT_EQ(SP_ERROR, run.compile(flow.c_str()));
			EXPECT_NE(string::npos, string(run.diag.text).find(
				string("pack.") + ports[missing]));
			EXPECT_EQ(0u, opened);
		}
	}
}

TEST(Compiler, RejectsTupleMembersFromIndependentSources)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"left","action":"test.source"},
		{"id":"right","action":"test.source"},
		{"id":"pack","action":"tuple.pack2","inputs":{
		"first":{"node":"left","output":"out"},
		"second":{"node":"right","output":"out"}}}]})";
	EXPECT_EQ(SP_ERROR, run.compile(flow));
	EXPECT_NE(string::npos, string(run.diag.text).find("unavailable"));
	EXPECT_EQ(0u, opened);
}

TEST(Compiler, RejectsInvalidActionBindingXPathAndBitCount)
{
	Graph run;
	ASSERT_EQ(SP_OK, sp_registry_load(&run.registry, XML_MODULE, &run.diag))
		<< run.diag.text;
	static const char *const invalid[][2] = {
		{R"({"id":"a","action":"json.parse"})", "required binding"},
		{R"({"id":"a","action":"missing"})", "unknown action"},
		{R"({"id":"a","action":"xml.xpath",
			"settings":{"expression":"///"},
			"inputs":{"xml":{"type":"xml","value":"<example/>"}}})",
			"invalid XPath"},
		{R"({"id":"a","action":"core.constant",
			"settings":{"type":"bits"},
			"inputs":{"value":{"type":"bits",
			"value":{"hex":"80","count":7}}}})",
			"typed literal"}};
	for (const auto &row : invalid) {
		string flow = R"({"format":"stream-pipeline/1","nodes":[
			{"id":"source","action":"test.source"},)";
		flow += string(row[0]) + "]}";
		EXPECT_EQ(SP_ERROR, run.compile(flow.c_str()));
		EXPECT_NE(string::npos, string(run.diag.text).find(row[1]));
	}
	EXPECT_EQ(0u, opened);
}

TEST(Compiler, RejectsInvalidCardLabelsBeforeOpen)
{
	Graph run;
	const string labels[] = {
		R"(null)", R"("")", R"("line\nbreak")", R"("drop\u0000nul")",
		R"("drop\u007fdel")", "\"" + string(SP_LABEL_LIMIT + 1, 'a') +
			"\""
	};
	for (const auto &label : labels) {
		SCOPED_TRACE(label);
		string flow = R"({"format":"stream-pipeline/1","nodes":[
			{"id":"source","action":"test.source","label":)" +
			label + "}]}";
		EXPECT_EQ(SP_ERROR, run.compile(flow.c_str()));
		EXPECT_NE(string::npos, string(run.diag.text).find("label"));
	}
	EXPECT_EQ(0u, opened);
}

TEST(Events, ReportsSnapshotCardLabelsWithStableNodeIds)
{
	Graph run;
	string label = "Extract code π";
	label.resize(SP_LABEL_LIMIT, 'a');
	string flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source","label":")" + label +
		R"("},
		{"id":"result","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"out"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	flow.assign(flow.size(), ' ');
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag));
	struct reported {
		string node;
		string label;
	};
	vector<reported> reports;
	auto report = [](void *context, const sp_outcome *outcome) {
		auto *results = static_cast<vector<reported> *>(context);
		results->push_back({outcome->node,
			outcome->label ? outcome->label : ""});
	};
	EXPECT_EQ(SP_OK, sp_graph_run(run.graph, 1, nullptr, report, &reports,
			 &run.diag));
	ASSERT_EQ(2u, reports.size());
	EXPECT_EQ("source", reports[0].node);
	EXPECT_EQ(label, reports[0].label);
	EXPECT_EQ("result", reports[1].node);
	EXPECT_TRUE(reports[1].label.empty());
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ("17", text(samples[0].value));
}

TEST(Events, PumpDispatchesOneEventAndRotatesAmongReadySources)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"first","action":"test.source"},
		{"id":"second","action":"test.source"}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	sp_pump_event event = {5, true};
	EXPECT_EQ(SP_PUMP_ERROR, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	EXPECT_EQ(0u, event.id);
	EXPECT_FALSE(event.failed);
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	vector<string> sources;
	auto report = [](void *context, const sp_outcome *outcome) {
		auto *results = static_cast<vector<string> *>(context);
		results->push_back(outcome->node);
	};
	for (uint64_t id = 1; id <= 3; ++id) {
		ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr,
				  report, &sources, &event, &run.diag));
		EXPECT_EQ(id, event.id);
		EXPECT_FALSE(event.failed);
		ASSERT_EQ(id, sources.size());
		EXPECT_EQ(id % 2 ? "first" : "second", sources.back());
	}
	for (unsigned i = 0; i < 2; ++i) {
		EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, report,
				  &sources, &event, &run.diag));
		EXPECT_EQ(0u, event.id);
		EXPECT_FALSE(event.failed);
		EXPECT_EQ(3u, sources.size());
	}
}

TEST(Events, PumpAdvancesOneChunkPerTurnUntilCancelled)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.chunks"},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"out"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event;
	ASSERT_EQ(SP_PUMP_IDLE, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	EXPECT_EQ(1u, chunk_polls);
	EXPECT_EQ(0u, event.id);
	EXPECT_TRUE(samples.empty());
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	EXPECT_EQ(2u, chunk_polls);
	EXPECT_EQ(1u, event.id);
	EXPECT_FALSE(event.failed);
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ("AB", text(samples[0].value));
	auto stop = [](void *) { return true; };
	EXPECT_EQ(SP_PUMP_CANCELLED, sp_graph_pump(run.graph, stop, nullptr,
			  nullptr, &event, &run.diag));
	EXPECT_EQ(SP_PUMP_CANCELLED, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	EXPECT_EQ(0u, event.id);
	EXPECT_EQ(2u, chunk_polls);
}

TEST(Events, TimerProducesNoneEventsAndHonorsCount)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"timer","action":"core.timer","settings":{
			"period":0,"count":3}},
		{"id":"probe","action":"test.probe","inputs":{
			"in":{"node":"timer","output":"event"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event;
	for (uint64_t id = 1; id <= 3; ++id) {
		ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr,
				  nullptr, nullptr, &event, &run.diag));
		EXPECT_EQ(id, event.id);
		EXPECT_FALSE(event.failed);
	}
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	ASSERT_EQ(3u, samples.size());
	for (const item &sample : samples)
		EXPECT_EQ(nullptr, sample.value);
}

TEST(Events, ZeroPeriodUnlimitedTimerTriggersOnce)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"timer","action":"core.timer","settings":{
			"period":0,"count":0}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event;
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	EXPECT_EQ(1u, event.id);
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
}

TEST(Events, TimerWaitsForItsPeriod)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"timer","action":"core.timer","settings":{
			"period":10,"count":2}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event;
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	ASSERT_EQ(SP_PUMP_IDLE, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	for (unsigned i = 0; i < 20; ++i) {
		usleep(1000);
		if (sp_graph_pump(run.graph, nullptr, nullptr, nullptr, &event,
				  &run.diag) == SP_PUMP_EVENT)
			break;
	}
	EXPECT_EQ(2u, event.id);
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
}

TEST(Events, BlockingRunContinuesAfterAPumpedFailure)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"failure","action":"test.failed-source"},
		{"id":"healthy","action":"test.source"},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"healthy","output":"out"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event;
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
	EXPECT_EQ(1u, event.id);
	EXPECT_TRUE(event.failed);
	EXPECT_TRUE(samples.empty());
	ASSERT_EQ(SP_OK, sp_graph_run(run.graph, 1, nullptr, nullptr, nullptr,
			 &run.diag)) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ(2u, samples[0].id);
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, nullptr,
			  nullptr, &event, &run.diag));
}

TEST(Events, PacksExplicitOptionalAndIsolatesFailedBranches)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"join","action":"tuple.pack2","inputs":{
			"first":{"node":"cast","output":"value"},
			"second":{"node":"source","output":"optional"}}},
		{"id":"dependent","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"tuple"}}},
		{"id":"independent","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"out"}}},
		{"id":"cast","action":"core.cast","settings":{"type":"u64"},
		 "inputs":{"value":{"node":"source","output":"out"}}},
		{"id":"source","action":"test.source"}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	EXPECT_EQ(0u, opened);
	EXPECT_EQ(SP_ERROR, run.run());
	EXPECT_EQ(1u, opened);
	ASSERT_EQ(5u, samples.size());
	EXPECT_EQ(1u, samples[0].id);
	EXPECT_EQ("17", text(samples[0].value));
	EXPECT_EQ(1u, samples[1].id);
	const sp_value *first = samples[1].value;
	EXPECT_STREQ("tuple<u64,optional<text>>", sp_value_type(first));
	ASSERT_EQ(2u, sp_get_count(first));
	EXPECT_STREQ("u64", sp_value_type(sp_get_item(first, 0)));
	EXPECT_EQ(17u, sp_get_u64(sp_get_item(first, 0)));
	EXPECT_EQ(0u, sp_get_count(sp_get_item(first, 1)));
	EXPECT_EQ(2u, samples[2].id);
	EXPECT_EQ("invalid", text(samples[2].value));
	EXPECT_EQ(3u, samples[3].id);
	EXPECT_EQ("17", text(samples[3].value));
	EXPECT_EQ(3u, samples[4].id);
	const sp_value *last = samples[4].value;
	EXPECT_STREQ("tuple<u64,optional<text>>", sp_value_type(last));
	ASSERT_EQ(2u, sp_get_count(last));
	EXPECT_STREQ("u64", sp_value_type(sp_get_item(last, 0)));
	EXPECT_EQ(17u, sp_get_u64(sp_get_item(last, 0)));
	const sp_value *tag = sp_get_item(sp_get_item(last, 1), 0);
	EXPECT_STREQ("text", sp_value_type(tag));
	EXPECT_EQ("yes", text(tag));
}

TEST(Events, TestsOuterPresenceOfTypedOptionals)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.record-source"},
		{"id":"none","action":"optional.none",
		 "settings":{"type":"tuple<bool,u64>"}},
		{"id":"outer","action":"optional.some","inputs":{
		 "value":{"node":"none","output":"value"}}},
		{"id":"innerPresent","action":"optional.is-present","inputs":{
		 "value":{"node":"none","output":"value"}}},
		{"id":"outerPresent","action":"optional.is-present","inputs":{
		 "value":{"node":"outer","output":"value"}}},
		{"id":"falsePresent","action":"optional.is-present","inputs":{
		 "value":{"type":"optional<bool>","value":{"some":false}}}},
		{"id":"flags","action":"tuple.pack3","inputs":{
		 "first":{"node":"innerPresent","output":"value"},
		 "second":{"node":"outerPresent","output":"value"},
		 "third":{"node":"falsePresent","output":"value"}}},
		{"id":"probe","action":"test.probe","inputs":{
		 "in":{"node":"flags","output":"tuple"}}}
	 ]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	const sp_value *flags = samples[0].value;
	ASSERT_EQ(3u, sp_get_count(flags));
	EXPECT_FALSE(sp_get_bool(sp_get_item(flags, 0)));
	EXPECT_TRUE(sp_get_bool(sp_get_item(flags, 1)));
	EXPECT_TRUE(sp_get_bool(sp_get_item(flags, 2)));
}

TEST(Events, PlansOnlyTheFallbackForKnownNone)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.record-source"},
		{"id":"none","action":"optional.none",
		 "settings":{"type":"text"}},
		{"id":"pick","action":"optional.default","inputs":{
		 "value":{"node":"none","output":"value"},
		 "fallback":{"type":"text","value":"a bounded fallback"}}},
		{"id":"bytes","action":"core.cast","settings":{"type":"octets"},
		 "inputs":{"value":{"node":"pick","output":"value"}}},
		{"id":"probe","action":"test.probe","inputs":{
		 "in":{"node":"bytes","output":"value"}}}
	 ]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ("a bounded fallback", text(samples[0].value));
}

TEST(Events, RoutesConditionsAndBuildsIndexesAndMeasuresArrays)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"constant","action":"core.constant",
			"settings":{"type":"text"},
		 "inputs":{"value":{"type":"text","value":"fallback"}}},
		{"id":"condition","action":"core.condition",
			"settings":{"type":"text"},
		 "inputs":{"test":{"type":"bool","value":false},
		  "value":{"node":"source","output":"out"}}},
		{"id":"fallback","action":"core.fallback",
			"settings":{"type":"text"},
		 "inputs":{"item.0":{"node":"condition","output":"true"},
		  "item.1":{"node":"constant","output":"value"},
		  "item.2":{"node":"condition","output":"false"}}},
		{"id":"available","action":"optional.default","inputs":{
		 "value":{"node":"fallback","output":"value"},
		 "fallback":{"type":"text","value":""}}},
		{"id":"selected","action":"optional.default","inputs":{
		 "value":{"node":"condition","output":"false"},
		 "fallback":{"type":"text","value":""}}},
		{"id":"array","action":"array.make","settings":{"type":"text"},
		 "inputs":{"item.0":{"node":"available","output":"value"},
		  "item.1":{"node":"selected","output":"value"}}},
		{"id":"index","action":"array.index","settings":{"type":"text"},
		 "inputs":{"array":{"node":"array","output":"array"},
		  "index":{"type":"u64","value":0}}},
		{"id":"length","action":"array.length",
			"settings":{"type":"text"},
		 "inputs":{"array":{"node":"array","output":"array"}}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"index","output":"value"}}},
		{"id":"count","action":"test.probe",
		 "inputs":{"in":{"node":"length","output":"length"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	EXPECT_EQ(SP_OK, run.run());
	ASSERT_EQ(6u, samples.size());
	for (size_t i = 0; i < samples.size(); i += 2) {
		EXPECT_STREQ("text", sp_value_type(samples[i].value));
		EXPECT_EQ("fallback", text(samples[i].value));
		EXPECT_STREQ("u64", sp_value_type(samples[i + 1].value));
		EXPECT_EQ(2u, sp_get_u64(samples[i + 1].value));
	}
}

TEST(Events, SharesNativeObjectsAcrossBranchesAndTupleSlots)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.record-source"},
		{"id":"direct","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"out"}}},
		{"id":"join","action":"tuple.pack2","inputs":{
		 "first":{"node":"source","output":"out"},
		 "second":{"node":"source","output":"out"}}},
		{"id":"joined","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"tuple"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(2u, samples.size());
	const sp_value *record = samples[0].value;
	const sp_value *tuple = samples[1].value;
	ASSERT_EQ(2u, sp_get_count(tuple));
	EXPECT_EQ(record, sp_get_item(tuple, 0));
	EXPECT_EQ(record, sp_get_item(tuple, 1));
	EXPECT_EQ(nullptr, sp_get_item(tuple, 2));
	EXPECT_EQ(nullptr, sp_get_object(record, "test.other"));
	sp_value_release(record);
	samples[0].value = nullptr;
	EXPECT_EQ(0u, destroyed);
	const auto *number = static_cast<const uint64_t *>(
		sp_get_object(sp_get_item(tuple, 0), "test.record"));
	ASSERT_NE(nullptr, number);
	EXPECT_EQ(42u, *number);
	clear_samples();
	EXPECT_EQ(1u, destroyed);
}

TEST(Events, ReleasesAValueEmittedByAFailedInvocation)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.failed-source"},
		{"id":"dependent","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"out"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	EXPECT_EQ(SP_ERROR, run.run());
	EXPECT_TRUE(samples.empty());
	EXPECT_EQ(1u, destroyed);
}

struct TemporaryFile {
	char path[sizeof("/tmp/sp-file.XXXXXX")] = "/tmp/sp-file.XXXXXX";
	~TemporaryFile() { unlink(path); }

	void populate(const string &contents)
	{
		int fd = mkstemp(path);
		ASSERT_GE(fd, 0);
		ASSERT_EQ(0, close(fd));
		sp_diagnostic diag = {};
		ASSERT_EQ(SP_OK, sp_write_file(path, contents.data(),
			contents.size(), &diag)) << diag.text;
	}
};

static string buffered_file(const char *id, const char *path)
{
	return string(R"({"action":"file.read","id":")") + id +
		R"(","settings":{"path":")" + path + R"("}})";
}

static string buffer_project(size_t capacity, const string &nodes)
{
	return R"({"format":"stream-pipeline/3","records":{},"pipelines":{},)"
		R"("event_queue_capacity":4,"buffer_pool_bytes":)" +
		std::to_string(capacity) +
		R"(,"entry":{"name":"main","nodes":[)" + nodes + "]}}";
}

TEST(Events, CancelReleasesTheUnfinishedSharedBuffer)
{
	TemporaryFile file;
	const string contents(256u * 1024u, 'a');
	file.populate(contents);
	Graph run;
	string flow = buffer_project(contents.size(), buffered_file("source",
		file.path) + R"(,{"id":"probe","action":"test.probe","inputs":{
		"in":{"node":"source","output":"data"}}})");
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	size_t baseline = sp_graph_live_allocations(run.graph);
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_IDLE, sp_graph_pump(run.graph, nullptr, nullptr,
		nullptr, &event, &run.diag)) << run.diag.text;
	EXPECT_EQ(0u, event.id);
	EXPECT_TRUE(samples.empty());
	auto stop = [](void *) { return true; };
	ASSERT_EQ(SP_PUMP_CANCELLED, sp_graph_pump(run.graph, stop, nullptr,
		nullptr, &event, &run.diag));
	EXPECT_EQ(baseline, sp_graph_live_allocations(run.graph));
	EXPECT_TRUE(samples.empty());
}

TEST(Events, PreviousRootRetainingBufferedBytesDelaysTheNextRoot)
{
	TemporaryFile first, second;
	first.populate("first");
	second.populate("later");
	Graph run;
	string flow = buffer_project(5, buffered_file("a", first.path) +
		"," + buffered_file("b", second.path) + R"(,
		{"id":"merge","action":"core.fallback",
		 "settings":{"type":"octets"},"inputs":{
		 "item.0":{"node":"a","output":"data"},
		 "item.1":{"node":"b","output":"data"}}},
		{"id":"probe","action":"test.probe","inputs":{
		 "in":{"node":"merge","output":"value"}}})");
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event = {};
	string error;
	auto report = [](void *context, const sp_outcome *outcome) {
		if (!strcmp(outcome->status, "error"))
			*static_cast<string *>(context) = string(outcome->node)
				+ " " + outcome->diagnostic;
	};
	auto pump = [&]() {
		return sp_graph_pump(run.graph, nullptr, report, &error,
			&event, &run.diag);
	};
	ASSERT_EQ(SP_PUMP_EVENT, pump()) << run.diag.text;
	ASSERT_FALSE(event.failed) << error;
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ("first", text(samples[0].value));
	for (int i = 0; i < 3; ++i) {
		EXPECT_EQ(SP_PUMP_IDLE, pump());
		EXPECT_EQ(0u, event.id);
		EXPECT_EQ(1u, samples.size());
	}
	clear_samples();
	ASSERT_EQ(SP_PUMP_EVENT, pump()) << run.diag.text;
	ASSERT_FALSE(event.failed) << error;
	EXPECT_EQ(2u, event.id);
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ("later", text(samples[0].value));
	EXPECT_EQ(SP_PUMP_END, pump());
}

TEST(Events, SharedBufferRecoversForNextSourceAfterOversizeInput)
{
	TemporaryFile first, second;
	const size_t budget = 128u * 1024u;
	first.populate(string(budget + 1u, 'a'));
	const string contents(budget, 'b');
	second.populate(contents);
	Graph run;
	string flow = buffer_project(budget, buffered_file("large", first.path)
		+ "," + buffered_file("fits", second.path) +
		R"(,{"id":"probe","action":"test.probe","inputs":{
		"in":{"node":"fits","output":"data"}}})");
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	string error;
	auto report = [](void *context, const sp_outcome *outcome) {
		if (!strcmp(outcome->status, "error")) {
			EXPECT_STREQ("large", outcome->node);
			*static_cast<string *>(context) = outcome->diagnostic;
		}
	};
	vector<bool> failures;
	sp_pump_status status = SP_PUMP_IDLE;
	for (size_t i = 0; i < 64 && status != SP_PUMP_END; ++i) {
		sp_pump_event event = {};
		status = sp_graph_pump(run.graph, nullptr, report, &error,
			&event, &run.diag);
		if (status == SP_PUMP_EVENT) {
			EXPECT_EQ(failures.size() + 1u, event.id);
			failures.push_back(event.failed);
		} else {
			ASSERT_TRUE(status == SP_PUMP_END ||
				status == SP_PUMP_IDLE) << run.diag.text;
		}
	}
	ASSERT_EQ(SP_PUMP_END, status);
	EXPECT_EQ((vector<bool>{true, false}), failures);
	EXPECT_NE(string::npos, error.find("buffer"));
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ(contents, text(samples[0].value));
}

TEST(Events, StagesTheFileSourceAtOpen)
{
	TemporaryFile file;
	int fd = mkstemp(file.path);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, close(fd));
	Graph run;
	ASSERT_EQ(SP_OK, sp_write_file(file.path, "before", 6, &run.diag));
	string flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"file.read","settings":{"path":")" +
		string(file.path) + R"(","max_bytes":6}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"data"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	ASSERT_EQ(0, unlink(file.path));
	ASSERT_EQ(SP_OK, sp_graph_run(run.graph, 0, nullptr, nullptr, nullptr,
			 &run.diag)) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ("before", text(samples[0].value));
}

TEST(Events, PublishesLargeStagedFileWithoutAnotherPoolAllocation)
{
	TemporaryFile file;
	int fd = mkstemp(file.path);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, close(fd));
	Graph run;
	string payload(1024u * 1024u + 17u, 'x');
	ASSERT_EQ(SP_OK, sp_write_file(file.path, payload.data(),
	                               payload.size(), &run.diag));
	string flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"file.read","settings":{"path":")" +
		string(file.path) + R"(","max_bytes":)" +
		std::to_string(payload.size()) + R"(}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"data"}}}]})";
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	EXPECT_LT(sp_graph_memory_bytes(run.graph), 4u * payload.size());
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	size_t open_allocations = sp_graph_live_allocations(run.graph);
	ASSERT_EQ(0, unlink(file.path));
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
	                                       nullptr, &event, &run.diag));
	EXPECT_FALSE(event.failed);
	EXPECT_EQ(open_allocations, sp_graph_live_allocations(run.graph));
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ(payload, text(samples[0].value));
}

TEST(Events, DeliversTheStagedFileReadErrorAsOneEvent)
{
	TemporaryFile file;
	int fd = mkstemp(file.path);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, close(fd));
	ASSERT_EQ(0, unlink(file.path));
	Graph run;
	string flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"file.read","settings":{"path":")" +
		string(file.path) + R"(","max_bytes":5}}]})";
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_write_file(file.path, "later", 5, &run.diag));
	string error;
	auto report = [](void *context, const sp_outcome *outcome) {
		EXPECT_STREQ("error", outcome->status);
		*static_cast<string *>(context) = outcome->diagnostic;
	};
	sp_pump_event event;
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, report,
			  &error, &event, &run.diag));
	EXPECT_EQ(1u, event.id);
	EXPECT_TRUE(event.failed);
	EXPECT_NE(string::npos, error.find(file.path));
	EXPECT_EQ(SP_PUMP_END, sp_graph_pump(run.graph, nullptr, report,
			  &error, &event, &run.diag));
}

TEST(Events, FileReadRequiresAndEnforcesConfiguredLimit)
{
	TemporaryFile file;
	int fd = mkstemp(file.path);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, close(fd));
	Graph missing;
	string prefix = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"file.read","settings":{"path":")" +
		string(file.path);
	EXPECT_EQ(SP_ERROR, missing.compile((prefix + R"("}}]})").c_str()));
	Graph limited;
	ASSERT_EQ(SP_OK, sp_write_file(file.path, "12345", 5, &limited.diag));
	ASSERT_EQ(SP_OK,
	          limited.compile((prefix + R"(","max_bytes":4}}]})").c_str()))
	        << limited.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(limited.graph, &limited.diag));
	string error;
	auto report = [](void *user, const sp_outcome *outcome) {
		if (!strcmp(outcome->status, "error"))
			*static_cast<string *>(user) = outcome->diagnostic;
	};
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(limited.graph, nullptr, report,
		&error, &event, &limited.diag));
	EXPECT_TRUE(event.failed);
	EXPECT_NE(string::npos, error.find("max_bytes"));
}

TEST(Events, FileReadAcceptsExplicitLimitAboveEightMiB)
{
	TemporaryFile file;
	int fd = mkstemp(file.path);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, close(fd));
	const string data(8u * 1024u * 1024u + 1u, 'x');
	Graph run;
	ASSERT_EQ(SP_OK, sp_write_file(file.path, data.data(), data.size(),
	                               &run.diag));
	string flow = R"({"format":"stream-pipeline/1","event_queue_capacity":1,
		"nodes":[{"id":"source","action":"file.read",
		"settings":{"path":")" +
		string(file.path) + R"(","max_bytes":)" +
		std::to_string(data.size()) +
		R"(}},{"id":"probe","action":"test.probe","inputs":{
		"in":{"node":"source","output":"data"}}}]})";
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_run(run.graph, 0, nullptr, nullptr, nullptr,
		&run.diag)) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ(data, text(samples[0].value));
}

TEST(Events, JsonArrayV5BatchesWithSmallAndLargeQueues)
{
	TemporaryFile file;
	int fd = mkstemp(file.path);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, close(fd));
	const string json = "[0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17]";
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK,
	          sp_write_file(file.path, json.data(), json.size(), &diag));
	for (unsigned capacity : {1u, 32u}) {
		Graph run;
		string flow =
			R"({"format":"stream-pipeline/1",)"
			R"("event_queue_capacity":)" +
			std::to_string(capacity) +
			R"(,"nodes":[
			{"id":"source","action":"file.read",
			"settings":{"path":")" +
			string(file.path) + R"(","max_bytes":)" +
			std::to_string(json.size()) +
			R"(}}, {"id":"text","action":"core.cast",
			"settings":{"type":"text"},
			"inputs":{"value":{"node":"source","output":"data"}}},
			{"id":"parse","action":"json.parse",
			"inputs":{"text":{"node":"text","output":"value"}}},
			{"id":"items","action":"json.array-items",
			"inputs":{"value":{"node":"parse","output":"value"}}},
			{"id":"probe","action":"test.index",
			"inputs":{"in":{"node":"items","output":"index"}}}
			]})";
		ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
		ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag))
		        << run.diag.text;
		ASSERT_EQ(SP_OK, sp_graph_run(run.graph, 0, nullptr, nullptr,
		                              nullptr, &run.diag))
		        << run.diag.text;
		ASSERT_EQ(18u, indexes.size());
		for (uint64_t index = 0; index < indexes.size(); ++index)
			EXPECT_EQ(index, indexes[index]);
	}
}

TEST(Events, JsonSerializationEnforcesExplicitByteLimit)
{
	TemporaryFile file;
	int fd = mkstemp(file.path);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(0, close(fd));
	Graph run;
	ASSERT_EQ(SP_OK, sp_write_file(file.path, "[1,2]", 5, &run.diag));
	string flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"file.read","settings":{"path":")" +
		string(file.path) + R"(","max_bytes":5}},
		{"id":"text","action":"core.cast","settings":{"type":"text"},
		 "inputs":{"value":{"node":"source","output":"data"}}},
		{"id":"parse","action":"json.parse",
		 "inputs":{"text":{"node":"text","output":"value"}}},
		{"id":"serialize","action":"json.serialize",
		 "settings":{"max_bytes":2},
		 "inputs":{"value":{"node":"parse","output":"value"}}}]})";
	ASSERT_EQ(SP_OK, run.compile(flow.c_str())) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	string error;
	auto report = [](void *user, const sp_outcome *outcome) {
		if (!strcmp(outcome->status, "error"))
			*static_cast<string *>(user) = outcome->diagnostic;
	};
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, report,
		&error, &event, &run.diag));
	EXPECT_TRUE(event.failed);
	EXPECT_NE(string::npos, error.find("max_bytes"));
}

TEST(Events, VmfFieldLiteralAndMetadataResideInFlowPool)
{
	Graph run(VMF_MODULE);
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"probe","action":"test.literal-pool","inputs":{"in":{
		 "type":"field","value":{"key":"reading","occurrence":[1],
		 "type":"u64","value":42}}}}]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
	                                       nullptr, &event, &run.diag))
	        << run.diag.text;
	EXPECT_FALSE(event.failed);
	EXPECT_TRUE(literal_value_in_pool);
	EXPECT_TRUE(literal_metadata_in_pool);
}

TEST(Events, VmfPayloadLiteralAndMetadataResideInFlowPool)
{
	Graph run(VMF_MODULE);
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"probe","action":"test.literal-pool","inputs":{"in":{
		 "type":"payload","value":{"fields":[{
		 "key":"reading","occurrence":[1],"type":"u64","value":42},
		 {"type":"field","value":{"key":"other","type":"bool",
		 "value":true}}]}}}}]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag)) << run.diag.text;
	sp_pump_event event = {};
	ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph, nullptr, nullptr,
	                                       nullptr, &event, &run.diag))
	        << run.diag.text;
	EXPECT_FALSE(event.failed);
	EXPECT_TRUE(literal_value_in_pool);
	EXPECT_TRUE(literal_metadata_in_pool);
}

TEST(Events, RetainsPoolOwnedVmfPduAfterFlowDestruction)
{
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"s","action":"test.source"},
		{"id":"p","action":"vmf.inspect-envelope","settings":{
		 "profile":"D","max_working_bytes":4096},"inputs":{"data":{
		 "type":"octets","value":"ef00000015000000"}}},
		{"id":"pool","action":"test.literal-pool","inputs":{
		 "in":{"node":"p","output":"pdu"}}},
		{"id":"keep","action":"test.probe","inputs":{
		 "in":{"node":"p","output":"pdu"}}}]})";
	const sp_value *retained = nullptr;
	{
		Graph run(VMF_MODULE);
		ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
		ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag));
		for (unsigned i = 0; i < 2; ++i) {
			sp_pump_event event = {};
			ASSERT_EQ(SP_PUMP_EVENT, sp_graph_pump(run.graph,
				nullptr, nullptr, nullptr, &event, &run.diag));
			ASSERT_FALSE(event.failed);
		}
		EXPECT_TRUE(literal_metadata_in_pool);
		ASSERT_EQ(2u, samples.size());
		retained = sp_internal_value_retain(samples[0].value);
		EXPECT_NE(sp_unsafe_get_backing(retained, "vmf.pdu"),
			sp_unsafe_get_backing(samples[1].value, "vmf.pdu"));
	}
	const auto *pdu = static_cast<const vmf_decoded_pdu *>(
		sp_unsafe_get_backing(retained, "vmf.pdu"));
	size_t count = 0;
	const auto *events = vmf_decoded_pdu_events(pdu, &count);
	EXPECT_EQ(1u, count);
	if (count == 1)
		EXPECT_EQ(VMF_EVENT_ENVELOPE, events[0].event.kind);
	EXPECT_EQ(VMF_ENVELOPE_D, vmf_decoded_pdu_profile(pdu));
	sp_value_release(retained);
}

TEST(Compiler, MaterializesExactBitsAndIntegerArraysAtStartup)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"bits","action":"core.constant",
		 "settings":{"type":"bits"},
		 "inputs":{"value":{"type":"bits","value":{
		 "hex":"8501","count":9}}}},
		{"id":"numbers","action":"core.constant",
		 "settings":{"type":"u64[]"},
		 "inputs":{"value":{"type":"u64[]","value":[
		 0,18446744073709551615]}}},
		{"id":"join","action":"tuple.pack3","inputs":{
		 "first":{"node":"bits","output":"value"},
		 "second":{"node":"numbers","output":"value"},
		 "third":{"node":"source","output":"out"}}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"tuple"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	const sp_value *bits = sp_get_item(samples.front().value, 0);
	const sp_value *numbers = sp_get_item(samples.front().value, 1);
	EXPECT_STREQ("bits", sp_value_type(bits));
	EXPECT_EQ(9u, sp_get_bit_count(bits));
	sp_span bytes = sp_get_span(bits);
	ASSERT_EQ(2u, bytes.size);
	ASSERT_NE(nullptr, bytes.data);
	EXPECT_EQ(0x85u, bytes.data[0]);
	EXPECT_EQ(0x01u, bytes.data[1]);
	EXPECT_STREQ("u64[]", sp_value_type(numbers));
	ASSERT_EQ(2u, sp_get_count(numbers));
	EXPECT_STREQ("u64", sp_value_type(sp_get_item(numbers, 0)));
	EXPECT_EQ(0u, sp_get_u64(sp_get_item(numbers, 0)));
	EXPECT_EQ(UINT64_MAX, sp_get_u64(sp_get_item(numbers, 1)));
	for (const auto &sample : samples) {
		EXPECT_EQ(bits, sp_get_item(sample.value, 0));
		EXPECT_EQ(numbers, sp_get_item(sample.value, 1));
	}
}

TEST(Compiler, RejectsIntegerLiteralsThatWouldRoundToF64)
{
	Graph run;
	auto compile = [&run](const char *number) {
		string flow = R"({"format":"stream-pipeline/1","nodes":[
			{"id":"source","action":"test.source"},
			{"id":"probe","action":"test.probe",
			 "inputs":{"in":{"type":"f64","value":)";
		flow += number;
		flow += "}}}]}";
		return run.compile(flow.c_str());
	};
	ASSERT_EQ(SP_ERROR, compile("9007199254740993")) << run.diag.text;
	EXPECT_EQ(0u, opened);
	ASSERT_EQ(SP_OK, compile("9007199254740992")) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	for (const auto &sample : samples) {
		EXPECT_STREQ("f64", sp_value_type(sample.value));
		EXPECT_EQ(0x1p53, sp_get_f64(sample.value));
	}
}

TEST(Values, ReservedObjectTypeLeavesOwnershipWithCaller)
{
	unsigned calls = 0;
	auto destroy = [](void *data) {
		++*static_cast<unsigned *>(data);
	};
	sp_value *value = sp_make_object("json", &calls, destroy);
	EXPECT_EQ(nullptr, value);
	sp_value_release(value);
	EXPECT_EQ(0u, calls);
}

TEST(Values, ByteValuesCanExceedThePreviousLimit)
{
	std::string data(SP_VALUE_MAX_BYTES + 1u, 'x');
	sp_value *text = sp_make_text(data.data(), data.size());
	ASSERT_NE(nullptr, text);
	EXPECT_EQ(data.size(), sp_get_span(text).size);
	sp_value_release(text);
	sp_value *octets = sp_make_octets(data.data(), data.size());
	ASSERT_NE(nullptr, octets);
	EXPECT_EQ(data.size(), sp_get_span(octets).size);
	sp_value_release(octets);
	EXPECT_EQ(nullptr, sp_make_octets(data.data(), SIZE_MAX));
}

TEST(Values, FixedListsRequireExactLengthsAndMemberTypes)
{
	const sp_value *value = sp_make_u64(27);
	const sp_value *items[] = {value, value};
	EXPECT_EQ(nullptr, sp_make_sequence("u64[1]", items, 2));
	EXPECT_EQ(nullptr, sp_make_sequence("i64[2]", items, 2));
	EXPECT_EQ(nullptr, sp_make_sequence("u64[02]", items, 2));
	EXPECT_EQ(nullptr, sp_make_sequence("u64[N]", items, 2));
	sp_value *list = sp_make_sequence("u64[2]", items, 2);
	ASSERT_NE(nullptr, list);
	EXPECT_STREQ("u64[2]", sp_value_type(list));
	EXPECT_EQ(2u, sp_get_count(list));
	const sp_value *nested_items[] = {list};
	sp_value *nested = sp_make_sequence("u64[2][1]", nested_items, 1);
	ASSERT_NE(nullptr, nested);
	EXPECT_NE(list, sp_get_item(nested, 0));
	EXPECT_EQ(27u, sp_get_u64(sp_get_item(sp_get_item(nested, 0), 0)));
	sp_value_release(nested);
	sp_value_release(list);
	sp_value_release(value);
}

TEST(Values, TupleMembersAreRequiredAndTypesArePositional)
{
	sp_value *integer = sp_make_u64(42);
	sp_value *none = sp_make_optional("optional<bool>", nullptr);
	const sp_value *items[] = {integer, none, integer};
	EXPECT_EQ(nullptr, sp_make_tuple("tuple", items, 2));
	EXPECT_EQ(nullptr, sp_make_sequence("tuple<u64,optional<bool>>",
		items, 2));
	EXPECT_EQ(nullptr, sp_make_tuple("tuple<u64,u64>", items, 2));
	EXPECT_EQ(nullptr, sp_make_tuple("tuple<u64,optional<bool>>",
		items, 1));
	sp_value *tuple = sp_make_tuple("tuple<u64,optional<bool>,u64>",
		items, 3);
	ASSERT_NE(nullptr, tuple);
	EXPECT_EQ(none, sp_get_item(tuple, 1));
	EXPECT_EQ(0u, sp_get_count(none));
	EXPECT_EQ(42u, sp_get_u64(sp_get_item(tuple, 2)));
	const sp_value *missing[] = {integer, nullptr};
	EXPECT_EQ(nullptr, sp_make_tuple("tuple<u64,bool>", missing, 2));
	EXPECT_EQ(nullptr, sp_make_optional("optional<bool>", integer));
	sp_value_release(tuple);
	sp_value_release(none);
	sp_value_release(integer);
}

TEST(Values, NestedOptionalRetainsMembersAndChecksTypeExpressionLimit)
{
	std::string type = "u64";
	sp_value *value = sp_make_u64(42);
	do {
		type = "optional<" + type + ">";
		sp_value *outer = sp_make_optional(type.c_str(), value);
		ASSERT_NE(nullptr, outer);
		EXPECT_EQ(value, sp_get_item(outer, 0));
		sp_value_release(value);
		value = outer;
	} while (type.size() + 10 <= SP_TYPE_EXPRESSION_MAX_BYTES);
	type = "optional<" + type + ">";
	EXPECT_EQ(nullptr, sp_make_optional(type.c_str(), value));
	sp_value_release(value);
}

TEST(Xml, ParsesAndCastsOnlyAfterLoadingTheModule)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"parse","action":"xml.parse",
		 "inputs":{"text":{"type":"text","value":"<item>7</item>"}}},
		{"id":"cast","action":"core.cast","settings":{"type":"text"},
		 "inputs":{"value":{"node":"parse","output":"xml"}}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"cast","output":"value"}}}
	]})";
	EXPECT_EQ(nullptr, sp_registry_find_type(&run.registry, "xml"));
	EXPECT_EQ(SP_ERROR, run.compile(flow));
	EXPECT_NE(string::npos, string(run.diag.text).find("unknown action"));
	ASSERT_EQ(SP_OK, sp_registry_load(&run.registry, XML_MODULE, &run.diag))
		<< run.diag.text;
	EXPECT_NE(nullptr, sp_registry_find_type(&run.registry, "xml"));
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	for (const auto &sample : samples)
		EXPECT_EQ("<item>7</item>", text(sample.value));
}

TEST(Xml, RejectsDtdBeforeXPathCanObserveIt)
{
	Graph run;
	ASSERT_EQ(SP_OK, sp_registry_load(&run.registry, XML_MODULE, &run.diag))
		<< run.diag.text;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"parse","action":"xml.parse",
		 "inputs":{"text":{"type":"text",
		 "value":"<!DOCTYPE r SYSTEM \"file:///never-open\"><r/>"}}},
		{"id":"xp","action":"xml.xpath",
			"settings":{"expression":"/r"},
		 "inputs":{"xml":{"node":"parse","output":"xml"}}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"xp","output":"text"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	EXPECT_EQ(SP_ERROR, run.run());
	EXPECT_TRUE(samples.empty());
}

} // namespace
