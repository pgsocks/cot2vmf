#include "internal.h"
#include "file.h"

#include <gtest/gtest.h>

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
		    sp_make_text(value, strlen(value))) != SP_OK)
		return SP_ERROR;
	if (id == 3)
		return sp_emit_owned(emit, context, 1, sp_make_text("yes", 3));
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
	sp_value *value =
		sp_make_typed_object(&record_type, number, destroy_record);
	if (!value)
		free(number);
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
	samples.push_back({id, sp_value_retain(in[0])});
	return SP_OK;
}

struct chunk_state {
	char data[2];
	size_t used;
};

sp_status prepare_chunks(void **state, sp_settings, const sp_value *const *,
	size_t, sp_diagnostic *)
{
	*state = calloc(1, sizeof(chunk_state));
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
		sp_make_text(buffer->data, buffer->used));
}

const sp_port source_ports[] = {{"out", "text", 0}, {"optional", "text", 0}};
const sp_port record_ports[] = {{"out", "test.record", 0}};
const sp_port probe_ports[] = {{"in", "any", SP_OPTIONAL}};
const sp_action fixture[] = {
	{"test.source", "Source", nullptr, 0, source_ports, 2, nullptr, 0,
		SP_SOURCE, nullptr, on_open, source, nullptr},
	{"test.probe", "Probe", probe_ports, 1, nullptr, 0, nullptr, 0, 0,
		nullptr, nullptr, sample, nullptr},
	{"test.record-source", "Record source", nullptr, 0, record_ports,
		1, nullptr, 0, SP_SOURCE, nullptr, nullptr, record_source,
		nullptr},
	{"test.failed-source", "Failed source", nullptr, 0, record_ports,
		1, nullptr, 0, SP_SOURCE, nullptr, nullptr, failed_source,
		nullptr},
	{"test.chunks", "Chunked source", nullptr, 0, source_ports, 1,
		nullptr, 0, SP_SOURCE, prepare_chunks, nullptr, poll_chunks,
		free}};

struct Graph {
	sp_registry registry = {};
	sp_diagnostic diag = {};
	sp_graph *graph = nullptr;

