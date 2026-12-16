#include "buffer_plan.h"
#include "internal.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace
{

using std::string;
using std::vector;

TEST(ProjectCompiler, RejectsConflictingAndOutOfRangeLifetimes)
{
	sp_buffer_plan plan = {};
	plan.class_count = 2;
	plan.input_count = 1;
	plan.output_count = 2;
	sp_buffer_plan *previous = sp_use_buffer_plan(&plan);
	EXPECT_TRUE(sp_plan_borrowed_input(0));
	EXPECT_TRUE(sp_plan_callback_scratch(0));
	EXPECT_TRUE(sp_plan_fresh_output(1, 1));
	EXPECT_TRUE(sp_plan_fresh_output(1, 1));
	EXPECT_FALSE(plan.invalid);
	auto rejects = [&](bool accepted) {
		EXPECT_FALSE(accepted);
		EXPECT_TRUE(plan.invalid);
		plan.invalid = false;
	};
	rejects(sp_plan_borrowed_input(1));
	rejects(sp_plan_fresh_output(0, 0));
	rejects(sp_plan_callback_scratch(1));
	rejects(sp_plan_fresh_output(1, 0));
	rejects(sp_plan_fresh_output(1, 2));
	rejects(sp_plan_callback_scratch(2));
	rejects(sp_plan_fresh_output(SIZE_MAX, 1));
	const char *inputs[] = {"tuple<text,optional<u64>>"};
	const char *outputs[] = {"u64", "text"};
	plan.input_types = inputs;
	plan.output_types = outputs;
	rejects(sp_plan_forward_member(0, "", 0, "10"));
	plan.lifetimes.borrowed_inputs = 0;
	rejects(sp_plan_forward_member(0, "", 0, "11"));
	rejects(sp_plan_forward_member(1, "", 0, "10"));
	rejects(sp_plan_forward_member(1, "0", 0, "0"));
	EXPECT_TRUE(sp_plan_forward_member(0, "", 0, "10"));
	rejects(sp_plan_borrowed_input(0));
	free(plan.forwards);
	sp_use_buffer_plan(previous);
}

struct sample {
	uint64_t event;
	const sp_value *value;
};

vector<sample> samples;
unsigned opened;

sp_status source(void *, uint64_t id, const sp_value *const *, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	if (id > 3)
		return SP_END;
	if (id == 2)
		return SP_OK;
	const char *text = id == 1 ? "yes" : "bad";
	return sp_emit_owned(emit, context, 0, sp_make_text_class(text, 3, 0));
}

sp_status echo(void *, uint64_t id, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	if (id == 3)
		return sp_fail(diag, "synthetic failure");
	if (!in[0])
		return SP_OK;
	sp_span text = sp_get_span(in[0]);
	return sp_emit_owned(emit, context, 0,
		sp_make_text_class(reinterpret_cast<const char *>(text.data),
			text.size, 0));
}

sp_status probe(void *, uint64_t id, const sp_value *const *in, size_t, sp_emit,
	void *, sp_diagnostic *)
{
	samples.push_back({id, sp_internal_value_retain(in[0])});
	return SP_OK;
}

sp_status count_open(void *, sp_diagnostic *)
{
	++opened;
	return SP_OK;
}

sp_status fixed_source(void *, uint64_t, bool, const sp_value *const *, size_t,
	sp_event_writer *writer, sp_diagnostic *)
{
	sp_event_permit permit = {};
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	const sp_value *value = sp_make_text_class("yes", 3, 0);
	if (!value)
		return SP_ERROR;
	sp_status status = sp_event_push(writer, permit, &value, 1);
	sp_value_release(value);
	return status == SP_OK ? SP_END : status;
}

const sp_port text_port[] = {{"text", "text", 0}};
const sp_port maybe_text[] = {{"text", "text", SP_OPTIONAL}};
const sp_port probe_port[] = {{"in", "any", SP_OPTIONAL}};
const sp_action source_action = {"project.source", "Synthetic source", nullptr,
	0, maybe_text, 1, nullptr, 0, SP_SOURCE, nullptr, count_open, source,
	nullptr};
const sp_action echo_action = {"project.echo", "Synthetic echo", maybe_text, 1,
	maybe_text, 1, nullptr, 0, 0, nullptr, nullptr, echo, nullptr};
const sp_action probe_action = {"project.probe", "Synthetic probe", probe_port,
	1, nullptr, 0, nullptr, 0, 0, nullptr, nullptr, probe, nullptr};
const sp_producer fixed_source_action = {
	{"project.fixed-source", "Synthetic producer", nullptr, 0, text_port,
		1, nullptr, 0, SP_SOURCE, nullptr, count_open, nullptr,
		nullptr},
	fixed_source, nullptr};

static sp_status plan_project(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *)
{
	*memory = {};
	if (output_count)
		outputs[0] = {true, 3, false, 0};
	return SP_OK;
}

sp_status register_project_actions(const sp_host_v5 *host)
{
	static const sp_allocation_class source_classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	const sp_action *actions[] = {&source_action, &echo_action,
	                              &probe_action,
	                              &fixed_source_action.action};
	for (size_t i = 0; i < SP_COUNT(actions); ++i) {
		sp_status status =
		        i == 3 ? host->add_producer(host->context,
		                                    &fixed_source_action)
		               : host->add_action(host->context, actions[i]);
		if (status != SP_OK ||
		    host->add_memory_plan(host->context, actions[i],
		                          plan_project) != SP_OK ||
		    host->require_class_allocations(host->context,
		                                    actions[i]) != SP_OK)
			return SP_ERROR;
		if ((i == 0 || i == 1 || i == 3) &&
		    (host->add_allocation_classes(host->context, actions[i],
		                                  source_classes, 1) != SP_OK ||
		     host->require_class_outputs(host->context, actions[i]) !=
		             SP_OK))
			return SP_ERROR;
	}
	return SP_OK;
}

struct ProjectRun {
	sp_registry registry = {};
	sp_diagnostic diag = {};
	sp_graph *graph = nullptr;

	explicit ProjectRun(const char *module = nullptr)
	{
		EXPECT_EQ(SP_OK, sp_registry_init(&registry, true, &diag));
		if (module)
			EXPECT_EQ(SP_OK, sp_registry_load(&registry, module,
				&diag)) << diag.text;
		EXPECT_EQ(SP_OK, sp_registry_register_v5(&registry,
			register_project_actions, &diag));
		opened = 0;
	}

	~ProjectRun()
	{
		sp_graph_destroy(graph);
		for (const auto &sample : samples)
			sp_value_release(sample.value);
		samples.clear();
		sp_registry_destroy(&registry);
	}

	sp_status compile(const string &json)
	{
		sp_graph_destroy(graph);
		return sp_compile(
			&registry, json.data(), json.size(), &graph, &diag);
	}

	sp_status run(uint64_t count = 0)
	{
		EXPECT_EQ(SP_OK, sp_graph_open(graph, &diag)) << diag.text;
		return sp_graph_run(
			graph, count, nullptr, nullptr, nullptr, &diag);
	}
};

string project(const string &pipelines, const string &cards = "",
	const string &records = "{}", bool fixed_lists = false)
{
	const char *source = fixed_lists ? "project.fixed-source" :
		"project.source";
	return string(R"({"format":"stream-pipeline/)") +
	       (fixed_lists ? "3" : "2") + R"(",
		"entry":{"name":"main","nodes":[)"
	       R"({"id":"source","action":")" + source + R"("})" +
	       cards + "]},\"records\":" + records +
	       ",\"pipelines\":" + pipelines + "}";
}

string text(const sp_value *value)
{
	sp_span span = sp_get_span(value);
	return span.data ? string(reinterpret_cast<const char *>(span.data),
				   span.size)
			 : string();
}

static string arithmetic_flow(const char *operation, const char *type,
	const char *left, const char *right, const char *right_type = nullptr)
{
	auto operand = [](const char *name, const char *kind, const char *v) {
		return string("\"") + name + "\":{\"type\":\"" + kind +
			"\",\"value\":" + v + "}";
	};
	string card = R"(,{"id":"math","action":"core.)" + string(operation)
		+ "\"";
	if (type)
		card += R"(,"settings":{"type":")" + string(type) + "\"}";
	const char *left_type = type ? type : "i64";
	card += ",\"inputs\":{" + operand("left", left_type, left);
	if (right)
		card += "," + operand("right", right_type ? right_type :
			left_type, right);
	card += R"(}},{"id":"probe","action":"project.probe","inputs":{
		"in":{"node":"math","output":"value"}}})";
	return project("{}", card, "{}", true);
}

