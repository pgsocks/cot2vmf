#include "event_frame.h"
#include "internal.h"
#include "plugins/lattice_events/lattice_plugin.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace
{

struct registry_fixture {
	sp_registry registry{};
	sp_diagnostic diag{};

	~registry_fixture() { sp_registry_destroy(&registry); }
};

struct scoped_env {
	const char *name;
	std::optional<std::string> original;

	explicit scoped_env(const char *name) : name(name)
	{
		if (const char *value = getenv(name))
			original = value;
	}

	~scoped_env()
	{
		if (original)
			setenv(name, original->c_str(), 1);
		else
			unsetenv(name);
	}
};

std::string flow(const char *settings, bool add_limit = true)
{
	std::string configured = settings;
	if (add_limit)
		configured.insert(1, configured.size() > 2 ?
			"\"max_message_bytes\":65536," :
			"\"max_message_bytes\":65536");
	return std::string(R"({"format":"stream-pipeline/1","nodes":[)") +
	       R"({"id":"lattice","action":"lattice.entity.stream",)"
	       R"("settings":)" +
	       configured + "}]}";
}

TEST(LatticeEvents, CatalogRegistersNativeSourceAndAccessorsOnExplicitLoad)
{
	registry_fixture fixture;
	ASSERT_EQ(SP_OK, sp_registry_init(&fixture.registry, false,
		&fixture.diag));
	size_t count = fixture.registry.count;
	const std::string text = flow("{}");
	sp_graph *graph = nullptr;
	EXPECT_EQ(SP_ERROR, sp_compile(&fixture.registry, text.data(),
		text.size(), &graph, &fixture.diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&fixture.registry,
		LATTICE_EVENTS_MODULE, &fixture.diag)) << fixture.diag.text;
	std::set<std::string> cards;
	const sp_action *source = nullptr;
	for (size_t i = count; i < fixture.registry.count; ++i) {
		const sp_action *action = fixture.registry.actions[i];
		cards.insert(action->name);
		if (action->flags & SP_SOURCE) {
			ASSERT_EQ(nullptr, source);
			source = action;
			continue;
		}
		if (!strcmp(action->name, "lattice.enum.matches")) {
			ASSERT_EQ(1u, action->input_count);
			EXPECT_STREQ("value", action->inputs[0].name);
			EXPECT_STREQ("i64", action->inputs[0].type);
			ASSERT_EQ(1u, action->output_count);
			EXPECT_STREQ("matches", action->outputs[0].name);
			EXPECT_STREQ("bool", action->outputs[0].type);
			continue;
		}
		ASSERT_GE(action->input_count, 1u);
		EXPECT_STREQ("message", action->inputs[0].name);
		EXPECT_STREQ("lattice.message", action->inputs[0].type);
	}
	const std::set<std::string> expected = {
		"lattice.entity.stream", "lattice.get.bool", "lattice.get.i64",
		"lattice.get.u64", "lattice.get.enum", "lattice.get.f64",
		"lattice.get.text", "lattice.get.bytes", "lattice.get.message",
		"lattice.enum.matches", "lattice.each-item",
		"lattice.each-item-with-context",
	};
	EXPECT_EQ(expected, cards);
	ASSERT_NE(nullptr, source);
	const sp_action &card = *source;
	EXPECT_STREQ("lattice.entity.stream", card.name);
	EXPECT_EQ(SP_SOURCE, card.flags);
	EXPECT_EQ(0u, card.input_count);
	ASSERT_EQ(1u, card.output_count);
	EXPECT_STREQ("message", card.outputs[0].name);
	EXPECT_STREQ("lattice.message", card.outputs[0].type);
	const sp_type_descriptor *type = sp_registry_find_type(
		&fixture.registry, "lattice.message");
	ASSERT_NE(nullptr, type);
	EXPECT_EQ(SP_LITERAL_NONE, type->literal_form);
	ASSERT_EQ(2u, card.setting_count);
	EXPECT_STREQ("snapshot", card.settings[0].name);
	EXPECT_STREQ("bool", card.settings[0].type);
	EXPECT_FALSE(card.settings[0].required);
	EXPECT_STREQ("max_message_bytes", card.settings[1].name);
	EXPECT_STREQ("u64", card.settings[1].type);
	EXPECT_TRUE(card.settings[1].required);
	ASSERT_EQ(SP_OK, sp_compile(&fixture.registry, text.data(), text.size(),
		&graph, &fixture.diag)) << fixture.diag.text;
	sp_graph_destroy(graph);
}

TEST(LatticeEvents, SubcardOutputsDeriveComponentSubscriptions)
{
	registry_fixture fixture;
	ASSERT_EQ(SP_OK, sp_registry_init(&fixture.registry, true,
		&fixture.diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&fixture.registry,
		LATTICE_EVENTS_MODULE, &fixture.diag)) << fixture.diag.text;
	const sp_action *text_accessor = nullptr;
	for (size_t i = 0; i < fixture.registry.count; ++i)
		if (!strcmp(fixture.registry.actions[i]->name, "lattice.get.text"))
			text_accessor = fixture.registry.actions[i];
	ASSERT_NE(nullptr, text_accessor);
	const char settings[] = R"({"path":"entity.aliases.name"})";
	char component[64] = {};
	bool all_components = false;
	ASSERT_EQ(SP_OK, fixture.registry.lattice->subcard_subscription(
		text_accessor, {settings, sizeof(settings) - 1}, component,
		sizeof(component), &all_components, &fixture.diag));
	EXPECT_STREQ("aliases", component);
	EXPECT_FALSE(all_components);
	const std::string text = R"LATTICE(
{
	"format": "stream-pipeline/3",
	"entry": {
		"name": "main",
		"nodes": [
			{
				"id": "lattice",
				"action": "lattice.entity.stream",
				"settings": {
					"snapshot": true,
					"max_message_bytes": 65536
				},
				"subcards": [
					{
						"id": "name",
						"action": "lattice.get.text",
						"settings": {"path": "entity.aliases.name"}
					},
					{
						"id": "latitude",
						"action": "lattice.get.f64",
						"settings": {
							"path": "entity.location.position.latitude_degrees"
						}
					}
				]
			},
			{
				"id": "fallback",
				"action": "optional.default",
				"inputs": {
					"value": {"node": "lattice", "output": "name"},
					"fallback": {"type": "text", "value": "unknown"}
				}
			}
		]
	},
	"records": {},
	"pipelines": {}
}
)LATTICE";
	sp_graph *graph = nullptr;
	ASSERT_EQ(SP_OK, sp_compile(&fixture.registry, text.data(), text.size(),
		&graph, &fixture.diag)) << fixture.diag.text;
	sp_graph_destroy(graph);

	std::string conflicting = text;
	const std::string before = R"("snapshot": true,)";
	const std::string after =
		R"("snapshot": true, "components": ["aliases"],)";
	ASSERT_NE(std::string::npos, conflicting.find(before));
	conflicting.replace(conflicting.find(before), before.size(), after);
	graph = nullptr;
	EXPECT_EQ(SP_ERROR, sp_compile(&fixture.registry, conflicting.data(),
		conflicting.size(), &graph, &fixture.diag));
	EXPECT_NE(nullptr, strstr(fixture.diag.text, "unknown"));
	sp_graph_destroy(graph);
}

