#include "internal.h"
#include "memory.h"
#include "message.h"

#include <google/protobuf/unknown_field_set.h>
#include <gtest/gtest.h>

#include <cstring>
#include <limits>
#include <memory>
#include <string>

namespace em = anduril::entitymanager::v1;

namespace
{

struct release_value {
	void operator()(const sp_value *value) const
	{
		sp_value_release(value);
	}
};
using value_ptr = std::unique_ptr<const sp_value, release_value>;

class LatticeViews : public ::testing::Test
{
protected:
	sp_registry registry = {};
	sp_diagnostic diag = {};
	sp_memory_pool *pool = nullptr;
	sp_memory_pool *previous_pool = nullptr;
	sp_memory_account *account = nullptr;
	sp_memory_account *previous_account = nullptr;
	sp_memory_account *previous_callback = nullptr;
	sp_backing *owner = nullptr;
	value_ptr root;

	void SetUp() override
	{
		ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diag));
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
			lattice_message_register, &diag)) << diag.text;
		const sp_memory_class_layout classes[] = {
			{0, 0, sizeof(lattice_path), 2},
			{0, 1, sp_backed_object_allocation_size(
				lattice_message_size()), 12}
		};
		pool = sp_memory_pool_create_classes(32768, 1, classes, 2, 512);
		ASSERT_NE(nullptr, pool);
		previous_pool = sp_memory_use(pool);
		account = sp_memory_account_at(pool, 0, 32768);
		previous_account = sp_memory_use_account(account);
		previous_callback = sp_memory_buffer_callback(account);
		sp_memory_account_bind_backing_leases(account,
			registry.backing_leases, registry.backing_lease_count);
	}

	void TearDown() override
	{
		root.reset();
		sp_backing_release(owner);
		EXPECT_EQ(0u, sp_memory_live_allocations(pool));
		sp_memory_buffer_callback(previous_callback);
		sp_memory_use_account(previous_account);
		sp_memory_use(previous_pool);
		sp_memory_pool_release(pool);
		sp_registry_destroy(&registry);
	}

	void publish(em::EntityEvent *event)
	{
		root.reset(lattice_message_root(event, &owner, &diag));
		ASSERT_NE(nullptr, root) << diag.text;
	}

	value_ptr get(const char *kind, const char *path, const sp_value *input,
		const char *scope = nullptr, sp_status expected = SP_OK)
	{
		std::string name = std::string("lattice.get.") + kind;
		const sp_action *action = nullptr;
		for (size_t i = 0; i < registry.count; ++i)
			if (registry.actions[i]->name == name)
				action = registry.actions[i];
		EXPECT_NE(action, nullptr);
		if (!action)
			return {};
		std::string config = std::string("{\"path\":\"") + path + "\"";
		if (scope)
			config += std::string(",\"scope\":\"") + scope + "\"";
		config += "}";
		void *state = nullptr;
		diag = {};
		sp_status status = action->prepare(&state,
			{config.data(), config.size()}, nullptr, 0, &diag);
		value_ptr result;
		auto capture = [](void *context, size_t port,
			const sp_value *value) {
			EXPECT_EQ(0u, port);
			static_cast<value_ptr *>(context)->reset(
				sp_internal_value_retain(value));
			return SP_OK;
		};
		if (status == SP_OK)
			status = action->invoke(state, 1, &input, 1, capture,
				&result, &diag);
		EXPECT_EQ(expected, status) << diag.text;
		action->destroy(state);
		return result;
	}

	bool matches(const char *path, const char *symbol, int64_t value,
		const char *scope = nullptr, sp_status expected = SP_OK)
	{
		const sp_action *action = nullptr;
		for (size_t i = 0; i < registry.count; ++i)
			if (!strcmp(registry.actions[i]->name, "lattice.enum.matches"))
				action = registry.actions[i];
		EXPECT_NE(action, nullptr);
		if (!action)
			return false;
		std::string config = std::string("{\"path\":\"") + path +
			"\",\"symbol\":\"" + symbol + "\"";
		if (scope)
			config += std::string(",\"scope\":\"") + scope + "\"";
		config += "}";
		void *state = nullptr;
		diag = {};
		sp_status status = action->prepare(&state,
			{config.data(), config.size()}, nullptr, 0, &diag);
		value_ptr result;
		const sp_value *input = sp_make_i64(value);
		auto capture = [](void *context, size_t port,
			const sp_value *output) {
			EXPECT_EQ(0u, port);
			static_cast<value_ptr *>(context)->reset(
				sp_internal_value_retain(output));
			return SP_OK;
		};
		if (status == SP_OK)
			status = action->invoke(state, 1, &input, 1, capture, &result,
				&diag);
		sp_value_release(input);
		EXPECT_EQ(expected, status) << diag.text;
		action->destroy(state);
		return result && sp_get_bool(result.get());
	}
};