TEST(Arithmetic, ComputesResultsInTheOperandType)
{
	const struct {
		const char *operation, *type, *left, *right, *expected;
	} cases[] = {
		{"add", "i64", "-9223372036854775808", "1",
		 "-9223372036854775807"},
		{"subtract", "i64", "3", "8", "-5"},
		{"multiply", "i64", "-6", "-7", "42"},
		{"divide", "i64", "-7", "2", "-3"},
		{"add", "u64", "18446744073709551614", "1",
		 "18446744073709551615"},
		{"subtract", "u64", "18446744073709551615", "1",
		 "18446744073709551614"},
		{"multiply", "u64", "4294967295", "4294967297",
		 "18446744073709551615"},
		{"divide", "u64", "18446744073709551615", "2",
		 "9223372036854775807"},
		{"add", "f64", "2.5", "-1.25", "1.25"},
		{"subtract", "f64", "2.5", "3.25", "-0.75"},
		{"multiply", "f64", "-1.25", "2.5", "-3.125"},
		{"divide", "f64", "3.0", "2.0", "1.5"},
	};
	for (const auto &c : cases) {
		ProjectRun run;
		string flow = arithmetic_flow(c.operation, c.type, c.left,
			c.right);
		SCOPED_TRACE(flow);
		ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		const sp_value *result = samples.front().value;
		ASSERT_STREQ(c.type, sp_value_type(result));
		if (!strcmp(c.type, "i64"))
			EXPECT_EQ(std::stoll(c.expected), sp_get_i64(result));
		else if (!strcmp(c.type, "u64"))
			EXPECT_EQ(std::stoull(c.expected), sp_get_u64(result));
		else
			EXPECT_EQ(std::stod(c.expected), sp_get_f64(result));
	}
}

static string round_flow(const char *type, const char *value)
{
	return project("{}", R"(,{"id":"rounded","action":"core.round",)"
		R"("settings":{"type":")" + string(type) + R"("},"inputs":)"
		R"({"value":{"type":"f64","value":)" + string(value) +
		R"(}}},{"id":"probe","action":"project.probe","inputs":)"
		R"({"in":{"node":"rounded","output":"value"}}})", "{}", true);
}

static string equality_flow(const char *type, const char *left,
	const char *right)
{
	return project("{}", R"(,{"id":"equal","action":"core.equal",)"
		R"("settings":{"type":")" + string(type) + R"("},"inputs":)"
		R"({"left":{"type":")" + string(type) + R"(","value":)" +
		left + R"(},"right":{"type":")" + string(type) +
		R"(","value":)" + right + R"(}}},{"id":"probe",)"
		R"("action":"project.probe","inputs":{"in":)"
		R"({"node":"equal","output":"value"}}})", "{}", true);
}

TEST(Arithmetic, ComparesMatchingNumericValues)
{
	const struct {
		const char *type, *left, *right;
		bool expected;
	} cases[] = {
		{"i64", "-7", "-7", true},
		{"u64", "18446744073709551615", "0", false},
		{"f64", "2.5", "2.5", true},
		{"f64", "-0.0", "0.0", true},
	};
	for (const auto &c : cases) {
		ProjectRun run;
		ASSERT_EQ(SP_OK, run.compile(equality_flow(c.type, c.left,
			c.right))) << run.diag.text;
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		EXPECT_STREQ("bool", sp_value_type(samples.front().value));
		EXPECT_EQ(c.expected, sp_get_bool(samples.front().value));
	}
}

static string utc_flow(const char *seconds)
{
	string cards = R"(,{"id":"utc","action":"core.utc","inputs":)"
		R"({"seconds":{"type":"i64","value":)" + string(seconds) +
		R"(}}})";
	const char *fields[] = {"year", "month", "day", "hour", "minute",
		"second"};
	for (const char *field : fields) {
		cards += R"(,{"id":"default-)" + string(field) +
			R"(","action":"optional.default","inputs":{"value":)"
			R"({"node":"utc","output":")" + string(field) +
			R"("},"fallback":{"type":"u64","value":0}}})";
		cards += R"(,{"id":"probe-)" + string(field) +
			R"(","action":"project.probe","inputs":{"in":)"
			R"({"node":"default-)" + string(field) +
			R"(","output":"value"}}})";
	}
	return project("{}", cards, "{}", true);
}

TEST(Arithmetic, ConvertsEpochSecondsToUtcCalendar)
{
	ProjectRun run;
	ASSERT_EQ(SP_OK, run.compile(utc_flow("0"))) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	const uint64_t fields[] = {1970, 1, 1, 0, 0, 0};
	ASSERT_EQ(SP_COUNT(fields), samples.size());
	for (size_t i = 0; i < SP_COUNT(fields); ++i) {
		EXPECT_STREQ("u64", sp_value_type(samples[i].value));
		EXPECT_EQ(fields[i], sp_get_u64(samples[i].value));
	}
}

TEST(Arithmetic, RoundsFiniteValuesToIntegerTypes)
{
	const struct {
		const char *type, *value;
		int64_t signed_value;
		uint64_t unsigned_value;
	} cases[] = {
		{"i64", "-3.5", -4, 0},
		{"i64", "-3.49", -3, 0},
		{"i64", "3.5", 4, 0},
		{"u64", "0.5", 0, 1},
		{"u64", "3.49", 0, 3},
		{"u64", "3.5", 0, 4},
	};
	for (const auto &c : cases) {
		ProjectRun run;
		ASSERT_EQ(SP_OK, run.compile(round_flow(c.type, c.value)))
			<< run.diag.text;
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		const sp_value *result = samples.front().value;
		ASSERT_STREQ(c.type, sp_value_type(result));
		if (!strcmp(c.type, "i64"))
			EXPECT_EQ(c.signed_value, sp_get_i64(result));
		else
			EXPECT_EQ(c.unsigned_value, sp_get_u64(result));
	}
}

static string burtle_flow(const char *bits, const char *value)
{
	return project("{}", R"(,{"id":"hash","action":"core.burtle-hash",)"
		R"("settings":{"bits":)" + string(bits) + R"(},"inputs":)"
		R"({"value":{"type":"text","value":")" + string(value) +
		R"("}}},{"id":"probe","action":"project.probe","inputs":)"
		R"({"in":{"node":"hash","output":"value"}}})", "{}", true);
}

TEST(Arithmetic, HashesTextWithBurtleLookup3)
{
	const struct {
		const char *bits;
		const char *text;
		uint64_t expected;
	} cases[] = {
		{"32", "alpha", UINT32_C(0x2290c2d9)},
		{"24", "alpha", UINT32_C(0x90c2d9)},
		{"32", "Lattice entity 123", UINT32_C(0x6d415272)},
		{"24", "", UINT32_C(0xadbeef)},
	};
	for (const auto &c : cases) {
		ProjectRun run;
		ASSERT_EQ(SP_OK, run.compile(burtle_flow(c.bits, c.text)))
			<< run.diag.text;
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		EXPECT_EQ(c.expected, sp_get_u64(samples.front().value));
	}
}

TEST(Arithmetic, RejectsInvalidBurtleWidths)
{
	for (const char *bits : {"0", "33"}) {
		ProjectRun run;
		EXPECT_EQ(SP_ERROR, run.compile(burtle_flow(bits, "alpha")));
		EXPECT_NE(string::npos, string(run.diag.text).find("Burtle"))
			<< run.diag.text;
	}
}

TEST(Arithmetic, RejectsOutOfRangeRoundedValues)
{
	const struct {
		const char *type, *value, *error;
	} cases[] = {
		{"u64", "-0.5", "u64 range"},
		{"i64", "9.223372036854776e18", "i64 range"},
	};
	auto report = [](void *user, const sp_outcome *outcome) {
		if (!strcmp(outcome->node, "rounded") && outcome->diagnostic)
			*static_cast<string *>(user) = outcome->diagnostic;
	};
	for (const auto &c : cases) {
		ProjectRun run;
		ASSERT_EQ(SP_OK, run.compile(round_flow(c.type, c.value)))
			<< run.diag.text;
		ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag));
		string diagnostic;
		EXPECT_EQ(SP_ERROR, sp_graph_run(run.graph, 1, nullptr, report,
			&diagnostic, &run.diag));
		EXPECT_NE(string::npos, diagnostic.find(c.error)) << diagnostic;
		EXPECT_TRUE(samples.empty());
	}
}

TEST(Arithmetic, RequiresAnIntegerRoundTarget)
{
	ProjectRun run;
	EXPECT_EQ(SP_ERROR, run.compile(round_flow("f64", "1.0")));
	EXPECT_NE(string::npos, string(run.diag.text).find("round requires"))
		<< run.diag.text;
	EXPECT_EQ(0u, opened);
}

TEST(Arithmetic, ReportsUnrepresentableResultsAndZeroDivisors)
{
	const struct {
		const char *operation, *type, *left, *right, *error;
	} cases[] = {
		{"add", "i64", "9223372036854775807", "1", "overflow"},
		{"subtract", "i64", "-9223372036854775808", "1", "overflow"},
		{"multiply", "i64", "-9223372036854775808", "-1", "overflow"},
		{"divide", "i64", "-9223372036854775808", "-1", "overflow"},
		{"divide", "i64", "1", "0", "division by zero"},
		{"add", "u64", "18446744073709551615", "1", "overflow"},
		{"subtract", "u64", "0", "1", "overflow"},
		{"multiply", "u64", "9223372036854775808", "2", "overflow"},
		{"divide", "u64", "0", "0", "division by zero"},
		{"multiply", "f64", "1e308", "2.0", "overflow"},
		{"divide", "f64", "1.0", "-0.0", "division by zero"},
	};
	auto report = [](void *user, const sp_outcome *outcome) {
		if (!strcmp(outcome->node, "math") && outcome->diagnostic)
			*static_cast<string *>(user) = outcome->diagnostic;
	};
	for (const auto &c : cases) {
		ProjectRun run;
		string flow = arithmetic_flow(c.operation, c.type, c.left,
			c.right);
		SCOPED_TRACE(flow);
		ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
		ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag));
		string diagnostic;
		EXPECT_EQ(SP_ERROR, sp_graph_run(run.graph, 1, nullptr, report,
			&diagnostic, &run.diag));
		EXPECT_NE(string::npos, diagnostic.find(c.error)) << diagnostic;
		EXPECT_TRUE(samples.empty());
	}
}