TEST(LatticeEvents, RejectedSavedFlowsIdentifyReplacementCardsAndOutput)
{
	registry_fixture fixture;
	ASSERT_EQ(SP_OK, sp_registry_init(&fixture.registry, true,
		&fixture.diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&fixture.registry,
		LATTICE_EVENTS_MODULE, &fixture.diag));
	std::string prefix = flow("{}");
	prefix.resize(prefix.size() - 2);
	for (const char *name : {"lattice.field.info", "lattice.field.path",
			"lattice.get.message"}) {
		std::string node = R"(,{"id":"read","action":")";
		node += name;
		node += R"(","inputs":{"message":{"node":"lattice",)";
		node += R"("output":"event"}},"settings":{"path":"entity"}}]})";
		std::string text = prefix + node;
		sp_graph *graph = nullptr;
		EXPECT_EQ(SP_ERROR, sp_compile(&fixture.registry, text.data(),
			text.size(), &graph, &fixture.diag)) << name;
		EXPECT_NE(nullptr, strstr(fixture.diag.text, "message"))
			<< fixture.diag.text;
		EXPECT_NE(nullptr, strstr(fixture.diag.text, "lattice.get"))
			<< fixture.diag.text;
		sp_graph_destroy(graph);
	}
}

TEST(LatticeEvents, ValidatesSettingsBeforeCheckingCredentialsAtOpen)
{
	registry_fixture fixture;
	ASSERT_EQ(SP_OK, sp_registry_init(&fixture.registry, true,
		&fixture.diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&fixture.registry,
		LATTICE_EVENTS_MODULE, &fixture.diag)) << fixture.diag.text;
	scoped_env endpoint("LATTICE_ENDPOINT");
	scoped_env environment_token("ENVIRONMENT_TOKEN");
	scoped_env sandboxes_token("SANDBOXES_TOKEN");
	ASSERT_EQ(0, unsetenv(endpoint.name));
	ASSERT_EQ(0, unsetenv(environment_token.name));
	ASSERT_EQ(0, unsetenv(sandboxes_token.name));

	sp_graph *graph = nullptr;
	std::string text = flow(R"({"snapshot":"true"})");
	EXPECT_EQ(SP_ERROR, sp_compile(&fixture.registry, text.data(),
		text.size(), &graph, &fixture.diag));
	EXPECT_NE(nullptr, strstr(fixture.diag.text, "snapshot"));

	text = flow(R"({"snapshot":true})");
	auto expect_open_error = [&](const char *name) {
		ASSERT_EQ(SP_OK, sp_compile(&fixture.registry, text.data(),
			text.size(), &graph, &fixture.diag))
			<< fixture.diag.text;
		std::unique_ptr<sp_graph, decltype(&sp_graph_destroy)> owned(
			graph, sp_graph_destroy);
		EXPECT_EQ(SP_ERROR, sp_graph_open(graph, &fixture.diag));
		EXPECT_NE(nullptr, strstr(fixture.diag.text, name));
		EXPECT_EQ(nullptr, strstr(fixture.diag.text, "fixture-secret"));
	};
	ASSERT_NO_FATAL_FAILURE(expect_open_error(endpoint.name));
	ASSERT_EQ(0, setenv(endpoint.name, "https://fixture-secret", 1));
	ASSERT_NO_FATAL_FAILURE(expect_open_error(endpoint.name));
	ASSERT_EQ(0, setenv(endpoint.name, "simulated.example", 1));
	ASSERT_NO_FATAL_FAILURE(expect_open_error(environment_token.name));
	ASSERT_EQ(0, setenv(environment_token.name, "fixture-secret", 1));
	ASSERT_EQ(0, setenv(sandboxes_token.name, "Bearer fixture-secret", 1));
	ASSERT_NO_FATAL_FAILURE(expect_open_error(sandboxes_token.name));

	auto expect_invalid_settings = [&](const char *settings) {
		std::string invalid = flow(settings);
		sp_graph *invalid_graph = nullptr;
		EXPECT_EQ(SP_ERROR, sp_compile(&fixture.registry, invalid.data(),
			invalid.size(), &invalid_graph, &fixture.diag));
		sp_graph_destroy(invalid_graph);
	};
	expect_invalid_settings(R"({"components":"location"})");
	expect_invalid_settings(R"({"components":["Location"]})");
	expect_invalid_settings(
		R"({"components":["location"],"include_all_components":true})");
	expect_invalid_settings(R"({"include_all_components":"true"})");
	for (const char *setting : {"{}", R"({"max_message_bytes":0})",
		R"({"max_message_bytes":2147483648})"}) {
		std::string invalid = flow(setting, false);
		sp_graph *invalid_graph = nullptr;
		EXPECT_EQ(SP_ERROR, sp_compile(&fixture.registry,
		                               invalid.data(), invalid.size(),
		                               &invalid_graph, &fixture.diag));
		sp_graph_destroy(invalid_graph);
	}
	std::string large = flow(R"({"max_message_bytes":8388609})", false);
	sp_graph *large_graph = nullptr;
	ASSERT_EQ(SP_OK, sp_compile(&fixture.registry, large.data(),
	                            large.size(), &large_graph, &fixture.diag))
	        << fixture.diag.text;
	sp_graph_destroy(large_graph);

}