TEST(LatticeCompilation, LegacyByteLimitsAndDescriptorPaths)
{
	sp_registry registry = {};
	sp_diagnostic diag = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&registry, LATTICE_EVENTS_MODULE,
		&diag)) << diag.text;
	auto validate = [&](const char *settings, sp_status expected,
		const char *diagnostic) {
		std::string flow =
			R"({"format":"stream-pipeline/1","nodes":[)"
			R"({"id":"update","action":"lattice.entity.stream",)"
			R"("settings":{"max_message_bytes":4096}},)"
			R"({"id":"name","action":"lattice.get.text",)"
			R"("settings":)";
		flow += settings;
		flow += R"(,"inputs":{"message":{"node":"update",)"
			R"("output":"message"}}}]})";
		sp_graph *graph = nullptr;
		EXPECT_EQ(expected, sp_compile(&registry, flow.data(),
			flow.size(), &graph, &diag)) << diag.text;
		if (diagnostic)
			EXPECT_NE(nullptr, std::strstr(diag.text, diagnostic))
				<< diag.text;
		sp_graph_destroy(graph);
	};
	validate(R"({"path":"entity.description","max_bytes":0})", SP_OK,
		nullptr);
	validate(R"({"path":"entity.description"})", SP_ERROR, "max_bytes");
	validate(R"({"path":"entity.unknown","max_bytes":4})", SP_ERROR,
		"unknown");
	validate(R"({"path":"entity.aliases.alternate_ids.id","max_bytes":4})",
		SP_ERROR, "Each Item");
	sp_registry_destroy(&registry);
}

TEST_F(LatticeViews, DistinguishesAbsentFromImplicitDefaults)
{
	auto *event = new em::EntityEvent;
	auto *entity = event->mutable_entity();
	entity->mutable_geo_shape()->mutable_line();
	auto *rings = entity->mutable_visual_details()->mutable_range_rings();
	rings->mutable_min_distance_m()->set_value(0);
	rings->set_ring_count(UINT32_MAX);
	entity->mutable_created_time()->set_seconds(-2);
	entity->GetReflection()->MutableUnknownFields(entity)->AddVarint(
		999, 1);
	publish(event);
	auto text = get("text", "entity.description", root.get());
	ASSERT_NE(nullptr, text);
	EXPECT_NE(nullptr, sp_get_span(text.get()).data);
	EXPECT_EQ(0u, sp_get_span(text.get()).size);
	auto live = get("bool", "entity.is_live", root.get());
	ASSERT_NE(nullptr, live);
	EXPECT_FALSE(sp_get_bool(live.get()));
	auto type = get("enum", "event_type", root.get());
	ASSERT_NE(nullptr, type);
	EXPECT_EQ(0, sp_get_i64(type.get()));
	auto seconds = get("i64", "entity.created_time.seconds", root.get());
	ASSERT_NE(nullptr, seconds);
	EXPECT_EQ(-2, sp_get_i64(seconds.get()));
	const char *scope = "entity.visual_details.range_rings";
	auto view = get("message", scope, root.get());
	ASSERT_NE(nullptr, view);
	auto count = get("u64", "ring_count", view.get(), scope);
	ASSERT_NE(nullptr, count);
	EXPECT_EQ(UINT32_MAX, sp_get_u64(count.get()));
	auto zero = get("f64", "min_distance_m.value", view.get(), scope);
	ASSERT_NE(nullptr, zero);
	EXPECT_EQ(0.0, sp_get_f64(zero.get()));
	EXPECT_FALSE(get("f64", "max_distance_m.value", view.get(), scope));
	EXPECT_FALSE(get("i64", "time.seconds", root.get()));
	EXPECT_FALSE(get("bool", "entity.geo_shape.polygon.is_rectangle",
		root.get()));
	EXPECT_FALSE(get("message", "entity.aliases", root.get()));
	EXPECT_FALSE(get("text", "description", nullptr, "entity"));
}

TEST_F(LatticeViews, MatchesEnumSymbolsUsingTheProtobufDescriptor)
{
	publish(new em::EntityEvent);
	EXPECT_TRUE(matches("event_type", "EVENT_TYPE_DELETED",
		static_cast<int64_t>(em::EVENT_TYPE_DELETED)));
	EXPECT_FALSE(matches("event_type", "EVENT_TYPE_DELETED",
		static_cast<int64_t>(em::EVENT_TYPE_UPDATE)));
	EXPECT_TRUE(matches("type", "ALT_ID_TYPE_SERIAL_NUMBER",
		static_cast<int64_t>(em::ALT_ID_TYPE_SERIAL_NUMBER),
		"entity.aliases.alternate_ids"));
	EXPECT_FALSE(matches("event_type", "EVENT_TYPE_MISSING", 0,
		nullptr, SP_ERROR));
	EXPECT_NE(nullptr, std::strstr(diag.text, "unknown Lattice enum symbol"))
		<< diag.text;
}