TEST(Arithmetic, RequiresNumericTypeAndMatchingOperands)
{
	for (const string &flow : {
		arithmetic_flow("add", nullptr, "1", "2"),
		arithmetic_flow("add", "bool", "true", "false"),
		arithmetic_flow("subtract", "u64", "1", "2", "i64"),
		arithmetic_flow("multiply", "f64", "1.0", nullptr)}) {
		ProjectRun run;
		SCOPED_TRACE(flow);
		EXPECT_EQ(SP_ERROR, run.compile(flow));
		EXPECT_NE(string::npos, string(run.diag.text).find("math"))
			<< run.diag.text;
		EXPECT_EQ(0u, opened);
	}
}

static string mapped_card(const char *action, const char *target,
	const char *id = "mapped")
{
	return ",{\"id\":\"" + string(id) + "\",\"action\":\"" + action +
		"\",\"settings\":{\"pipeline\":\"" + target +
		"\"},\"inputs\":{\"value\":{\"node\":\"source\"," +
		"\"output\":\"text\"}}}";
}

TEST(ProjectRunner, OptionalMapPreservesReturnedNoneWhileFlatMapForwardsIt)
{
	const char *results[] = {
		R"("result":{"type":"text","optional":true},"clauses":[
		    {"nodes":[],"return":{"absent":true}}])",
		R"("result":{"type":"optional<text>"},"clauses":[
		    {"nodes":[],"return":{"type":"optional<text>",
		    "value":{"none":true}}}])"};
	for (const char *result : results) {
		ProjectRun run;
		string defs = R"({"nothing":{"inputs":{"x":{"type":"text"}},)";
		defs += string(result) + "}}";
		string cards = mapped_card("optional.map", "nothing", "map") +
			mapped_card("optional.flat-map", "nothing", "flat") +
			R"(,{"id":"pair","action":"tuple.pack2","inputs":{
			"first":{"node":"map","output":"value"},
			"second":{"node":"flat","output":"value"}}},
			{"id":"probe","action":"project.probe","inputs":{
			"in":{"node":"pair","output":"tuple"}}})";
		ASSERT_EQ(SP_OK, run.compile(project(defs, cards, "{}", true)))
			<< run.diag.text;
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		const sp_value *mapped = sp_get_item(samples[0].value, 0);
		const sp_value *flat = sp_get_item(samples[0].value, 1);
		ASSERT_STREQ("optional<optional<text>>", sp_value_type(mapped));
		ASSERT_NE(nullptr, sp_get_item(mapped, 0));
		EXPECT_EQ(nullptr, sp_get_item(sp_get_item(mapped, 0), 0));
		ASSERT_STREQ("optional<text>", sp_value_type(flat));
		EXPECT_EQ(nullptr, sp_get_item(flat, 0));
	}
}

TEST(ProjectRunner, OptionalCallsSkipNoneAndPropagateCalleeFailures)
{
	const char *defs = R"({"echo":{"inputs":{"item":{"type":"text"}},
		"result":{"type":"text","optional":true},"clauses":[{
		"nodes":[{"id":"called","action":"project.echo","inputs":{
		"text":{"var":"item"}}}],
		"return":{"node":"called","output":"text"}}]}})";
	for (const char *action : {"optional.map", "optional.flat-map"}) {
		ProjectRun run;
		string cards = mapped_card(action, "echo") +
			R"(,{"id":"probe","action":"project.probe","inputs":{
			"in":{"node":"mapped","output":"value"}}})";
		ASSERT_EQ(SP_OK, run.compile(project(defs, cards)))
			<< run.diag.text;
		ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag));
		vector<uint64_t> calls;
		auto report = [](void *user, const sp_outcome *outcome) {
			if (!strcmp(outcome->node, "called"))
				static_cast<vector<uint64_t> *>(user)
					->push_back(outcome->id);
		};
		EXPECT_EQ(SP_ERROR, sp_graph_run(run.graph, 0, nullptr, report,
			&calls, &run.diag));
		EXPECT_EQ((vector<uint64_t>{1, 3}), calls);
		ASSERT_EQ(2u, samples.size());
		EXPECT_EQ(nullptr, samples[1].value);
	}
}

TEST(ProjectRunner, OptionalCallsRequireExplicitlyNestedOptionalInputs)
{
	const char *defs = R"({"inspect":{"inputs":{
		"x":{"type":"optional<u64>"}},"result":{
		"type":"bool","optional":true},"clauses":[{"nodes":[{
		"id":"present","action":"optional.is-present","inputs":{
		"value":{"var":"x"}}}],"return":{
		"node":"present","output":"value"}}]}})";
	for (const char *action : {"optional.map", "optional.flat-map"}) {
		ProjectRun run;
		string prefix = R"(,{"id":"mapped","action":")" + string(action)
			+ R"(","settings":{"pipeline":"inspect"},"inputs":{
			"value":)";
		const char *suffix = R"(}},{"id":"probe","action":
			"project.probe","inputs":{"in":{
			"node":"mapped","output":"value"}}})";
		for (const char *bad : {R"({"absent":true})",
		    R"({"type":"optional<u64>","value":{"none":true}})"}) {
			ASSERT_EQ(SP_ERROR, run.compile(project(defs,
				prefix + bad + suffix, "{}", true)));
			EXPECT_NE(string::npos, string(run.diag.text).find(
				"mapped.value: expected optional<optional<u64>>"));
		}
		const char *present = R"({"type":"optional<optional<u64>>",
			"value":{"some":{"none":true}}})";
		ASSERT_EQ(SP_OK, run.compile(project(defs,
			prefix + present + suffix, "{}", true))) << run.diag.text;
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		const sp_value *result = samples[0].value;
		if (!strcmp(action, "optional.map"))
			result = sp_get_item(result, 0);
		ASSERT_NE(nullptr, result);
		ASSERT_STREQ("bool", sp_value_type(result));
		EXPECT_FALSE(sp_get_bool(result));
	}
}

TEST(ProjectRunner, OptionalMapResolvesARecursiveListParameter)
{
	ProjectRun run;
	const char *defs = R"({"walk":{"inputs":{"xs":{"type":"u64[N]"}},
		"decreases":"xs","result":{"type":"bool"},"clauses":[
		{"patterns":{"xs":{"tag":"empty"}},"nodes":[],
		"return":{"type":"bool","value":true}},
		{"patterns":{"xs":{"tag":"cons","tail":"tail"}},"nodes":[],
		"tailcall":{"pipeline":"walk","inputs":{
		"xs":{"var":"tail"}}}}]}})";
	const char *cards = R"(,{"id":"mapped","action":"optional.map",
		"settings":{"pipeline":"walk"},"inputs":{"value":{
		"type":"optional<u64[2]>","value":{"some":[1,2]}}}},
		{"id":"probe","action":"project.probe","inputs":{
		"in":{"node":"mapped","output":"value"}}})";
	ASSERT_EQ(SP_OK, run.compile(project(defs, cards, "{}", true)))
		<< run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	EXPECT_TRUE(sp_get_bool(samples[0].value));
}

TEST(ProjectCompiler, RejectsIncompatibleAndRecursiveOptionalCalls)
{
	ProjectRun run;
	string defs = R"({"identity":{"inputs":{"x":{"type":"text"}},
		"result":{"type":"text"},"clauses":[{"nodes":[],
		"return":{"var":"x"}}]}})";
	EXPECT_EQ(SP_ERROR, run.compile(project(defs,
		mapped_card("optional.flat-map", "identity"), "{}", true)));
	EXPECT_NE(string::npos, string(run.diag.text).find("optional result"));
	defs = R"({"loop":{"inputs":{"x":{"type":"text"}},
		"result":{"type":"optional<text>"},"clauses":[{"nodes":[
		{"id":"recur","action":"optional.flat-map","settings":{
		"pipeline":"loop"},"inputs":{"value":{"var":"x"}}}],
		"return":{"node":"recur","output":"value"}}]}})";
	EXPECT_EQ(SP_ERROR, run.compile(project(defs, "", "{}", true)));
	EXPECT_NE(string::npos, string(run.diag.text).find("recursive"));
}

string vmf_message(const char *mappings, size_t working = 65536)
{
	return R"({"id":"message","action":"vmf.message","settings":{
		"message_number":"K01.1","message_standard":"MIL-STD-6017B",
		"max_working_bytes":)" + std::to_string(working) + R"(,
		"elements":[
		{"key":"code","number_of_bits":5},
		{"key":"note","type":"text","text_encoding":"ascii_8",
		 "number_of_bits":24}]},"subcards":)" + string(mappings) + "}";
}

TEST(ProjectCompiler, BoundsVmfMessageStorageByItsMappings)
{
	ProjectRun run(VMF_MODULE);
	auto compile = [&](size_t working) {
		string cards = "," + vmf_message(R"([{"id":"note",
			"action":"vmf.field.text","settings":{"key":"note"},
			"inputs":{"value":{
			 "node":"source","output":"text"}}}])",
			working);
		cards += R"(,{"id":"probe","action":"project.probe","inputs":{
			"in":{"node":"message","output":"payload"}}})";
		return run.compile(project("{}", cards, "{}", true));
	};
	ASSERT_EQ(SP_OK, compile(16384)) << run.diag.text;
	const size_t bytes = sp_graph_memory_bytes(run.graph);
	ASSERT_EQ(SP_OK, compile(65536)) << run.diag.text;
	EXPECT_EQ(bytes, sp_graph_memory_bytes(run.graph));
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	EXPECT_STREQ("payload", sp_value_type(samples[0].value));
}