class LatticeFrame : public ::testing::Test {
protected:
	int sockets[2] = {-1, -1};
	char body[LATTICE_FRAME_READ_MAX_BYTES + 1] = {};
	lattice_frame_reader frame = {
		body, sizeof(body), {}, 0, 0, 0, false, sizeof(body)};
	sp_diagnostic diag{};

	void SetUp() override
	{
		ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
	}

	void TearDown() override
	{
		for (int fd : sockets)
			if (fd >= 0)
				close(fd);
	}

	void send_bytes(const void *bytes, size_t size)
	{
		ASSERT_EQ(static_cast<ssize_t>(size),
			send(sockets[1], bytes, size,
				MSG_NOSIGNAL | MSG_DONTWAIT));
	}

	void send_header(uint8_t kind, uint32_t size)
	{
		uint8_t header[LATTICE_FRAME_HEADER_SIZE] = {kind};
		size = htonl(size);
		memcpy(header + 1, &size, sizeof(size));
		send_bytes(header, sizeof(header));
	}

	sp_status poll()
	{
		return lattice_frame_read(sockets[0], &frame, &diag);
	}
};

TEST_F(LatticeFrame, KeepsPartialHeaderAndBodyAndReadsOneFrameAtATime)
{
	EXPECT_EQ(SP_IDLE, poll());
	const uint8_t partial[] = {LATTICE_PROTO_EVENT_FRAME, 0, 0};
	const uint8_t remaining[] = {0, 2, '{'};
	send_bytes(partial, sizeof(partial));
	EXPECT_EQ(SP_IDLE, poll());
	send_bytes(remaining, sizeof(remaining));
	EXPECT_EQ(SP_IDLE, poll());
	send_bytes("}", 1);
	send_header(LATTICE_END_FRAME, 0);
	ASSERT_EQ(SP_OK, poll());
	EXPECT_EQ("{}", std::string(frame.body, frame.size));
	lattice_frame_clear(&frame);
	EXPECT_EQ(body, frame.body);
	ASSERT_EQ(SP_OK, poll());
	EXPECT_EQ(LATTICE_END_FRAME, frame.header[0]);
	EXPECT_EQ(0u, frame.size);
}