TEST_F(LatticeViews, ResolvesPathsAndRejectsIncompatibleFields)
{
	publish(new em::EntityEvent);
	auto reject = [&](const char *kind, const char *path,
		const char *reason) {
		EXPECT_FALSE(get(kind, path, root.get(), nullptr, SP_ERROR));
		EXPECT_NE(nullptr, std::strstr(diag.text, reason)) << diag.text;
	};
	reject("text", "entity.missing", "unknown");
	reject("text", "entity.is_live", "expected text");
	reject("i64", "event_type", "expected i64");
	reject("enum", "time.seconds", "expected enum");
	reject("bytes", "entity.description", "expected octets");
	reject("text", "entity.aliases.alternate_ids.id", "Each Item");
	reject("message", "entity.aliases.alternate_ids", "Each Item");
	reject("text", "entity.description.name", "scalar");
}

TEST_F(LatticeViews, BuffersTheCompleteFieldOrFailsWithoutPublishing)
{
	const std::string description(504, 'a');
	auto *event = new em::EntityEvent;
	event->mutable_entity()->set_description(description);
	event->mutable_entity()->set_entity_id("remainder");
	publish(event);
	sp_memory_account_allow_buffer(account, 1);
	auto large = get("text", "entity.description", root.get());
	ASSERT_NE(nullptr, large);
	EXPECT_TRUE(sp_value_is_buffered(large.get()));
	const auto bytes = sp_get_span(large.get());
	ASSERT_EQ(description.size(), bytes.size);
	EXPECT_EQ(0, std::memcmp(bytes.data, description.data(), bytes.size));
	EXPECT_FALSE(get("text", "entity.entity_id", root.get(), nullptr,
		SP_ERROR));
	EXPECT_NE(nullptr, std::strstr(diag.text, "buffer")) << diag.text;
	large.reset();
	auto next = get("text", "entity.entity_id", root.get());
	ASSERT_NE(nullptr, next);
	EXPECT_EQ(9u, sp_get_span(next.get()).size);
}

TEST_F(LatticeViews, SubmessageAndScalarItemsShareTheDecodedUpdate)
{
	auto *event = new em::EntityEvent;
	auto *entity = event->mutable_entity();
	auto *battery = &(*entity->mutable_power_state()->
		mutable_source_id_to_state())["battery"];
	battery->add_messages("charged");
	publish(event);
	const char *entries = "entity.power_state.source_id_to_state";
	const char *nested = "entity.power_state.source_id_to_state."
		"value.messages";
	std::string config = std::string("{\"path\":\"") + entries + "\"}";
	lattice_path path;
	ASSERT_EQ(SP_OK, lattice_resolve_path({config.data(), config.size()},
		true, nullptr, &path, &diag)) << diag.text;
	int count = 0;
	ASSERT_EQ(SP_OK, lattice_collection_size(root.get(), &path, &count,
		&diag));
	ASSERT_EQ(1, count);
	value_ptr entry(lattice_item_view(root.get(), &path, 0, 1, &diag));
	ASSERT_NE(nullptr, entry);
	root.reset();
	auto key = get("text", "key", entry.get(), entries);
	ASSERT_NE(nullptr, key);
	EXPECT_STREQ("battery", reinterpret_cast<const char *>(
		sp_get_span(key.get()).data));
	auto value = get("message", "value", entry.get(), entries);
	ASSERT_NE(nullptr, value);
	EXPECT_EQ(owner, sp_unsafe_get_backing_handle(value.get(),
		"lattice.message"));
	config = std::string("{\"scope\":\"") + entries +
		".value\",\"path\":\"messages\"}";
	ASSERT_EQ(SP_OK, lattice_resolve_path({config.data(), config.size()},
		true, nullptr, &path, &diag));
	ASSERT_EQ(SP_OK, lattice_collection_size(value.get(), &path, &count,
		&diag));
	ASSERT_EQ(1, count);
	value_ptr item(lattice_item_view(value.get(), &path, 0, 1, &diag));
	ASSERT_NE(nullptr, item);
	entry.reset();
	value.reset();
	EXPECT_FALSE(sp_backing_is_unique(owner));
	auto text = get("text", ".", item.get(), nested);
	ASSERT_NE(nullptr, text);
	EXPECT_STREQ("charged", reinterpret_cast<const char *>(
		sp_get_span(text.get()).data));
	item.reset();
	EXPECT_TRUE(sp_backing_is_unique(owner));
}

TEST_F(LatticeViews, ReportsNonfiniteValuesAsPipelineErrors)
{
	auto *event = new em::EntityEvent;
	event->mutable_entity()->mutable_location()->mutable_position()->
		set_latitude_degrees(std::numeric_limits<double>::infinity());
	publish(event);
	EXPECT_FALSE(get("f64", "entity.location.position.latitude_degrees",
		root.get(), nullptr, SP_ERROR));
	EXPECT_NE(nullptr, std::strstr(diag.text, "finite f64"));
}

}