TEST(ProjectCompiler, PlansVmfFieldBatchesFromTheirFixedLength)
{
	ProjectRun run(VMF_MODULE);
	auto compile = [&](size_t max_items) {
		string batch = R"(,{"id":"batch","action":"vmf.fields.u64",
			"settings":{"key":"sample","max_items":)";
		batch += std::to_string(max_items) + R"(},"inputs":{
			"values":{"type":"u64[2]","value":[4,7]},
			"occurrences":{"type":"u64[1][2]",
			 "value":[[0],[1]]}}})";
		return run.compile(project("{}", batch, "{}", true));
	};
	ASSERT_EQ(SP_OK, compile(2)) << run.diag.text;
	const size_t bytes = sp_graph_memory_bytes(run.graph);
	ASSERT_EQ(SP_OK, compile(9)) << run.diag.text;
	EXPECT_EQ(bytes, sp_graph_memory_bytes(run.graph));
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	EXPECT_EQ(SP_ERROR, compile(1));
	EXPECT_NE(string::npos, string(run.diag.text).find("max_items"));
}

TEST(ProjectRunner, EmitsEmptyVmfFieldBatches)
{
	for (bool fixed : {false, true}) {
		ProjectRun run(VMF_MODULE);
		string length = fixed ? "[0]" : "[]";
		string cards = R"(,{"id":"batch","action":"vmf.fields.u64",
			"settings":{"key":"sample","max_items":0},
			"inputs":{"values":{"type":"u64)" + length +
			R"(","value":[]},"occurrences":{"type":"u64)" +
			length + length + R"(","value":[]}}},
			{"id":"probe","action":"project.probe","inputs":{
			 "in":{"node":"batch","output":"fields"}}})";
		ASSERT_EQ(SP_OK, run.compile(project("{}", cards, "{}", fixed)))
			<< run.diag.text;
		ASSERT_EQ(SP_OK, run.run(1)) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		ASSERT_NE(nullptr, samples[0].value);
		EXPECT_EQ("field" + length, sp_value_type(samples[0].value));
		EXPECT_EQ(0u, sp_get_count(samples[0].value));
	}
}

TEST(ProjectCompiler, RejectsInvalidVmfMessageMappingsBeforeOpening)
{
	ProjectRun run(VMF_MODULE);
	const char *const invalid[][2] = {
		{R"([{"id":"map","action":"vmf.field.u64",
		 "settings":{"key":"code"}},
		 {"id":"map","action":"vmf.field.text",
		 "settings":{"key":"note"}}])", "duplicate sub-card ID"},
		{R"([{"id":"map","action":"vmf.field.u64",
		 "settings":{"key":"code"},"inputs":{"value":{
		 "node":"source","output":"text"}}}])", "expected u64, got text"},
		{R"([{"id":"map","action":"vmf.field.u64",
		 "settings":{"key":"note"}}])", "expects text"},
		{R"([{"id":"map","action":"vmf.group-presence",
		 "settings":{"key":"unknown"}}])", "needs a matching scope"},
		{R"([{"id":"map","action":"vmf.fields.u64",
		 "settings":{"key":"unknown","max_items":1},"inputs":{
		 "values":{"type":"u64[1]","value":[1]},
		 "occurrences":{"type":"u64[1][1]","value":[[0]]}}}])",
		 "outside the layout"},
		{R"([{"id":"map","action":"vmf.field.u64",
		 "settings":{"key":"code","occurrence":[0]}}])",
		 "needs 0 occurrence indexes"},
	};
	for (const auto &test : invalid) {
		SCOPED_TRACE(test[0]);
		EXPECT_EQ(SP_ERROR,
			run.compile(project("{}", "," + vmf_message(test[0]),
				"{}", true)));
		const string detail = run.diag.text;
		EXPECT_NE(string::npos, detail.find("message/subcard/map"))
			<< detail;
		EXPECT_NE(string::npos, detail.find(test[1])) << detail;
	}
	EXPECT_EQ(0u, opened);
}

TEST(ProjectCompiler, RejectsVmfMessageCyclesAndPrivateActions)
{
	ProjectRun run(VMF_MODULE);
	const string mapping = vmf_message(R"([{"id":"map",
		"action":"vmf.field.u64","settings":{"key":"code"},
		"inputs":{"value":{"node":"cycle","output":"value"}}}])");
	const string cycle = "," + mapping + R"(,{"id":"cycle",
		"action":"core.cast","settings":{"type":"u64"},
		"inputs":{"value":{"node":"message","output":"payload"}}})";
	EXPECT_EQ(SP_ERROR, run.compile(project("{}", cycle, "{}", true)));
	EXPECT_NE(string::npos, string(run.diag.text).find("dependency cycle"))
		<< run.diag.text;
	EXPECT_EQ(SP_ERROR, run.compile(project("{}",
		R"(,{"id":"raw","action":"vmf.message-assembly"})", "{}", true)));
	EXPECT_NE(string::npos, string(run.diag.text).find("unknown action"))
		<< run.diag.text;
	const char *encoder = R"(,{"id":"encode","action":"vmf.encode-c",
		"settings":{"max_encoded_bytes":1024,
		"max_working_bytes":2097152}})";
	EXPECT_EQ(SP_ERROR, run.compile(project("{}", encoder, "{}", true)));
	EXPECT_NE(string::npos,
		string(run.diag.text).find("provide a layout or payload"))
		<< run.diag.text;
	EXPECT_EQ(0u, opened);
}

TEST(ProjectRunner, EncodesPayloadFromNamedVmfMessagePipeline)
{
	const string mapping = vmf_message(R"([{"id":"code",
		"action":"vmf.field.u64","settings":{"key":"code"},
		"inputs":{"value":{"type":"u64","value":3}}},
		{"id":"note","action":"vmf.field.text",
		 "settings":{"key":"note"},"inputs":{"value":{"var":"note"}}}])");
	const string definitions = R"({"compose":{
		"inputs":{"note":{"type":"text"}},"result":{"type":"payload"},
		"clauses":[{"nodes":[)" + mapping + R"(],
		"return":{"node":"message","output":"payload"}}]}})";
	const string compose = R"(,{"id":"compose","call":"compose",
		"inputs":{"note":{"node":"source","output":"text"}}})";
	auto encoder = [](const char *id, const char *limits = "",
			  size_t working = 2097152) {
		return R"(,{"action":"vmf.encode-c","id":")" + string(id) +
			R"(","settings":{"max_working_bytes":)" +
			std::to_string(working) +
			limits + R"(},"inputs":{"payload":{
			 "node":"compose","output":"value"}}})";
	};
	const char *probe = R"(,{"id":"probe","action":"project.probe",
		"inputs":{"in":{"node":"encode","output":"data"}}})";
	auto flow = [&](size_t pool, const string &nodes) {
		string json = project(definitions, compose + nodes, "{}", true);
		json.insert(1, "\"buffer_pool_bytes\":" +
			std::to_string(pool) + ",");
		return json;
	};
	string implicit = encoder("encode");
	string capped = encoder("encode", R"(,"max_encoded_bytes":1024)");
	string large = encoder("encode", "", 8u * 1024u * 1024u);
	string small = encoder("encode", "", 64u * 1024u);
	vector<uint8_t> bytes;
	size_t reserved = 0;
	for (const string &card : {capped, implicit, large, small}) {
		ProjectRun run(VMF_MODULE);
		size_t pool = bytes.empty() ? 1024 : bytes.size();
		ASSERT_EQ(SP_OK, run.compile(flow(pool, card + probe)))
			<< run.diag.text;
		size_t memory = sp_graph_memory_bytes(run.graph) - pool;
		EXPECT_LT(memory, 256u * 1024u);
		if (reserved)
			EXPECT_EQ(reserved, memory);
		reserved = memory;
		ASSERT_EQ(SP_OK, run.run(1)) << run.diag.text;
		ASSERT_EQ(1u, samples.size());
		ASSERT_TRUE(sp_value_is_buffered(samples[0].value));
		sp_span packet = sp_get_span(samples[0].value);
		ASSERT_GT(packet.size, 4u);
		vector<uint8_t> actual(packet.data, packet.data + packet.size);
		if (bytes.empty())
			bytes = actual;
		else
			EXPECT_EQ(bytes, actual);
	}
	{
		ProjectRun short_pool(VMF_MODULE);
		ASSERT_EQ(SP_OK, short_pool.compile(
			flow(bytes.size() - 1, implicit + probe)))
			<< short_pool.diag.text;
		EXPECT_EQ(SP_ERROR, short_pool.run(1));
	}
	for (const char *setting : {R"(,"max_json_bytes":4096)",
				    R"(,"unused_fields":"error")"}) {
		ProjectRun obsolete(VMF_MODULE);
		EXPECT_EQ(SP_ERROR, obsolete.compile(flow(bytes.size(),
			encoder("encode", setting) + probe)));
	}
	const char *report = R"(,{"id":"probe","action":"project.probe",
		"inputs":{"in":{"node":"encode","output":"report"}}})";
	{
		ProjectRun obsolete(VMF_MODULE);
		EXPECT_EQ(SP_ERROR, obsolete.compile(flow(bytes.size(),
			implicit + report)));
		EXPECT_NE(string::npos,
			string(obsolete.diag.text).find("encode.report"));
	}
	ProjectRun live(VMF_MODULE);
	const char *join = R"(,{"id":"pair","action":"tuple.pack2","inputs":{
		"first":{"node":"encode","output":"data"},
		"second":{"node":"other","output":"data"}}})";
	string second = encoder("other");
	ASSERT_EQ(SP_OK, live.compile(flow(2 * bytes.size() - 1,
		implicit + second + join))) << live.diag.text;
	EXPECT_EQ(SP_ERROR, live.run(1));
}