	Graph()
	{
		EXPECT_EQ(SP_OK, sp_registry_init(&registry, true, &diag));
		registry.types[registry.type_count++] = &record_type;
		for (const auto &action : fixture)
			registry.actions[registry.count++] = &action;
		opened = 0;
		destroyed = 0;
		chunk_polls = 0;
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
	const char *types[] = {"xml", "json", "layout", "field", "payload"};
	for (const char *type : types)
		EXPECT_NE(nullptr, sp_registry_find_type(&linked, type))
			<< type;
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
		{"id":"read","call":"unwrap","inputs":{"item":{
		 "node":"pick","output":"value"}}},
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
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	const auto *number = static_cast<const sp_value *>(
		sp_get_object(samples[0].value, "fixture.legacy"));
	EXPECT_EQ(17u, sp_get_u64(number));
}

TEST(Registry, ExposesConcreteVmfFieldPorts)
{
	Graph run;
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
	Graph run;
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

TEST(Events, AssignsTypedVmfFieldsAndAcceptsAbsentValues)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.source"},
		{"id":"field","action":"vmf.field.text",
		 "settings":{"key":"note","occurrence":[0]},
		 "inputs":{"value":{"node":"source","output":"optional"}}},
		{"id":"legacy","action":"vmf.field",
		 "settings":{"key":"code","type":"text"},
		 "inputs":{"value":{"node":"source","output":"out"}}},
		{"id":"join","action":"core.join","inputs":{
		 "item.0":{"node":"field","output":"field"},
		 "item.1":{"node":"legacy","output":"field"}}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"values"}}}
	]})";
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	for (const auto &sample : samples) {
		ASSERT_EQ(2u, sp_get_count(sample.value));
		const sp_value *fixed = sp_get_item(sample.value, 0);
		if (sample.id == 3)
			EXPECT_STREQ("field", sp_value_type(fixed));
		else
			EXPECT_EQ(nullptr, fixed);
		EXPECT_STREQ(
			"field", sp_value_type(sp_get_item(sample.value, 1)));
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

TEST(Compiler, RejectsInvalidActionBindingXPathAndBitCount)
{
	Graph run;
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

TEST(Events, RunsJoinAfterAbsenceAndIsolatesFailedBranches)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"join","action":"core.join","inputs":{
			"item.0":{"node":"cast","output":"value"},
			"item.1":{"node":"source","output":"optional"}}},
		{"id":"dependent","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"values"}}},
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
	EXPECT_STREQ("tuple", sp_value_type(first));
	ASSERT_EQ(2u, sp_get_count(first));
	EXPECT_STREQ("u64", sp_value_type(sp_get_item(first, 0)));
	EXPECT_EQ(17u, sp_get_u64(sp_get_item(first, 0)));
	EXPECT_EQ(nullptr, sp_get_item(first, 1));
	EXPECT_EQ(2u, samples[2].id);
	EXPECT_EQ("invalid", text(samples[2].value));
	EXPECT_EQ(3u, samples[3].id);
	EXPECT_EQ("17", text(samples[3].value));
	EXPECT_EQ(3u, samples[4].id);
	const sp_value *last = samples[4].value;
	EXPECT_STREQ("tuple", sp_value_type(last));
	ASSERT_EQ(2u, sp_get_count(last));
	EXPECT_STREQ("u64", sp_value_type(sp_get_item(last, 0)));
	EXPECT_EQ(17u, sp_get_u64(sp_get_item(last, 0)));
	EXPECT_STREQ("text", sp_value_type(sp_get_item(last, 1)));
	EXPECT_EQ("yes", text(sp_get_item(last, 1)));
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
		{"id":"array","action":"array.make","settings":{"type":"text"},
		 "inputs":{"item.0":{"node":"fallback","output":"value"},
		  "item.1":{"node":"condition","output":"false"}}},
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

TEST(Events, SharesNativeObjectsAcrossBranchesAndJoinSlots)
{
	Graph run;
	const char *flow = R"({"format":"stream-pipeline/1","nodes":[
		{"id":"source","action":"test.record-source"},
		{"id":"direct","action":"test.probe",
		 "inputs":{"in":{"node":"source","output":"out"}}},
		{"id":"join","action":"core.join","inputs":{
		 "item.0":{"node":"source","output":"out"},
		 "item.1":{"node":"source","output":"out"}}},
		{"id":"joined","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"values"}}}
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
};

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
		string(file.path) + R"("}},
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
		string(file.path) + R"("}}]})";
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
		{"id":"join","action":"core.join","inputs":{
		 "item.0":{"node":"bits","output":"value"},
		 "item.1":{"node":"numbers","output":"value"},
		 "item.2":{"node":"source","output":"out"}}},
		{"id":"probe","action":"test.probe",
		 "inputs":{"in":{"node":"join","output":"values"}}}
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
	EXPECT_EQ(list, sp_get_item(nested, 0));
	sp_value_release(nested);
	sp_value_release(list);
	sp_value_release(value);
}

TEST(Values, SequenceNestingStopsAtThePublicDepthLimit)
{
	sp_value *sequence = sp_make_sequence("tuple", nullptr, 0);
	ASSERT_NE(nullptr, sequence);
	for (size_t depth = 1; depth < SP_VALUE_MAX_DEPTH; ++depth) {
		const sp_value *entries[] = {sequence};
		sp_value *next = sp_make_sequence("tuple", entries, 1);
		sp_value_release(sequence);
		ASSERT_NE(nullptr, next) << "depth " << depth + 1;
		sequence = next;
	}

	const sp_value *entries[] = {sequence};
	sp_value *past_limit = sp_make_sequence("tuple", entries, 1);
	EXPECT_EQ(nullptr, past_limit);
	sp_value_release(past_limit);
	sp_value_release(sequence);
}

TEST(Xml, RejectsDtdBeforeXPathCanObserveIt)
{
	Graph run;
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
