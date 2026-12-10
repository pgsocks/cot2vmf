#include "internal.h"
#include "memory.h"
#include "message.h"

#include <gtest/gtest.h>

#include <cstring>
#include <vector>

namespace em = anduril::entitymanager::v1;

namespace
{

class LatticeIterator : public ::testing::Test
{
protected:
	void SetUp() override
	{
		ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diag));
		ASSERT_EQ(SP_OK, sp_registry_register_v5(&registry,
			lattice_message_register, &diag)) << diag.text;
		for (size_t i = 0; i < registry.count; ++i) {
			const sp_action *action = registry.actions[i];
			if (!strcmp(action->name, "lattice.each-item"))
				each = sp_registry_producer(&registry, action);
		}
		ASSERT_NE(nullptr, each);
		std::vector<sp_memory_class_layout> layout = {
			{0, 0, sp_backing_allocation_size(), 1},
			{0, 1, sp_backed_object_allocation_size(
				lattice_message_size()), 1}
		};
		size_t count = 0;
		const auto *classes = sp_registry_allocation_classes(
			&registry, &each->action, &count);
		for (size_t i = 0; i < count; ++i)
			layout.push_back({1, i, classes[i].size,
				classes[i].persistent_count +
				classes[i].per_event_count});
		pool = sp_memory_pool_create_classes(1024, 2, layout.data(),
			layout.size());
		ASSERT_NE(nullptr, pool);
		old_pool = sp_memory_use(pool);
		source = sp_memory_account_at(pool, 0, SIZE_MAX);
		iterator = sp_memory_account_at(pool, 1, SIZE_MAX);
		sp_memory_account_require_classes(source);
		sp_memory_account_require_classes(iterator);
		sp_memory_account_bind_backing_leases(source,
			registry.backing_leases, registry.backing_lease_count);
		old_account = sp_memory_use_account(iterator);
		const char settings[] =
			R"({"path":"entity.schedules.schedules"})";
		ASSERT_EQ(SP_OK, each->action.prepare(&state,
			{settings, sizeof(settings) - 1}, nullptr, 0, &diag))
			<< diag.text;
		const char nested[] =
			R"({"scope":"entity.schedules.schedules",)"
			R"("path":"windows"})";
		ASSERT_EQ(SP_OK, lattice_resolve_path(
			{nested, sizeof(nested) - 1}, true, nullptr, &windows,
			&diag)) << diag.text;
	}

	void TearDown() override
	{
		if (state)
			each->action.destroy(state);
		sp_value_release(retained);
		sp_value_release(root);
		sp_backing_release(owner);
		if (pool) {
			EXPECT_EQ(0u, sp_memory_live_allocations(pool));
			sp_memory_use_account(old_account);
			sp_memory_use(old_pool);
			sp_memory_pool_release(pool);
		}
		sp_registry_destroy(&registry);
	}

	void set_schedules(int count)
	{
		auto *event = new em::EntityEvent;
		auto *schedules = event->mutable_entity()->mutable_schedules();
		for (int i = 0; i < count; ++i) {
			auto *schedule = schedules->add_schedules();
			for (int j = 0; j < i % 3; ++j)
				schedule->add_windows();
		}
		sp_memory_use_account(source);
		root = lattice_message_root(event, &owner, &diag);
		sp_memory_use_account(iterator);
		ASSERT_NE(nullptr, root) << diag.text;
	}

	sp_status poll(bool first, bool room, bool retain = false)
	{
		struct queue {
			LatticeIterator *test;
			bool room;
			bool retain;
			size_t permits;
		} pending = {this, room, retain, 0};
		sp_event_writer writer = {&pending,
			[](void *user, sp_event_permit *permit) {
				auto *q = static_cast<queue *>(user);
				EXPECT_EQ(0u, q->permits++);
				*permit = {1, 1};
				return q->room;
			},
			[](void *user, sp_event_permit,
			   const sp_value *const *out, size_t count) {
				auto *q = static_cast<queue *>(user);
				auto *test = q->test;
				if (!q->room || count != 1)
					return SP_ERROR;
				EXPECT_EQ(test->owner,
					sp_unsafe_get_backing_handle(out[0],
						"lattice.message"));
				const sp_value *item = out[0];
				if (q->retain)
					test->retained =
						sp_internal_value_retain(item);
				int size = 0;
				sp_status result = lattice_collection_size(
					out[0], &test->windows, &size,
					&test->diag);
				EXPECT_EQ(test->seen % 3, size);
				++test->seen;
				return result;
			}};
		return each->poll(state, 1, first, &root, 1, &writer, &diag);
	}

	sp_registry registry = {};
	sp_diagnostic diag = {};
	const sp_producer *each = nullptr;
	sp_memory_pool *pool = nullptr, *old_pool = nullptr;
	sp_memory_account *source = nullptr, *iterator = nullptr;
	sp_memory_account *old_account = nullptr;
	void *state = nullptr;
	const sp_value *root = nullptr, *retained = nullptr;
	sp_backing *owner = nullptr;
	lattice_path windows = {};
	int seen = 0;
};

TEST_F(LatticeIterator, ResumesAtTheSameItemAfterQueueBackpressure)
{
	const size_t reserved = sp_memory_pool_reserved(pool);
	for (int length : {0, 3, 2048}) {
		set_schedules(length);
		seen = 0;
		ASSERT_EQ(length ? SP_IDLE : SP_END, poll(true, false));
		for (int i = 0; i < length; ++i) {
			ASSERT_EQ(SP_IDLE, poll(false, false));
			ASSERT_EQ(i, seen);
			ASSERT_EQ(i + 1 == length ? SP_END : SP_OK,
				poll(false, true)) << diag.text;
			ASSERT_EQ(i + 1, seen);
		}
		EXPECT_EQ(reserved, sp_memory_pool_reserved(pool));
		sp_value_release(root);
		root = nullptr;
		sp_backing_release(owner);
		owner = nullptr;
	}
}

TEST_F(LatticeIterator, RetainedNestedItemOutlivesCancelledIterator)
{
	set_schedules(3);
	ASSERT_EQ(SP_OK, poll(true, true));
	ASSERT_EQ(SP_OK, poll(false, true, true));
	ASSERT_NE(nullptr, retained);
	each->action.destroy(state);
	state = nullptr;
	sp_value_release(root);
	root = nullptr;
	sp_backing_release(owner);
	owner = nullptr;
	int size = 0;
	ASSERT_EQ(SP_OK, lattice_collection_size(retained, &windows, &size,
		&diag)) << diag.text;
	EXPECT_EQ(1, size);
}

} // namespace