TEST(ProjectRunner, SizesOneEncoderForBothDeclaredLayouts)
{
	string first = vmf_message(R"([{"id":"code",
		"action":"vmf.field.u64","settings":{"key":"code"},
		"inputs":{"value":{"type":"u64","value":3}}},
		{"id":"note","action":"vmf.field.text",
		"settings":{"key":"note"},
		"inputs":{"value":{"type":"text","value":"yes"}}}])");
	string second = first;
	second.replace(second.find("K01.1"), 5, "K01.2");
	const string definitions = R"({"compose":{
		"inputs":{"first":{"type":"bool"}},"result":{"type":"payload"},
		"clauses":[{"patterns":{"first":{"tag":"true"}},"nodes":[)" +
		first + R"(],"return":{"node":"message","output":"payload"}},
		{"patterns":{"first":{"tag":"false"}},"nodes":[)" +
		second +
		R"(],"return":{"node":"message","output":"payload"}}]}})";
	const char *cards = R"(,{"id":"items","action":"array.each","inputs":{
		"array":{"type":"bool[3]","value":[true,false,true]}}},
		{"id":"item","action":"tuple.unpack2","inputs":{
		"tuple":{"node":"items","output":"value"}}},
		{"id":"compose","call":"compose","inputs":{
		"first":{"node":"item","output":"second"}}},
		{"id":"encode","action":"vmf.encode-c","settings":{
		"max_encoded_bytes":1024,"max_working_bytes":2097152},"inputs":{
		"payload":{"node":"compose","output":"value"}}},
		{"id":"probe","action":"project.probe","inputs":{
		"in":{"node":"encode","output":"data"}}})";
	ProjectRun run(VMF_MODULE);
	ASSERT_EQ(SP_OK, run.compile(project(definitions, cards, "{}", true)))
		<< run.diag.text;
	size_t memory = sp_graph_memory_bytes(run.graph) -
		sp_graph_buffer_pool_bytes(run.graph);
	EXPECT_LT(memory, 256u * 1024u);
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	EXPECT_NE(text(samples[0].value), text(samples[1].value));
	EXPECT_EQ(text(samples[0].value), text(samples[2].value));
}

TEST(ProjectCompiler, ChecksCoverageOfMultiArgumentPatterns)
{
	ProjectRun run;
	string prefix = R"({"choose":{
		"inputs":{"a":{"type":"bool"},"b":{"type":"bool"}},
		"result":{"type":"bool"}, "clauses":[
			{"patterns":{"a":{"tag":"true"}},"nodes":[],
			 "return":{"var":"a"}},
			{"patterns":{"b":{"tag":"true"}},"nodes":[],
			 "return":{"var":"b"}})";
	EXPECT_EQ(SP_ERROR, run.compile(project(prefix + "]}}")));
	EXPECT_NE(string::npos, string(run.diag.text).find("a=false, b=false"));
	prefix += R"(,{"nodes":[],"return":{"var":"a"}})";
	EXPECT_EQ(SP_OK, run.compile(project(prefix + "]}}"))) << run.diag.text;
	prefix += R"(,{"patterns":{"a":{"tag":"false"}},"nodes":[],
		"return":{"var":"a"}})";
	EXPECT_EQ(SP_ERROR, run.compile(project(prefix + "]}}")));
	EXPECT_NE(string::npos,
		string(run.diag.text).find("clause 4 is shadowed"));
	EXPECT_EQ(0u, opened);
}

string recursive(const string &step, const char *items_mode = "required")
{
	return R"({"walk":{"inputs":{"items":{"type":"u64[]","mode":")" +
	       string(items_mode) + R"("}},"result":{"type":"u64"},
		"decreases":"items","clauses":[
		{"patterns":{"items":{"tag":"empty"}},"nodes":[],
		 "return":{"type":"u64","value":0}},
		{"patterns":{"items":{"tag":"cons","tail":"rest"}},)" +
	       step + "}]}}";
}

TEST(ProjectCompiler, RecursionRequiresDirectTailOfMatchedArray)
{
	ProjectRun run;
	const char *repeat = R"("nodes":[],"tailcall":{"pipeline":"walk",
		"inputs":{"items":{"var":"items"}}})";
	EXPECT_EQ(SP_ERROR, run.compile(project(recursive(repeat))));
	EXPECT_NE(string::npos,
		string(run.diag.text).find("pass the matched tail"));
	const char *ordinary = R"("nodes":[{"id":"again","call":"walk",
		"inputs":{"items":{"var":"rest"}}}],
		"return":{"node":"again","output":"value"})";
	EXPECT_EQ(SP_ERROR, run.compile(project(recursive(ordinary))));
	EXPECT_NE(string::npos,
		string(run.diag.text).find("must be a tail call"));
	EXPECT_EQ(
		SP_ERROR, run.compile(project(recursive(repeat, "optional"))));
	EXPECT_NE(string::npos, string(run.diag.text).find("required array"));
	EXPECT_EQ(0u, opened);
}

TEST(ProjectCompiler, RejectsIncorrectAndVariableListTypesInVersionThree)
{
	ProjectRun run;
	const char *wrong_length = R"(,
		{"id":"data","action":"core.constant",
		 "settings":{"type":"u64[2]"},
		 "inputs":{"value":{"type":"u64[2]","value":[1]}}})";
	EXPECT_EQ(SP_ERROR,
		run.compile(project("{}", wrong_length, "{}", true)));
	EXPECT_NE(string::npos, string(run.diag.text).find("exactly 2 items"));
	const char *wrong_connection = R"(,
		{"id":"data","action":"array.make","settings":{"type":"u64"},
		 "inputs":{"item.0":{"type":"u64","value":5}}},
		{"id":"record","action":"record.make",
		 "settings":{"type":"record<sample>"},
		 "inputs":{"items":{"node":"data","output":"array"}}})";
	const char *records = R"({"sample":{"items":{"type":"u64[2]"}}})";
	EXPECT_EQ(SP_ERROR,
		run.compile(project("{}", wrong_connection, records, true)));
	EXPECT_NE(string::npos,
		string(run.diag.text).find("expected u64[2], got u64[1]"));
	EXPECT_EQ(SP_ERROR, run.compile(project("{}", "",
		R"({"sample":{"items":{"type":"u64[]"}}})", true)));
	EXPECT_EQ(SP_ERROR, run.compile(project(R"({"f":{
		"inputs":{"items":{"type":"u64[N]"}},"result":{"type":"u64"},
		"clauses":[{"nodes":[],"return":{"type":"u64","value":0}}]}})",
		"", "{}", true)));
	EXPECT_EQ(0u, opened);
}

TEST(ProjectCompiler, AcceptsSymbolicTailsOfLongRecordTypes)
{
	ProjectRun run;
	const char *records = R"({"abcdefghijklmnopqrst":{}})";
	const char *definition = R"({"walk":{
		"inputs":{"items":{"type":"record<abcdefghijklmnopqrst>[N]"}},
		"decreases":"items","result":{"type":"u64"},"clauses":[
		{"patterns":{"items":{"tag":"empty"}},"nodes":[],
		 "return":{"type":"u64","value":0}},
		{"patterns":{"items":{"tag":"cons","tail":"tail"}},"nodes":[],
		 "tailcall":{"pipeline":"walk","inputs":{
			"items":{"var":"tail"}}}}]}})";
	EXPECT_EQ(SP_OK, run.compile(project(definition, "", records, true)))
		<< run.diag.text;
}

TEST(ProjectRunner, TraversesExactListsUsingBoundRecursiveLength)
{
	ProjectRun run;
	const char *definition = R"({"walk":{
		"inputs":{"items":{"type":"u64[N]"},"last":{"type":"u64"}},
		"decreases":"items","result":{"type":"u64"},"clauses":[
		{"patterns":{"items":{"tag":"empty"}},"nodes":[],
		 "return":{"var":"last"}},
		{"patterns":{"items":{
		 "tag":"cons","head":"head","tail":"tail"}},
		 "nodes":[],"tailcall":{"pipeline":"walk","inputs":{
			"items":{"var":"tail"},"last":{"var":"head"}}}}]}})";
	const char *cards = R"(,
		{"id":"two","action":"array.make","settings":{"type":"u64"},
		 "inputs":{"item.0":{"type":"u64","value":5},
			"item.1":{"type":"u64","value":17}}},
		{"id":"zero","action":"array.make","settings":{"type":"u64"}},
		{"id":"length","action":"array.length",
		 "settings":{"type":"u64"},
		 "inputs":{"array":{"node":"zero","output":"array"}}},
		{"id":"call","call":"walk","inputs":{
			"items":{"node":"two","output":"array"},
			"last":{"node":"length","output":"length"}}},
		{"id":"probe","action":"project.probe","inputs":{
		 "in":{"node":"call","output":"value"}}})";
	ASSERT_EQ(SP_OK, run.compile(project(definition, cards, "{}", true)))
		<< run.diag.text;
	ASSERT_EQ(SP_OK, run.run(1)) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	ASSERT_STREQ("u64", sp_value_type(samples[0].value));
	EXPECT_EQ(17u, sp_get_u64(samples[0].value));
}