TEST_F(LatticeFrame, RejectsAnOversizedEventBeforeReadingItsBody)
{
	frame.max_event_bytes = 8;
	send_header(LATTICE_PROTO_EVENT_FRAME, 9);
	send_bytes("x", 1);
	EXPECT_EQ(SP_ERROR, poll());
	EXPECT_NE(nullptr, strstr(diag.text, "max_message_bytes"));
	EXPECT_EQ(0u, frame.body_used);
	char unread = {};
	ASSERT_EQ(1, recv(sockets[0], &unread, 1, MSG_DONTWAIT));
	EXPECT_EQ('x', unread);
}

TEST_F(LatticeFrame, AcceptsConfiguredEventAboveEightMiB)
{
	frame.body = nullptr;
	frame.body_capacity = 0;
	frame.grow_body = true;
	frame.max_event_bytes = 8u * 1024u * 1024u + 1u;
	send_header(LATTICE_PROTO_EVENT_FRAME, frame.max_event_bytes);
	EXPECT_EQ(SP_IDLE, poll());
	ASSERT_NE(nullptr, frame.body);
	EXPECT_EQ(frame.max_event_bytes, frame.body_capacity);
	free(frame.body);
	frame.body = nullptr;
}

TEST_F(LatticeFrame, LimitsEachPollToOneBodyChunk)
{
	const std::string message(sizeof(body), 'x');
	send_header(LATTICE_PROTO_EVENT_FRAME, message.size());
	send_bytes(message.data(), message.size());
	ASSERT_EQ(SP_IDLE, poll());
	EXPECT_GT(frame.body_used, 0u);
	EXPECT_LE(frame.body_used, LATTICE_FRAME_READ_MAX_BYTES);
}

TEST_F(LatticeFrame, ReportsAnUnexpectedCloseDuringAFrame)
{
	send_header(LATTICE_PROTO_EVENT_FRAME, 2);
	send_bytes("{", 1);
	ASSERT_EQ(0, shutdown(sockets[1], SHUT_WR));
	EXPECT_EQ(SP_IDLE, poll());
	EXPECT_EQ(SP_ERROR, poll());
	EXPECT_NE(nullptr, strstr(diag.text, "closed"));
}

}
