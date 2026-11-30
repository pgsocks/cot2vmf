#include "internal.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

extern "C" int sp_check_c_header(void);

namespace
{

using std::string;
using std::vector;

struct item {
	uint64_t id;
	string value;
};

vector<item> samples;
unsigned opened;

sp_status source(void *, uint64_t id, const sp_value *, size_t, sp_emit emit,
	void *context, sp_diagnostic *)
{
	if (id > 3)
		return SP_END;
	const char *value = id == 2 ? "\"invalid\"" : "\"17\"";
	if (emit(context, 0, {"text", value, strlen(value)}) != SP_OK)
		return SP_ERROR;
	if (id == 3)
		return emit(context, 1, {"text", "\"yes\"", 5});
	return SP_OK;
}

sp_status on_open(void *, sp_diagnostic *)
{
	++opened;
	return SP_OK;
}

sp_status sample(void *, uint64_t id, const sp_value *in, size_t, sp_emit,
	void *, sp_diagnostic *)
{
	samples.push_back(
		{id, in[0].data ? string(in[0].data, in[0].size) : string()});
	return SP_OK;
}

const sp_port source_ports[] = {{"out", "text", 0}, {"optional", "text", 0}};
const sp_port probe_ports[] = {{"in", "any", SP_OPTIONAL}};
const sp_action fixture[] = {
	{"test.source", "Source", nullptr, 0, source_ports, 2, nullptr, 0,
		SP_SOURCE, nullptr, on_open, source, nullptr},
	{"test.probe", "Probe", probe_ports, 1, nullptr, 0, nullptr, 0, 0,
		nullptr, nullptr, sample, nullptr}};

struct Graph {
	sp_registry registry = {};
	sp_diagnostic diag = {};
	sp_graph *graph = nullptr;

	Graph()
	{
		EXPECT_EQ(SP_OK, sp_registry_init(&registry, true, &diag));
		for (const auto &action : fixture)
			registry.actions[registry.count++] = &action;
		samples.clear();
		opened = 0;
	}
	~Graph()
	{
		sp_graph_destroy(graph);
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

TEST(Registry, SameV1DescriptorsFromCStaticAndSharedClients)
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
	EXPECT_EQ(SP_ERROR, sp_registry_load(&shared, JSON_MODULE, &diag));
	EXPECT_EQ(linked.count, shared.count);
	sp_registry_destroy(&linked);
	sp_registry_destroy(&shared);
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
	EXPECT_EQ("\"17\"", samples[0].value);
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
	EXPECT_EQ("\"17\"", samples[0].value);
	EXPECT_EQ(1u, samples[1].id);
	EXPECT_EQ(R"([{"type":"u64","value":17},null])", samples[1].value);
	EXPECT_EQ(2u, samples[2].id);
	EXPECT_EQ("\"invalid\"", samples[2].value);
	EXPECT_EQ(3u, samples[3].id);
	EXPECT_EQ("\"17\"", samples[3].value);
	EXPECT_EQ(
		R"([{"type":"u64","value":17},{"type":"text","value":"yes"}])",
		samples[4].value);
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
		EXPECT_EQ("\"fallback\"", samples[i].value);
		EXPECT_EQ("2", samples[i + 1].value);
	}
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