sp_status wrong_list(void *, uint64_t, const sp_value *const *, size_t,
	sp_emit emit, void *context, sp_diagnostic *)
{
	const sp_value *item = sp_make_u64_class(7, 0);
	sp_value *list = sp_internal_make_sequence_class("u64[1]", &item, 1, 1);
	sp_value_release(item);
	EXPECT_NE(nullptr, list);
	return sp_emit_owned(emit, context, 0, list);
}

static sp_status plan_wrong_list(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *)
{
	if (output_count != 1)
		return SP_ERROR;
	*memory = {};
	outputs[0] = {true, 2 * sizeof(sp_value *), false, 0};
	return SP_OK;
}

sp_status register_wrong_list(const sp_host_v5 *host)
{
	static const sp_port outputs[] = {{"items", "u64[2]", 0}};
	static const sp_action action = {"project.wrong-list", "Wrong list",
		nullptr, 0, outputs, 1, nullptr, 0, 0, nullptr, nullptr,
		wrong_list, nullptr};
	static const sp_allocation_class classes[] = {
		{sp_value_allocation_size(0), 0, 1},
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	return host->add_action(host->context, &action) == SP_OK &&
	                       host->add_memory_plan(host->context, &action,
	                                             plan_wrong_list) ==
	                               SP_OK &&
	                       host->add_allocation_classes(host->context,
	                                                    &action, classes,
	                                                    2) == SP_OK &&
	                       host->require_class_outputs(host->context,
	                                                   &action) == SP_OK &&
	                       host->require_class_allocations(host->context,
	                                                       &action) == SP_OK
	               ? SP_OK
	               : SP_ERROR;
}

TEST(ProjectRunner, RejectsWrongExactLengthEmittedByNativeAction)
{
	ProjectRun run;
	ASSERT_EQ(SP_OK,
		sp_registry_register_v5(&run.registry, register_wrong_list,
			&run.diag)) << run.diag.text;
	const char *cards = R"(,{"id":"wrong","action":"project.wrong-list"},
		{"id":"probe","action":"project.probe","inputs":{
		 "in":{"node":"wrong","output":"items"}}})";
	ASSERT_EQ(SP_OK, run.compile(project("{}", cards, "{}", true)))
		<< run.diag.text;
	EXPECT_EQ(SP_ERROR, run.run(1));
	EXPECT_TRUE(samples.empty());
}

TEST(ProjectCompiler, RejectsTailCallOutsideRecursiveGroup)
{
	ProjectRun run;
	EXPECT_EQ(SP_ERROR, run.compile(project(R"({
		"leaf":{"inputs":{},"result":{"type":"u64"},"clauses":[
			{"nodes":[],"return":{"type":"u64","value":1}}]},
		"wrapper":{"inputs":{},"result":{"type":"u64"},"clauses":[
			{"nodes":[],"tailcall":{"pipeline":"leaf",
			 "inputs":{}}}]}
	})")));
	EXPECT_NE(string::npos, string(run.diag.text).find("recursive group"));
}

TEST(ProjectCompiler, SupportsCommentCardsInReusablePipelines)
{
	ProjectRun run;
	const char *definitions = R"({"noted":{"inputs":{},
		"result":{"type":"bool"},"clauses":[{"nodes":[
		{"id":"note","action":"core.comment","settings":{
		"text":"A reusable pipeline note"}}],"return":{
		"type":"bool","value":true}}]}})";
	const char *cards = R"(,{"id":"entry-note","action":"core.comment",
		"settings":{"text":"An entry pipeline note"}},
		{"id":"call","call":"noted"})";
	ASSERT_EQ(SP_OK, run.compile(project(definitions, cards, "{}", true)))
		<< run.diag.text;
	EXPECT_EQ(SP_OK, run.run(1)) << run.diag.text;

	ProjectRun missing;
	EXPECT_EQ(SP_ERROR, missing.compile(project("{}",
		R"(,{"id":"note","action":"core.comment"})", "{}", true)));
	EXPECT_NE(string::npos, string(missing.diag.text).find(
		"missing setting text"));
}

TEST(ProjectCompiler, RejectsEntryOnlyActionsInReusablePipelines)
{
	ProjectRun run;
	ASSERT_EQ(SP_OK, sp_registry_load(&run.registry, XML_MODULE, &run.diag))
		<< run.diag.text;
	ASSERT_EQ(SP_OK, sp_registry_load(&run.registry, TAK_MODULE, &run.diag))
		<< run.diag.text;
	const char *actions[] = {"project.source", "file.read", "file.write",
		"udp.receive", "udp.send", "multicast.receive", "tak.server"};
	for (const char *action : actions) {
		SCOPED_TRACE(action);
		string definitions =
			R"({"f":{"inputs":{},
			"result":{"type":"bool"},"clauses":[{"nodes":[
				{"id":"forbidden","action":")" +
			string(action) +
			R"("}],"return":{"type":"bool","value":true}}]}})";
		EXPECT_EQ(SP_ERROR, run.compile(project(definitions)));
		EXPECT_NE(
			string::npos, string(run.diag.text).find("entry-only"))
			<< run.diag.text;
	}
	EXPECT_EQ(0u, opened);
}

const char *const mutual = R"({
	"first":{"inputs":{"items":{"type":"u64[]"},"acc":{"type":"u64"}},
		"result":{"type":"u64"},"decreases":"items","clauses":[
		{"patterns":{"items":{"tag":"empty"}},"nodes":[],
		 "return":{"var":"acc"}},
		{"patterns":{"items":{"tag":"cons","head":"v","tail":"rem"}},
		 "nodes":[],"tailcall":{"pipeline":"second",
		 "inputs":{"rest":{"var":"rem"},"last":{"var":"v"}}}}]},
	"second":{"inputs":{"rest":{"type":"u64[]"},"last":{"type":"u64"}},
		"result":{"type":"u64"},"decreases":"rest","clauses":[
		{"patterns":{"rest":{"tag":"empty"}},"nodes":[],
		 "return":{"var":"last"}},
		{"patterns":{"rest":{"tag":"cons","head":"v","tail":"rem"}},
		 "nodes":[],"tailcall":{"pipeline":"first",
		 "inputs":{"items":{"var":"rem"},"acc":{"var":"v"}}}}]}
})";

TEST(ProjectCompiler, RecursiveGroupChecksSharedResultAndArrayTypes)
{
	ProjectRun run;
	string definitions = mutual;
	size_t first_result = definitions.find(R"("result":{"type":"u64"})");
	ASSERT_NE(string::npos, first_result);
	definitions.replace(first_result,
		sizeof(R"("result":{"type":"u64"})") - 1,
		R"("result":{"type":"u64","optional":true})");
	EXPECT_EQ(SP_ERROR, run.compile(project(definitions)));
	EXPECT_NE(string::npos, string(run.diag.text).find("decreasing types"));
	definitions = mutual;
	size_t second_array = definitions.find(R"("rest":{"type":"u64[]"})");
	ASSERT_NE(string::npos, second_array);
	definitions.replace(second_array,
		sizeof(R"("rest":{"type":"u64[]"})") - 1,
		R"("rest":{"type":"i64[]"})");
	EXPECT_EQ(SP_ERROR, run.compile(project(definitions)));
	EXPECT_NE(string::npos, string(run.diag.text).find("decreasing types"));
}

TEST(ProjectRunner, MutuallyRecursivePipelinesConsumeALongArray)
{
	ProjectRun run;
	string items;
	for (unsigned i = 0; i < 20000; ++i)
		items += "1,";
	items += "4242";
	string cards = R"(,{"id":"last","call":"first","inputs":{
		"items":{"type":"u64[]","value":[)" +
		       items + R"(]},
		"acc":{"type":"u64","value":0}}},
		{"id":"probe","action":"project.probe","inputs":{
		"in":{"node":"last","output":"value"}}})";
	const string flow = project(mutual, cards);
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, run.run(2)) << run.diag.text;
	ASSERT_EQ(2u, samples.size());
	for (size_t i = 0; i < samples.size(); ++i) {
		EXPECT_EQ(i + 1, samples[i].event);
		ASSERT_STREQ("u64", sp_value_type(samples[i].value));
		EXPECT_EQ(4242u, sp_get_u64(samples[i].value));
	}
	ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
	ASSERT_EQ(SP_OK, sp_graph_open(run.graph, &run.diag));
	unsigned checks = 0;
	const auto stop = [](void *context) {
		return ++*static_cast<unsigned *>(context) == 10;
	};
	EXPECT_EQ(SP_OK,
		sp_graph_run(run.graph, 1, stop, nullptr, &checks, &run.diag));
	EXPECT_EQ(10u, checks);
	EXPECT_EQ(2u, samples.size());
}

