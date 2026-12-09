#include "field_event.h"

#include <google/protobuf/message.h>
#include <google/protobuf/unknown_field_set.h>
#include <gtest/gtest.h>

#include <cstring>
#include <limits>
#include <string>

namespace em = anduril::entitymanager::v1;

namespace
{

TEST(LatticeFields, SharesBackingAndSplitsLargeFieldsWithoutLosingData)
{
	std::string input(LATTICE_FIELD_PART_BYTES * 2u + 1u, 'A');
	auto *message = new em::EntityEvent;
	message->set_event_type(em::EVENT_TYPE_UPDATE);
	message->mutable_time()->set_seconds(10);
	message->mutable_entity()->set_entity_id("entity-1");
	message->mutable_entity()->mutable_aliases()->set_name(input);
	auto *line =
	        message->mutable_entity()->mutable_geo_shape()->mutable_line();
	line->add_positions()->set_latitude_degrees(12.5);
	line->add_positions()->set_latitude_degrees(24.5);
	sp_diagnostic diag = {};
	lattice_field_walk *walk =
	        lattice_field_walk_create(message, false, &diag);
	ASSERT_NE(nullptr, walk) << diag.text;
	std::string reconstructed;
	uint64_t root_id = 0;
	unsigned parts = 0;
	unsigned repeated = 0;
	sp_value *retained = nullptr;
	for (unsigned poll = 0; poll < 10000; ++poll) {
		sp_value *value = nullptr;
		sp_status status = lattice_field_walk_next(walk, &value, &diag);
		if (status == SP_IDLE)
			continue;
		if (status == SP_END)
			break;
		ASSERT_EQ(SP_OK, status) << diag.text;
		ASSERT_NE(nullptr, value);
		const auto *item = static_cast<const lattice_field_value *>(
			sp_get_object(value, "lattice.field_event"));
		ASSERT_NE(nullptr, item);
		ASSERT_EQ(message,
			sp_unsafe_get_backing(value, "lattice.field_event"));
		if (!root_id)
			root_id = item->root_id;
		EXPECT_EQ(root_id, item->root_id);
		if (item->kind == LATTICE_MESSAGE_BEGIN &&
			item->repeated_index >= 0)
			++repeated;
		if (item->kind == LATTICE_FIELD_PART &&
			item->total_bytes == input.size()) {
			EXPECT_EQ(reconstructed.size(), item->part_offset);
			EXPECT_LE(item->part_size, LATTICE_FIELD_PART_BYTES);
			reconstructed.append(item->part, item->part_size);
			++parts;
		}
		if (!retained)
			retained = value;
		else
			sp_value_release(value);
	}
	EXPECT_EQ(input, reconstructed);
	EXPECT_EQ(3u, parts);
	EXPECT_EQ(2u, repeated);
	lattice_field_walk_destroy(walk);
	ASSERT_NE(nullptr, retained);
	const auto *backing = static_cast<const em::EntityEvent *>(
		sp_unsafe_get_backing(retained, "lattice.field_event"));
	ASSERT_NE(nullptr, backing);
	EXPECT_EQ("entity-1", backing->entity().entity_id());
	sp_value_release(retained);
}

TEST(LatticeFields, RootIdentifiersAreUniqueAcrossProducers)
{
	sp_diagnostic diag = {};
	auto *first = new em::EntityEvent;
	auto *second = new em::EntityEvent;
	lattice_field_walk *a = lattice_field_walk_create(first, false, &diag);
	lattice_field_walk *b = lattice_field_walk_create(second, false, &diag);
	ASSERT_NE(nullptr, a);
	ASSERT_NE(nullptr, b);
	sp_value *x = nullptr;
	sp_value *y = nullptr;
	ASSERT_EQ(SP_OK, lattice_field_walk_next(a, &x, &diag));
	ASSERT_EQ(SP_OK, lattice_field_walk_next(b, &y, &diag));
	const auto *event_x = static_cast<const lattice_field_value *>(
		sp_get_object(x, "lattice.field_event"));
	const auto *event_y = static_cast<const lattice_field_value *>(
		sp_get_object(y, "lattice.field_event"));
	ASSERT_NE(nullptr, event_x);
	ASSERT_NE(nullptr, event_y);
	EXPECT_NE(event_x->root_id, event_y->root_id);
	sp_value_release(x);
	sp_value_release(y);
	lattice_field_walk_destroy(a);
	lattice_field_walk_destroy(b);
}

TEST(LatticeFields, UnknownNestedFieldsProduceAnAbortEvent)
{
	auto *message = new em::EntityEvent;
	auto *entity = message->mutable_entity();
	entity->GetReflection()->MutableUnknownFields(entity)->AddVarint(999,
	                                                                 1);
	sp_diagnostic diag = {};
	lattice_field_walk *walk =
	        lattice_field_walk_create(message, false, &diag);
	ASSERT_NE(nullptr, walk);
	bool saw_begin = false;
	bool saw_error = false;
	for (unsigned poll = 0; poll < 1000; ++poll) {
		sp_value *value = nullptr;
		sp_status status = lattice_field_walk_next(walk, &value, &diag);
		if (status == SP_IDLE)
			continue;
		if (status == SP_ERROR) {
			saw_error = true;
			break;
		}
		ASSERT_EQ(SP_OK, status) << diag.text;
		const auto *item = static_cast<const lattice_field_value *>(
			sp_get_object(value, "lattice.field_event"));
		ASSERT_NE(nullptr, item);
		saw_begin |= item->kind == LATTICE_MESSAGE_BEGIN;
		sp_value_release(value);
	}
	EXPECT_TRUE(saw_begin);
	ASSERT_TRUE(saw_error);
	EXPECT_NE(nullptr, strstr(diag.text, "unknown fields"));
	sp_value *abort = nullptr;
	ASSERT_EQ(SP_OK, lattice_field_walk_abort(walk, &abort, &diag));
	const auto *item = static_cast<const lattice_field_value *>(
		sp_get_object(abort, "lattice.field_event"));
	ASSERT_NE(nullptr, item);
	EXPECT_EQ(LATTICE_MESSAGE_ABORT, item->kind);
	sp_value_release(abort);
	lattice_field_walk_destroy(walk);
}

TEST(LatticeFields, PreservesNonfiniteFloatingPointBits)
{
	auto *message = new em::EntityEvent;
	double value = std::numeric_limits<double>::quiet_NaN();
	uint64_t bits;
	memcpy(&bits, &value, sizeof(value));
	message->mutable_entity()->mutable_location()->mutable_position()
		->set_latitude_degrees(value);
	sp_diagnostic diag = {};
	lattice_field_walk *walk =
	        lattice_field_walk_create(message, false, &diag);
	ASSERT_NE(nullptr, walk);
	bool found = false;
	for (unsigned poll = 0; poll < 10000; ++poll) {
		sp_value *event = nullptr;
		sp_status status = lattice_field_walk_next(walk, &event, &diag);
		if (status == SP_IDLE)
			continue;
		if (status == SP_END)
			break;
		ASSERT_EQ(SP_OK, status) << diag.text;
		const auto *item = static_cast<const lattice_field_value *>(
			sp_get_object(event, "lattice.field_event"));
		ASSERT_NE(nullptr, item);
		if (item->kind == LATTICE_FIELD_VALUE &&
		    item->real_bits == bits)
			found = true;
		sp_value_release(event);
	}
	EXPECT_TRUE(found);
	lattice_field_walk_destroy(walk);
}

} // namespace