TEST(ProjectRunner, MutualRecursionConsumesAnExactList)
{
	ProjectRun run;
	string definitions = mutual;
	for (size_t pos = definitions.find("u64[]"); pos != string::npos;
		pos = definitions.find("u64[]", pos + 1))
		definitions.replace(pos, sizeof("u64[]") - 1, "u64[N]");
	string items;
	for (unsigned i = 0; i < 20000; ++i)
		items += "1,";
	items += "4242";
	const string cards = R"(,{"id":"last","call":"first","inputs":{
		"items":{"type":"u64[20001]","value":[)" +
		items + R"(]},"acc":{"type":"u64","value":0}}},
		{"id":"probe","action":"project.probe","inputs":{
		 "in":{"node":"last","output":"value"}}})";
	ASSERT_EQ(SP_OK, run.compile(project(definitions, cards, "{}", true)))
		<< run.diag.text;
	ASSERT_EQ(SP_OK, run.run(1)) << run.diag.text;
	ASSERT_EQ(1u, samples.size());
	EXPECT_EQ(4242u, sp_get_u64(samples[0].value));
}

TEST(ProjectRunner, PreservesCallerBindingsAcrossNestedRecursiveCalls)
{
	ProjectRun run;
	string definitions = mutual;
	definitions.pop_back();
	definitions += R"(,
		"walk":{"inputs":{"batches":{"type":"u64[][]"},
		 "last":{"type":"u64"}},"result":{"type":"u64"},
		 "decreases":"batches","clauses":[
		 {"patterns":{"batches":{"tag":"empty"}},"nodes":[],
		  "return":{"var":"last"}},
		 {"patterns":{"batches":{"tag":"cons","tail":"rest"}},
		  "nodes":[],"tailcall":{"pipeline":"visit","inputs":{
		   "batches":{"var":"rest"},"last":{"var":"last"}}}}]},
		"visit":{"inputs":{"batches":{"type":"u64[][]"},
		 "last":{"type":"u64"}},"result":{"type":"u64"},
		 "decreases":"batches","clauses":[
		 {"patterns":{"batches":{"tag":"empty"}},"nodes":[],
		  "return":{"var":"last"}},
		 {"patterns":{"batches":{"tag":"cons","head":"batch",
		  "tail":"rest"}},"nodes":[
		  {"id":"last","call":"first","inputs":{"items":{"var":"batch"},
		   "acc":{"var":"last"}}}],"tailcall":{"pipeline":"walk",
		  "inputs":{"batches":{"var":"rest"},
		   "last":{"node":"last","output":"value"}}}}]},
		"wrap":{"inputs":{"tag":{"type":"optional<text>"}},
		 "result":{"type":"tuple<optional<text>,u64>"},
		 "clauses":[{"nodes":[
		  {"id":"walk","call":"walk","inputs":{
		   "batches":{"type":"u64[][]",
		    "value":[[],[9,2],[],[1,42],[],[]]},
		   "last":{"type":"u64","value":0}}},
		  {"id":"join","action":"tuple.pack2","inputs":{
		   "first":{"var":"tag"},
		   "second":{"node":"walk","output":"value"}}}],
		  "return":{"node":"join","output":"tuple"}}]}
	})";
	const char *cards = R"(,
		{"id":"wrap","call":"wrap","inputs":{
		 "tag":{"node":"source","output":"text"}}},
		{"id":"probe","action":"project.probe","inputs":{
		 "in":{"node":"wrap","output":"value"}}})";
	const string flow = project(definitions, cards);
	for (unsigned snapshot = 0; snapshot < 2; ++snapshot) {
		ASSERT_EQ(SP_OK, run.compile(flow)) << run.diag.text;
		ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	}
	const char *tags[] = {"yes", nullptr, "bad"};
	ASSERT_EQ(2 * SP_COUNT(tags), samples.size());
	for (size_t i = 0; i < samples.size(); ++i) {
		size_t event = i % SP_COUNT(tags);
		EXPECT_EQ(event + 1, samples[i].event);
		const sp_value *tuple = samples[i].value;
		ASSERT_EQ(2u, sp_get_count(tuple));
		const sp_value *tag = sp_get_item(sp_get_item(tuple, 0), 0);
		if (tags[event])
			EXPECT_EQ(tags[event], text(tag));
		else
			EXPECT_EQ(nullptr, tag);
		EXPECT_EQ(42u, sp_get_u64(sp_get_item(tuple, 1)));
	}
}

TEST(ProjectCompiler, RejectsUnknownDuplicateAndRecursiveRecordFields)
{
	ProjectRun run;
	const char *schemas[] = {
		R"({"a":{"field":{"type":"record<unknown>[]"}}})",
		R"({"a":{"field":{"type":"text"},"field":{"type":"u64"}}})",
		R"({"a":{"field":{"type":"record<a>"}}})",
		R"({"a":{"field":{"type":"record<b>[]"}},
		    "b":{"field":{"type":"record<a>[][]","optional":true}}})"};
	for (size_t i = 0; i < SP_COUNT(schemas); ++i) {
		SCOPED_TRACE(schemas[i]);
		EXPECT_EQ(SP_ERROR, run.compile(project("{}", "", schemas[i])));
		const char *issue =
			i < 2 ? "invalid fields" : "recursive schema";
		EXPECT_NE(string::npos, string(run.diag.text).find(issue));
	}
}

TEST(ProjectCompiler, ValidatesDeclarationIdentifiers)
{
	ProjectRun run;
	string bad_entry = project("{}");
	bad_entry.replace(bad_entry.find("main"), 4, "entry name");
	EXPECT_EQ(SP_ERROR, run.compile(bad_entry));
	EXPECT_NE(string::npos, string(run.diag.text).find("named entry"));
	const string body = R"(:{"inputs":{},"result":{"type":"bool"},
		"clauses":[{"nodes":[],
		 "return":{"type":"bool","value":true}}]})";
	const string longest = "_" + string(59, 'X') + "-09";
	EXPECT_EQ(SP_OK,
		run.compile(project("{\"" + longest + "\"" + body + "}")))
		<< run.diag.text;
	for (const string &name :
		{string("5name"), string("two words"), longest + "x"}) {
		SCOPED_TRACE(name);
		EXPECT_EQ(SP_ERROR,
			run.compile(project("{\"" + name + "\"" + body + "}")));
		EXPECT_NE(string::npos, string(run.diag.text).find("pipeline"));
	}
	EXPECT_EQ(SP_ERROR, run.compile(project("{}", "",
				    R"({"abcdefghijklmnopqrstu":{}})")));
	EXPECT_NE(string::npos, string(run.diag.text).find("record"));
	EXPECT_EQ(SP_ERROR, run.compile(project("{}", "",
				    R"({"r":{"has.dot":{"type":"u64"}}})")));
	EXPECT_NE(string::npos, string(run.diag.text).find("invalid fields"));
	const char *invalid_param = R"({"f":{
		"inputs":{"has.dot":{"type":"u64"}},"result":{"type":"u64"},
		"clauses":[{"nodes":[],"return":{"type":"u64","value":1}}]}})";
	EXPECT_EQ(SP_ERROR, run.compile(project(invalid_param)));
	EXPECT_NE(string::npos, string(run.diag.text).find("invalid inputs"));
	const char *invalid_alias = R"({"f":{
		"inputs":{"a":{"type":"u64[]"}},"result":{"type":"u64[]"},
		"clauses":[{"patterns":{"a":{"tag":"cons","tail":"has.dot"}},
		 "nodes":[],"return":{"var":"a"}}]}})";
	EXPECT_EQ(SP_ERROR, run.compile(project(invalid_alias)));
	EXPECT_NE(string::npos, string(run.diag.text).find("invalid pattern"));
}

TEST(ProjectCompiler, KeepsSameShapedRecordTypesDistinct)
{
	ProjectRun run;
	const char *records = R"({"left":{"code":{"type":"u64"}},
		"right":{"code":{"type":"u64"}}})";
	const char *cards = R"(,{"id":"make","action":"record.make",
		"settings":{"type":"record<left>"},
		"inputs":{"code":{"type":"u64","value":3}}},
		{"id":"get","action":"record.get",
		 "settings":{"type":"record<right>","field":"code"},
		 "inputs":{"record":{"node":"make","output":"value"}}})";
	EXPECT_EQ(SP_ERROR, run.compile(project("{}", cards, records)));
	EXPECT_NE(string::npos,
		string(run.diag.text)
			.find("expected record<right>, got record<left>"));
}

TEST(ProjectRunner, RecordAliasesPreserveAbsentOptionalFields)
{
	ProjectRun run;
	const char *records = R"({"sample":{"code":{"type":"u64"},
		"label":{"type":"text","optional":true}}})";
	const char *definitions = R"({
		"label":{"inputs":{"record":{"type":"record<sample>"}},
		 "result":{"type":"text","optional":true},"clauses":[{
		 "patterns":{"record":{"tag":"record",
		 "fields":{"label":"name"}}},
		 "nodes":[{"id":"show","call":"optional",
		 "inputs":{"name":{"var":"name"}}}],
		 "return":{"node":"show","output":"value"}}]},
		"optional":{"inputs":{"name":{"type":"text","mode":"optional"}},
		 "result":{"type":"text","optional":true},"clauses":[
		 {"patterns":{"name":{"tag":"present","bind":"given"}},
		  "nodes":[],"return":{"var":"given"}},
		 {"patterns":{"name":{"tag":"absent"}},"nodes":[],
		  "return":{"absent":true}}]}})";
	const char *cards = R"(,{"id":"record","action":"record.make",
		"settings":{"type":"record<sample>"},"inputs":{
		"code":{"type":"u64","value":7},
		"label":{"node":"source","output":"text"}}},
		{"id":"label","call":"label","inputs":{
		 "record":{"node":"record","output":"value"}}},
		{"id":"probe","action":"project.probe","inputs":{
		 "in":{"node":"label","output":"value"}}})";
	ASSERT_EQ(SP_OK, run.compile(project(definitions, cards, records)))
		<< run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	EXPECT_EQ("yes", text(samples[0].value));
	EXPECT_EQ(nullptr, samples[1].value);
	EXPECT_EQ("bad", text(samples[2].value));
}

const char *const recovering = R"({
		"recover":{"inputs":{"x":{"type":"text","mode":"outcome"}},
		 "result":{"type":"text"},"clauses":[
		 {"patterns":{"x":{"tag":"present","bind":"value"}},
		  "nodes":[],"return":{"var":"value"}},
		 {"patterns":{"x":{"tag":"absent"}},"nodes":[],
		  "return":{"type":"text","value":"missing"}},
		 {"patterns":{"x":{"tag":"failed","bind":"why"}},
		  "nodes":[],"return":{"var":"why"}}]}})";
const char *const observe_recovery =
	R"(,{"id":"echo","action":"project.echo","inputs":{
		"text":{"node":"source","output":"text"}}},
		{"id":"recover","call":"recover","inputs":{
		 "x":{"node":"echo","output":"text"}}},
		{"id":"probe","action":"project.probe","inputs":{
		 "in":{"node":"recover","output":"value"}}})";
TEST(ProjectRunner, OutcomePatternsHandlePresentAbsentAndFailedInputs)
{
	ProjectRun run;
	ASSERT_EQ(SP_OK, run.compile(project(recovering, observe_recovery)))
		<< run.diag.text;
	ASSERT_EQ(SP_OK, run.run()) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	EXPECT_EQ("yes", text(samples[0].value));
	EXPECT_EQ("missing", text(samples[1].value));
	EXPECT_NE(
		string::npos, text(samples[2].value).find("synthetic failure"));
}

TEST(ProjectRunner, UnrecoveredFanoutFailsWhileRecoveredOutputCompletes)
{
	ProjectRun run;
	const char *independent_route = R"(,
		{"id":"unrecovered","action":"project.echo","inputs":{
		 "text":{"node":"echo","output":"text"}}})";
	string cards = string(observe_recovery) + independent_route;
	ASSERT_EQ(SP_OK, run.compile(project(recovering, cards)))
		<< run.diag.text;
	EXPECT_EQ(SP_ERROR, run.run());
	ASSERT_EQ(3u, samples.size());
	EXPECT_EQ(3u, samples[2].event);
	EXPECT_NE(
		string::npos, text(samples[2].value).find("synthetic failure"));
}

TEST(ProjectRunner, AbsentResultFromFailedClauseDoesNotRecoverFailure)
{
	ProjectRun run;
	const char *definitions = R"({
		"recover":{"inputs":{"x":{"type":"text","mode":"outcome"}},
		 "result":{"type":"text","optional":true},"clauses":[
		 {"patterns":{"x":{"tag":"present","bind":"value"}},
		  "nodes":[],"return":{"var":"value"}},
		 {"patterns":{"x":{"tag":"absent"}},"nodes":[],
		  "return":{"absent":true}},
		 {"patterns":{"x":{"tag":"failed"}},"nodes":[],
		  "return":{"absent":true}}]}})";
	ASSERT_EQ(SP_OK, run.compile(project(definitions, observe_recovery)))
		<< run.diag.text;
	EXPECT_EQ(SP_ERROR, run.run());
	ASSERT_EQ(2u, samples.size());
	EXPECT_EQ(1u, samples[0].event);
	EXPECT_EQ("yes", text(samples[0].value));
	EXPECT_EQ(2u, samples[1].event);
	EXPECT_EQ(nullptr, samples[1].value);
}

TEST(ProjectRunner, RecordMemberAndArrayTailShareRetainedValues)
{
	ProjectRun run;
	const char *records = R"({"sample":{"items":{"type":"u64[]"}}})";
	const char *definitions = R"({"suffix":{
		"inputs":{"items":{"type":"u64[]"}},"result":{"type":"u64[]"},
		"clauses":[
		{"patterns":{"items":{"tag":"cons","tail":"rest"}},"nodes":[],
		 "return":{"var":"rest"}},
		{"patterns":{"items":{"tag":"empty"}},"nodes":[],
		 "return":{"var":"items"}}]}})";
	const char *cards = R"(,
		{"id":"data","action":"core.constant",
		 "settings":{"type":"u64[]"},
		 "inputs":{"value":{"type":"u64[]","value":[5,7,9]}}},
		{"id":"data-probe","action":"project.probe","inputs":{
		 "in":{"node":"data","output":"value"}}},
		{"id":"record","action":"record.make",
		 "settings":{"type":"record<sample>"},"inputs":{
		 "items":{"node":"data","output":"value"}}},
		{"id":"member","action":"record.get",
		 "settings":{"type":"record<sample>","field":"items"},"inputs":{
		 "record":{"node":"record","output":"value"}}},
		{"id":"member-probe","action":"project.probe","inputs":{
		 "in":{"node":"member","output":"value"}}},
		{"id":"tail","call":"suffix","inputs":{
		 "items":{"node":"member","output":"value"}}},
		{"id":"tail-probe","action":"project.probe","inputs":{
		 "in":{"node":"tail","output":"value"}}})";
	ASSERT_EQ(SP_OK, run.compile(project(definitions, cards, records)))
		<< run.diag.text;
	ASSERT_EQ(SP_OK, run.run(1)) << run.diag.text;
	ASSERT_EQ(3u, samples.size());
	EXPECT_EQ(samples[0].value, samples[1].value);
	ASSERT_EQ(3u, sp_get_count(samples[0].value));
	ASSERT_EQ(2u, sp_get_count(samples[2].value));
	const auto *const tail = samples[2].value;
	EXPECT_EQ(sp_get_item(samples[0].value, 1), sp_get_item(tail, 0));
	EXPECT_EQ(sp_get_item(samples[0].value, 2), sp_get_item(tail, 1));
	sp_graph_destroy(run.graph);
	run.graph = nullptr;
	sp_value_release(samples[0].value);
	sp_value_release(samples[1].value);
	samples[0].value = samples[1].value = nullptr;
	EXPECT_EQ(7u, sp_get_u64(sp_get_item(tail, 0)));
	EXPECT_EQ(9u, sp_get_u64(sp_get_item(tail, 1)));
}

TEST(ProjectRunner, ManyCallResultsKeepDistinctTailViews)
{
	ProjectRun run;
	const char *definitions = R"({"suffix":{
		"inputs":{"items":{"type":"u64[]"}},"result":{"type":"u64[]"},
		"clauses":[{"patterns":{"items":{"tag":"cons","tail":"rest"}},
		"nodes":[],"return":{"var":"rest"}},
		{"patterns":{"items":{"tag":"empty"}},"nodes":[],
		"return":{"var":"items"}}]}})";
	string cards = R"(,{"id":"data","action":"core.constant",
		"settings":{"type":"u64[]"},"inputs":{"value":{
		"type":"u64[]","value":[5,7,9]}}})";
	for (size_t i = 0; i < 40; ++i) {
		string suffix = std::to_string(i);
		cards += R"(,{"id":"call)" + suffix +
			R"(","call":"suffix","inputs":{"items":{"node":"data",)"
			R"("output":"value"}}})";
		cards += R"(,{"id":"probe)" + suffix +
			R"(","action":"project.probe",
			"inputs":{"in":{"node":"call)" +
			suffix + R"(","output":"value"}}})";
	}
	ASSERT_EQ(SP_OK, run.compile(project(definitions, cards)))
	        << run.diag.text;
	ASSERT_EQ(SP_OK, run.run(1)) << run.diag.text;
	ASSERT_EQ(40u, samples.size());
	for (const auto &sample : samples) {
		ASSERT_EQ(2u, sp_get_count(sample.value));
		EXPECT_EQ(7u, sp_get_u64(sp_get_item(sample.value, 0)));
	}
}

TEST(ProjectRunner, ManyCallsRetainIndependentClassOutputs)
{
	ProjectRun run;
	const char *definitions = R"({"convert":{
		"inputs":{"text":{"type":"text"}},"result":{"type":"u64"},
		"clauses":[{"nodes":[{"id":"cast","action":"core.cast",
		"settings":{"type":"u64"},"inputs":{"value":{"var":"text"}}}],
		"return":{"node":"cast","output":"value"}}]}})";
	string cards = R"(,{"id":"data","action":"core.constant",
		"settings":{"type":"text"},"inputs":{"value":{
		"type":"text","value":"17"}}})";
	for (size_t i = 0; i < 40; ++i) {
		string suffix = std::to_string(i);
		cards += R"(,{"id":"call)" + suffix +
			R"(","call":"convert","inputs":{"text":{"node":"data",)"
			R"("output":"value"}}})";
		cards += R"(,{"id":"probe)" + suffix +
			R"(","action":"project.probe",
			"inputs":{"in":{"node":"call)" +
			suffix + R"(","output":"value"}}})";
	}
	ASSERT_EQ(SP_OK, run.compile(project(definitions, cards)))
	        << run.diag.text;
	ASSERT_EQ(SP_OK, run.run(1)) << run.diag.text;
	ASSERT_EQ(40u, samples.size());
	for (const auto &sample : samples)
		EXPECT_EQ(17u, sp_get_u64(sample.value));
}

} // namespace
