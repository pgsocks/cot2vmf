#include "internal.h"
#include "file.h"
#include "memory.h"
#include "buffer_plan.h"

#include <gtest/gtest.h>

#include <dlfcn.h>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace
{

TEST(FlowMemory, ReadFileAcceptsMoreThanEightMiB)
{
	char path[] = "/tmp/stream-large-file-XXXXXX";
	int fd = mkstemp(path);
	ASSERT_GE(fd, 0);
	constexpr size_t file_size = 8u * 1024u * 1024u + 1u;
	ASSERT_EQ(0, ftruncate(fd, file_size));
	ASSERT_EQ(1, pwrite(fd, "x", 1, file_size - 1));
	ASSERT_EQ(0, close(fd));
	size_t actual = 0;
	sp_diagnostic diagnostic = {};
	char *data = sp_read_file(path, &actual, &diagnostic);
	unlink(path);
	ASSERT_NE(nullptr, data) << diagnostic.text;
	EXPECT_EQ(file_size, actual);
	EXPECT_EQ('x', data[file_size - 1]);
	EXPECT_EQ('\0', data[file_size]);
	free(data);
}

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

TEST(FlowMemory, CopiesBytesIntoCallerOwnedStorage)
{
	const char input[] = {'a', '\0', 'b'};
	sp_value *value = sp_make_text(input, sizeof(input));
	ASSERT_NE(nullptr, value);
	size_t required = 0;
	EXPECT_FALSE(sp_copy_span(value, nullptr, 0, &required));
	EXPECT_EQ(sizeof(input), required);
	char output[sizeof(input)] = {'x', 'x', 'x'};
	EXPECT_FALSE(sp_copy_span(value, output, 2, &required));
	EXPECT_EQ('x', output[0]);
	EXPECT_TRUE(sp_copy_span(value, output, sizeof(output), &required));
	sp_span borrowed = sp_unsafe_get_span(value);
	EXPECT_EQ(sizeof(input), borrowed.size);
	sp_value_release(value);
	EXPECT_EQ(0, memcmp(input, output, sizeof(input)));
	EXPECT_FALSE(sp_copy_span(nullptr, output, sizeof(output), &required));
	EXPECT_EQ(0u, required);
	EXPECT_FALSE(sp_copy_span(nullptr, output, sizeof(output), nullptr));
	sp_value *empty = sp_make_octets(nullptr, 0);
	ASSERT_NE(nullptr, empty);
	EXPECT_TRUE(sp_copy_span(empty, nullptr, 0, &required));
	EXPECT_EQ(0u, required);
	sp_value_release(empty);
	sp_value *number = sp_make_u64(7);
	ASSERT_NE(nullptr, number);
	EXPECT_FALSE(sp_copy_span(number, output, sizeof(output), &required));
	sp_value_release(number);
}

class BufferedValues : public ::testing::Test
{
protected:
	void SetUp() override
	{
		sp_memory_class_layout slot = {
			0, 0, sp_buffer_value_allocation_size(), 5};
		pool = sp_memory_pool_create_classes(4096, 2, &slot, 1, 8);
		ASSERT_NE(nullptr, pool);
		previous = sp_memory_use(pool);
		account = sp_memory_account_at(pool, 0, 4096);
		sp_memory_account_allow_buffer(account, 1);
		old = sp_memory_use_account(account);
		old_callback = sp_memory_buffer_callback(account);
	}

	void TearDown() override
	{
		sp_memory_buffer_callback(old_callback);
		sp_memory_use_account(old);
		sp_memory_use(previous);
		sp_memory_pool_release(pool);
	}

	sp_memory_pool *pool = nullptr;
	sp_memory_pool *previous = nullptr;
	sp_memory_account *account = nullptr;
	sp_memory_account *old = nullptr;
	sp_memory_account *old_callback = nullptr;
	sp_diagnostic diag = {};
};

TEST_F(BufferedValues, ChargesLiveBytesAndRetainsAliasedSpans)
{
	sp_value *a = sp_buffer_copy_bytes("octets", "abcdef", 6, 0, &diag);
	ASSERT_NE(nullptr, a) << diag.text;
	sp_value *alias = sp_buffer_cast_class(a, "text", 0, &diag);
	ASSERT_NE(nullptr, alias) << diag.text;
	EXPECT_EQ(sp_get_span(a).data, sp_get_span(alias).data);
	sp_value_release(a);
	EXPECT_EQ(nullptr,
		sp_buffer_copy_bytes("text", "xyz", 3, 0, &diag));
	sp_value *b = sp_buffer_copy_bytes("text", "xy", 2, 0, &diag);
	ASSERT_NE(nullptr, b) << diag.text;
	EXPECT_STREQ("abcdef",
		reinterpret_cast<const char *>(sp_get_span(alias).data));
	EXPECT_EQ(0, sp_get_span(b).data[2]);
	sp_value *empty = sp_buffer_copy_bytes("text", nullptr, 0, 0, &diag);
	ASSERT_NE(nullptr, empty) << diag.text;
	EXPECT_NE(nullptr, sp_get_span(empty).data);
	sp_value_release(empty);
	sp_value_release(alias);
	sp_value_release(b);

	sp_value *full = sp_buffer_copy_bytes("octets", "12345678", 8, 0,
		&diag);
	ASSERT_NE(nullptr, full) << diag.text;
	sp_value *copy = sp_value_copy(full);
	ASSERT_NE(nullptr, copy);
	sp_value_release(full);
	EXPECT_EQ(0, memcmp(sp_get_span(copy).data, "12345678", 8));
	sp_value_release(copy);
}

TEST_F(BufferedValues, ValidatesSplitUtf8AndDetachesCancelledBuilders)
{
	sp_buffer_builder *builder = nullptr;
	uint8_t *bytes = nullptr;
	sp_value *value = nullptr;
	ASSERT_EQ(SP_OK, sp_buffer_begin("text", 0, &builder, &diag));
	ASSERT_EQ(SP_OK, sp_buffer_reserve(builder, 1, &bytes, &diag));
	bytes[0] = 0xc3;
	ASSERT_EQ(SP_OK, sp_buffer_commit(builder, 1, &diag));
	EXPECT_EQ(SP_ERROR, sp_buffer_finish(builder, &value, &diag));
	ASSERT_EQ(SP_OK, sp_buffer_reserve(builder, 2, &bytes, &diag));
	bytes[0] = 0xa9;
	bytes[1] = 0;
	ASSERT_EQ(SP_OK, sp_buffer_commit(builder, 2, &diag));
	ASSERT_EQ(SP_OK, sp_buffer_finish(builder, &value, &diag));
	EXPECT_EQ(3u, sp_get_span(value).size);
	EXPECT_EQ(0, memcmp(sp_get_span(value).data, "\xc3\xa9\0", 3));
	sp_value_release(value);
	ASSERT_EQ(SP_OK, sp_buffer_begin("text", 0, &builder, &diag));
	ASSERT_EQ(SP_OK, sp_buffer_reserve(builder, 2, &bytes, &diag));
	bytes[0] = 0xc0;
	EXPECT_EQ(SP_ERROR, sp_buffer_commit(builder, 1, &diag));
	sp_memory_abort_writer(pool, account);
	EXPECT_EQ(nullptr, sp_memory_buffer_writer(pool));
	EXPECT_EQ(SP_ERROR, sp_buffer_finish(builder, &value, &diag));
	sp_buffer_abort(builder);
	EXPECT_EQ(0u, sp_memory_live_allocations(pool));
}

TEST_F(BufferedValues, WaitsForThePreviousRootsLastReference)
{
	sp_value *value = sp_buffer_copy_bytes("octets", "ab", 2, 0, &diag);
	ASSERT_NE(nullptr, value) << diag.text;
	sp_memory_buffer_end_root(pool);
	EXPECT_TRUE(sp_memory_buffer_draining(pool));
	sp_buffer_builder *builder = nullptr;
	EXPECT_EQ(SP_IDLE, sp_buffer_begin("octets", 0, &builder, &diag));
	EXPECT_EQ(nullptr, builder);
	std::thread release(sp_value_release, value);
	release.join();
	EXPECT_FALSE(sp_memory_buffer_draining(pool));
	ASSERT_EQ(SP_OK, sp_buffer_begin("octets", 0, &builder, &diag));
	sp_buffer_abort(builder);
}

TEST_F(BufferedValues, UnknownLengthReadCanFinishAtTheBudget)
{
	sp_buffer_builder *builder = nullptr;
	ASSERT_EQ(SP_OK, sp_buffer_begin("octets", 0, &builder, &diag));
	uint8_t *bytes = nullptr;
	size_t capacity = 0;
	ASSERT_EQ(SP_OK, sp_buffer_reserve_up_to(builder, 64,
		&bytes, &capacity, &diag));
	ASSERT_EQ(8u, capacity);
	memcpy(bytes, "abcdefgh", 8);
	ASSERT_EQ(SP_OK, sp_buffer_commit(builder, 8, &diag));
	ASSERT_EQ(SP_OK, sp_buffer_reserve_up_to(builder, 64,
		&bytes, &capacity, &diag));
	EXPECT_EQ(0u, capacity);
	ASSERT_EQ(SP_OK, sp_buffer_commit(builder, 0, &diag));
	sp_value *value = nullptr;
	ASSERT_EQ(SP_OK, sp_buffer_finish(builder, &value, &diag));
	EXPECT_EQ(8u, sp_get_span(value).size);
	EXPECT_EQ(0, memcmp(sp_get_span(value).data, "abcdefgh", 8));
	sp_value_release(value);
}

TEST_F(BufferedValues, OnlyTheProducingCallbackCanBuild)
{
	sp_memory_buffer_callback(nullptr);
	sp_buffer_builder *builder = nullptr;
	EXPECT_TRUE(sp_output_is_buffered(0));
	EXPECT_EQ(SP_ERROR, sp_buffer_begin("text", 0, &builder, &diag));
	sp_memory_buffer_callback(account);
	ASSERT_EQ(SP_OK, sp_buffer_begin("text", 0, &builder, &diag));
	sp_memory_buffer_callback(nullptr);
	uint8_t *bytes = nullptr;
	EXPECT_EQ(SP_ERROR, sp_buffer_reserve(builder, 1, &bytes, &diag));
	sp_buffer_abort(builder);
	EXPECT_EQ(0u, sp_memory_live_allocations(pool));
}

TEST(FlowMemory, CopiesSequenceOutOfThePool)
{
	size_t capacity = 0;
	ASSERT_TRUE(sp_memory_required(1024, 8, &capacity));
	sp_value *copy = nullptr;
	{
		pool_scope scope(capacity);
		ASSERT_NE(nullptr, scope.pool);
		sp_value *item = sp_make_text("abc", 3);
		ASSERT_NE(nullptr, item);
		sp_value *none = sp_make_optional("optional<bool>", nullptr);
		const sp_value *items[] = {item, none};
		sp_value *tuple = sp_make_tuple("tuple<text,optional<bool>>",
			items, 2);
		sp_value_release(none);
		ASSERT_NE(nullptr, tuple);
		copy = sp_value_copy(tuple);
		ASSERT_NE(nullptr, copy);
		sp_value_release(tuple);
		sp_value_release(item);
	}
	EXPECT_EQ(2u, sp_get_count(copy));
	sp_span bytes = sp_get_span(sp_get_item(copy, 0));
	ASSERT_EQ(3u, bytes.size);
	EXPECT_EQ(0, memcmp(bytes.data, "abc", 3));
	ASSERT_NE(nullptr, sp_get_item(copy, 1));
	EXPECT_STREQ("optional<bool>", sp_value_type(sp_get_item(copy, 1)));
	EXPECT_EQ(0u, sp_get_count(sp_get_item(copy, 1)));
	sp_value_release(copy);
	EXPECT_EQ(nullptr, sp_value_copy(nullptr));
}

TEST(FlowMemory, PublicSequencesCopyMembersOutOfThePool)
{
	sp_value *sequence = nullptr;
	{
		pool_scope scope(4096);
		ASSERT_NE(nullptr, scope.pool);
		sp_value *item = sp_make_text("abc", 3);
		ASSERT_NE(nullptr, item);
		const sp_value *items[] = {item};
		sequence = sp_make_sequence("text[1]", items, 1);
		ASSERT_NE(nullptr, sequence);
		EXPECT_NE(item, sp_get_item(sequence, 0));
		sp_value_release(item);
	}
	sp_span bytes = sp_get_span(sp_get_item(sequence, 0));
	ASSERT_EQ(3u, bytes.size);
	EXPECT_EQ(0, memcmp(bytes.data, "abc", 3));
	sp_value_release(sequence);
}

static int copied_object_destroys;
static bool fail_object_copy;

static void destroy_copied_object(void *data)
{
	++copied_object_destroys;
	sp_deallocate(data);
}

static void *copy_object_data(const void *data)
{
	if (fail_object_copy)
		return nullptr;
	int *copy = static_cast<int *>(sp_allocate(sizeof(int)));
	if (copy)
		*copy = *static_cast<const int *>(data);
	return copy;
}

TEST(FlowMemory, CopiesObjectsOnlyWithAnExplicitCopyCallback)
{
	const sp_type_descriptor type = {"test.copyable", SP_LITERAL_NONE,
		nullptr};
	copied_object_destroys = 0;
	fail_object_copy = false;
	sp_value *copy = nullptr;
	{
		size_t capacity = 0;
		ASSERT_TRUE(sp_memory_required(1024, 8, &capacity));
		pool_scope scope(capacity);
		ASSERT_NE(nullptr, scope.pool);
		auto *data = static_cast<int *>(sp_allocate(sizeof(int)));
		ASSERT_NE(nullptr, data);
		*data = 42;
		EXPECT_EQ(nullptr, sp_make_copyable_object(&type, data,
			destroy_copied_object, nullptr));
		sp_value *value = sp_make_copyable_object(&type, data,
			destroy_copied_object, copy_object_data);
		ASSERT_NE(nullptr, value);
		fail_object_copy = true;
		EXPECT_EQ(nullptr, sp_value_copy(value));
		EXPECT_EQ(0, copied_object_destroys);
		fail_object_copy = false;
		copy = sp_value_copy(value);
		ASSERT_NE(nullptr, copy);
		sp_value_release(value);
		EXPECT_EQ(1, copied_object_destroys);
	}
	const int *data = static_cast<const int *>(
		sp_get_object(copy, "test.copyable"));
	ASSERT_NE(nullptr, data);
	EXPECT_EQ(42, *data);
	sp_value_release(copy);
	EXPECT_EQ(2, copied_object_destroys);
	auto *uncopyable = static_cast<int *>(sp_allocate(sizeof(int)));
	ASSERT_NE(nullptr, uncopyable);
	sp_value *value = sp_make_typed_object(&type, uncopyable,
		destroy_copied_object);
	ASSERT_NE(nullptr, value);
	EXPECT_EQ(nullptr, sp_value_copy(value));
	sp_value_release(value);
	EXPECT_EQ(3, copied_object_destroys);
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

TEST(FlowMemory, SharedClassesRespectLiveRangesAndLogicalLimits)
{
	const size_t small = sp_memory_class_stride(16);
	const size_t large = sp_memory_class_stride(1024);
	sp_memory_class_layout classes[] = {
		{0, 0, 1024, 1, 1}, {1, 0, 16, 2, 1},
		{1, 1, 16, 1, small + 1}};
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 2,
		classes, 3);
	ASSERT_NE(nullptr, pool);
	for (auto &layout : classes)
		layout.shared_offset_plus_one = 0;
	sp_memory_pool *separate = sp_memory_pool_create_classes(4096, 2,
		classes, 3);
	ASSERT_NE(nullptr, separate);
	EXPECT_EQ(3 * small, sp_memory_pool_reserved(separate) -
		sp_memory_pool_reserved(pool));
	sp_memory_pool_release(separate);

	auto *one = sp_memory_account_at(pool, 0, large);
	auto *two = sp_memory_account_at(pool, 1, 2 * small);
	auto *previous = sp_memory_use(pool);
	auto *old = sp_memory_use_account(one);
	auto *held = static_cast<char *>(sp_allocate_class(0, 1024));
	ASSERT_NE(nullptr, held);
	memset(held, 'a', 1024);
	sp_memory_use_account(two);
	EXPECT_EQ(nullptr, sp_allocate_class(0, 16));
	EXPECT_EQ(nullptr, sp_allocate_class(1, 16));
	EXPECT_TRUE(sp_memory_is_account_class(held, one));
	EXPECT_FALSE(sp_memory_is_account_class(held, two));
	EXPECT_EQ(std::string(1024, 'a'), std::string(held, 1024));
	std::thread release([held] { sp_deallocate(held); });
	release.join();

	void *right = sp_allocate_class(1, 16);
	ASSERT_NE(nullptr, right);
	void *left = sp_allocate_class(0, 16);
	EXPECT_EQ(held, left);
	EXPECT_EQ(nullptr, sp_allocate_class(0, 16));
	EXPECT_EQ(nullptr, sp_resize(left, 17));
	sp_deallocate(left);
	sp_memory_use_account(one);
	EXPECT_EQ(nullptr, sp_allocate_class(0, 1));
	sp_deallocate(right);
	void *reused = sp_allocate_class(0, 1024);
	EXPECT_EQ(held, reused);
	sp_memory_use(previous);
	sp_memory_use_account(old);
	sp_memory_pool_release(pool);
	sp_deallocate(reused);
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
	EXPECT_EQ(0u, sp_memory_class_stride(SIZE_MAX));
	sp_memory_class_layout bad = {0, 0, 16, 1, 2};
	EXPECT_EQ(nullptr, sp_memory_pool_create_classes(4096, 1, &bad, 1));
	bad.shared_offset_plus_one = SIZE_MAX - alignof(max_align_t) + 2;
	EXPECT_EQ(nullptr, sp_memory_pool_create_classes(4096, 1, &bad, 1));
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

static const sp_action planned_action = {"test.planned", "Planned",
	nullptr, 0, nullptr, 0, nullptr, 0, 0, nullptr, nullptr, nothing,
	nullptr};

static sp_status plan_memory(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *, sp_value_bound *,
	size_t, sp_action_memory *memory, sp_diagnostic *)
{
	*memory = {};
	return SP_OK;
}

static sp_status register_planned(const sp_host_v5 *host)
{
	if (host->abi_version != SP_ABI_V5 ||
		host->add_action(host->context, &planned_action) != SP_OK)
		return SP_ERROR;
	return host->add_memory_plan(host->context, &planned_action,
		plan_memory);
}

static sp_status register_duplicate_plan(const sp_host_v5 *host)
{
	if (register_planned(host) != SP_OK)
		return SP_ERROR;
	return host->add_memory_plan(host->context, &planned_action,
		plan_memory);
}

static sp_status register_action_without_memory(const sp_host_v5 *host)
{
	return host->add_action(host->context, &planned_action);
}

TEST(FlowMemory, RegistersAndRollsBackMemoryPlanners)
{
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	EXPECT_EQ(SP_ERROR, sp_registry_register_v5(
		&registry, register_action_without_memory, &diagnostic));
	EXPECT_EQ(SP_ERROR, sp_registry_register_v5(
		&registry, register_duplicate_plan, &diagnostic));
	EXPECT_EQ(nullptr, sp_registry_memory_plan(&registry, &planned_action));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(
		&registry, register_planned, &diagnostic));
	EXPECT_EQ(plan_memory,
		sp_registry_memory_plan(&registry, &planned_action));
	EXPECT_EQ(SP_ABI_V5,
		sp_registry_action_abi(&registry, &planned_action));
	sp_registry_destroy(&registry);
}

static const sp_type_descriptor inline_type = {
	"test.inline-value", SP_LITERAL_NONE, nullptr};

static sp_status register_type_without_memory(const sp_host_v5 *host)
{
	return host->add_type(host->context, &inline_type);
}

static sp_status register_inline_type(const sp_host_v5 *host)
{
	const sp_type_memory memory = {sizeof(uint64_t), alignof(uint64_t)};
	if (host->add_type(host->context, &inline_type) != SP_OK)
		return SP_ERROR;
	return host->add_type_memory(host->context, &inline_type, &memory);
}

TEST(FlowMemory, V5TypesRequireRegisteredMemory)
{
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	EXPECT_EQ(SP_ERROR, sp_registry_register_v5(
		&registry, register_type_without_memory, &diagnostic));
	EXPECT_EQ(nullptr,
		sp_registry_find_type(&registry, inline_type.name));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(
		&registry, register_inline_type, &diagnostic));
	EXPECT_NE(nullptr,
		sp_registry_type_memory(&registry, inline_type.name));
	sp_registry_destroy(&registry);
}

TEST(FlowMemory, InlineObjectsAreAlignedAndCopiedIndependently)
{
	const sp_type_memory memory = {sizeof(uint64_t), alignof(max_align_t)};
	uint64_t original = 42;
	sp_value *value =
	        sp_make_inline_object(&inline_type, &memory, &original);
	ASSERT_NE(nullptr, value);
	original = 99;
	const void *data = sp_get_object(value, inline_type.name);
	ASSERT_NE(nullptr, data);
	EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(data) % alignof(max_align_t));
	EXPECT_EQ(42u, *static_cast<const uint64_t *>(data));
	size_t size = 0;
	EXPECT_TRUE(sp_value_inline_size(value, &size));
	EXPECT_EQ(sizeof(original), size);
	sp_value *copy = sp_value_copy(value);
	ASSERT_NE(nullptr, copy);
	sp_value_release(value);
	data = sp_get_object(copy, inline_type.name);
	ASSERT_NE(nullptr, data);
	EXPECT_EQ(42u, *static_cast<const uint64_t *>(data));
	sp_value_release(copy);
	EXPECT_EQ(nullptr,
	          sp_make_inline_object(&inline_type, &memory, nullptr));
}

TEST(FlowMemory, InlineObjectsUseFixedAllocationClasses)
{
	const sp_memory_class_layout classes[] = {
		{0, 0, sp_value_allocation_size(sizeof(uint64_t)), 1}};
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 1,
		classes, 1);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	uint64_t original = 42;
	const sp_type_memory memory = {sizeof(original), alignof(max_align_t)};
	const sp_type_memory bad_alignment = {sizeof(original), 3};
	EXPECT_EQ(nullptr, sp_make_inline_object_class(
		&inline_type, &bad_alignment, &original, 0));
	EXPECT_EQ(nullptr, sp_make_inline_object_class(
		&inline_type, &memory, nullptr, 0));
	sp_value *first = sp_make_inline_object_class(
		&inline_type, &memory, &original, 0);
	ASSERT_NE(nullptr, first);
	original = 99;
	const void *data = sp_get_object(first, inline_type.name);
	ASSERT_NE(nullptr, data);
	EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(data) % alignof(max_align_t));
	EXPECT_EQ(42u, *static_cast<const uint64_t *>(data));
	EXPECT_EQ(nullptr, sp_make_inline_object_class(
		&inline_type, &memory, &original, 0));
	sp_value *copy = sp_value_copy(first);
	ASSERT_NE(nullptr, copy);
	sp_value_release(first);
	sp_value *second = sp_make_inline_object_class(
		&inline_type, &memory, &original, 0);
	EXPECT_EQ(first, second);
	sp_value_release(second);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
	EXPECT_EQ(42u, *static_cast<const uint64_t *>(
		sp_get_object(copy, inline_type.name)));
	sp_value_release(copy);
}

static unsigned backing_destroy_count;

static void destroy_backing(void *data)
{
	++backing_destroy_count;
	free(data);
}

static void unregistered_backing_destructor(void *)
{
}

TEST(FlowMemory, ProducerCanWaitForAllViewsToReleaseBacking)
{
	EXPECT_FALSE(sp_backing_is_unique(nullptr));
	sp_backing *owner = sp_backing_create(malloc(1), destroy_backing);
	ASSERT_NE(nullptr, owner);
	EXPECT_TRUE(sp_backing_is_unique(owner));
	uint64_t payload = 0;
	const sp_type_memory memory = {sizeof(payload), alignof(uint64_t)};
	sp_value *view = sp_make_backed_object(&inline_type, &memory,
		&payload, owner);
	ASSERT_NE(nullptr, view);
	EXPECT_FALSE(sp_backing_is_unique(owner));
	sp_value_release(view);
	EXPECT_TRUE(sp_backing_is_unique(owner));
	sp_backing_release(owner);
}

TEST(FlowMemory, SharedBackingOutlivesEventsUntilLastReference)
{
	backing_destroy_count = 0;
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_required(1024, 8, &bytes));
	const sp_value *survivor = nullptr;
	{
		pool_scope scope(bytes);
		ASSERT_NE(nullptr, scope.pool);
		auto *object =
		        static_cast<uint64_t *>(malloc(sizeof(uint64_t)));
		ASSERT_NE(nullptr, object);
		*object = 123;
		sp_backing *backing =
		        sp_backing_create(object, destroy_backing);
		ASSERT_NE(nullptr, backing);
		uint64_t ordinal = 9;
		const sp_type_memory memory = {sizeof(ordinal),
		                               alignof(uint64_t)};
		EXPECT_EQ(nullptr, sp_make_backed_object(
			&inline_type, &memory, nullptr, backing));
		EXPECT_EQ(nullptr, sp_make_backed_object(
			&inline_type, &memory, &ordinal, nullptr));
		sp_value *first = sp_make_backed_object(
			&inline_type, &memory, &ordinal, backing);
		sp_value *second = sp_make_backed_object(
			&inline_type, &memory, &ordinal, backing);
		ASSERT_NE(nullptr, first);
		ASSERT_NE(nullptr, second);
		EXPECT_EQ(backing,
			sp_unsafe_get_backing_handle(first, inline_type.name));
		EXPECT_EQ(nullptr,
			sp_unsafe_get_backing_handle(first, "wrong.type"));
		sp_backing_release(backing);
		EXPECT_EQ(object,
		          sp_unsafe_get_backing(first, inline_type.name));
		EXPECT_EQ(nullptr, sp_unsafe_get_backing(first, "wrong.type"));
		size_t size = 0;
		EXPECT_TRUE(sp_value_inline_size(first, &size));
		EXPECT_EQ(sizeof(ordinal), size);
		EXPECT_EQ(nullptr, sp_value_copy(second));
		survivor = sp_internal_value_retain(second);
		ASSERT_NE(nullptr, survivor);
		sp_value_release(first);
		sp_value_release(second);
		EXPECT_EQ(0u, backing_destroy_count);
	}
	EXPECT_EQ(123u, *static_cast<const uint64_t *>(
		sp_unsafe_get_backing(survivor, inline_type.name)));
	EXPECT_EQ(9u, *static_cast<const uint64_t *>(
		sp_get_object(survivor, inline_type.name)));
	sp_value_release(survivor);
	EXPECT_EQ(1u, backing_destroy_count);
}

static void destroy_after_view_release(void *data)
{
	/* The final view slot must already be reusable when the producer
	 * sees the last backing reference released.
	 */
	void *slot = sp_allocate_class(1, 1);
	EXPECT_NE(nullptr, slot);
	sp_deallocate(slot);
	destroy_backing(data);
}

TEST(FlowMemory, BackingAndEventUseFixedAllocationClasses)
{
	backing_destroy_count = 0;
	const sp_memory_class_layout classes[] = {
		{0, 0, sp_backing_allocation_size(), 1},
		{0, 1, sp_backed_object_allocation_size(sizeof(uint64_t)), 1}};
	EXPECT_GT(classes[0].size, 0u);
	EXPECT_EQ(0u, sp_backed_object_allocation_size(SIZE_MAX));
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 1,
		classes, 2);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_backing_lease *lease =
		sp_backing_lease_create(destroy_after_view_release);
	ASSERT_NE(nullptr, lease);
	sp_memory_account_bind_backing_leases(account, &lease, 1);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	auto *data = static_cast<uint64_t *>(malloc(sizeof(uint64_t)));
	ASSERT_NE(nullptr, data);
	*data = 123;
	EXPECT_EQ(nullptr, sp_backing_create_class(
		data, destroy_after_view_release, 2));
	EXPECT_EQ(nullptr, sp_backing_create_class(
		data, unregistered_backing_destructor, 0));
	sp_backing *backing = sp_backing_create_class(
		data, destroy_after_view_release, 0);
	ASSERT_NE(nullptr, backing);
	uint64_t ordinal = 9;
	const sp_type_memory memory = {sizeof(ordinal), alignof(uint64_t)};
	EXPECT_EQ(nullptr, sp_make_backed_object_class(
		&inline_type, &memory, &ordinal, backing, 0));
	sp_value *first = sp_make_backed_object_class(
		&inline_type, &memory, &ordinal, backing, 1);
	ASSERT_NE(nullptr, first);
	EXPECT_EQ(nullptr, sp_make_backed_object_class(
		&inline_type, &memory, &ordinal, backing, 1));
	sp_value_release(first);
	sp_value *second = sp_make_backed_object_class(
		&inline_type, &memory, &ordinal, backing, 1);
	EXPECT_EQ(first, second);
	sp_backing_release(backing);
	EXPECT_EQ(0u, backing_destroy_count);
	sp_value_release(second);
	EXPECT_EQ(1u, backing_destroy_count);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
	sp_backing_lease_release(lease);
}

TEST(FlowMemory, ScalarAndOctetValuesUseFixedAllocationClasses)
{
	const sp_memory_class_layout classes[] = {
		{0, 0, sp_value_allocation_size(0), 1},
		{0, 1, sp_value_allocation_size(5), 1}};
	EXPECT_GT(classes[0].size, 0u);
	EXPECT_EQ(0u, sp_value_allocation_size(SIZE_MAX));
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 1,
		classes, 2);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	sp_value *value = sp_make_bool_class(true, 0);
	ASSERT_NE(nullptr, value);
	EXPECT_TRUE(sp_get_bool(value));
	EXPECT_EQ(nullptr, sp_make_u64_class(1, 0));
	sp_value_release(value);
	value = sp_make_i64_class(-42, 0);
	ASSERT_NE(nullptr, value);
	EXPECT_EQ(-42, sp_get_i64(value));
	sp_value_release(value);
	value = sp_make_u64_class(UINT64_MAX, 0);
	ASSERT_NE(nullptr, value);
	EXPECT_EQ(UINT64_MAX, sp_get_u64(value));
	sp_value_release(value);
	EXPECT_EQ(nullptr, sp_make_f64_class(
		std::numeric_limits<double>::infinity(), 0));
	value = sp_make_f64_class(1.25, 0);
	ASSERT_NE(nullptr, value);
	EXPECT_DOUBLE_EQ(1.25, sp_get_f64(value));
	sp_value_release(value);
	const unsigned char input[] = {0, 1, 2, 0};
	EXPECT_EQ(nullptr, sp_make_octets_class(nullptr, 1, 1));
	value = sp_make_octets_class(input, sizeof(input), 1);
	ASSERT_NE(nullptr, value);
	sp_span span = sp_get_span(value);
	EXPECT_EQ(sizeof(input), span.size);
	EXPECT_EQ(0, memcmp(input, span.data, sizeof(input)));
	sp_value_release(value);
	EXPECT_EQ(nullptr, sp_make_octets_class(input, 5, 1));
	const char text[] = {'a', '\0', 'b'};
	value = sp_make_text_class(text, sizeof(text), 1);
	ASSERT_NE(nullptr, value);
	span = sp_get_span(value);
	EXPECT_EQ(sizeof(text), span.size);
	EXPECT_EQ(0, memcmp(text, span.data, sizeof(text)));
	sp_value_release(value);
	const char invalid[] = {static_cast<char>(0xc0)};
	EXPECT_EQ(nullptr, sp_make_text_class(invalid, sizeof(invalid), 1));
	const unsigned char valid_bits = 0x1f;
	value = sp_make_bits_class(&valid_bits, 5, 1);
	ASSERT_NE(nullptr, value);
	EXPECT_EQ(5u, sp_get_bit_count(value));
	EXPECT_EQ(valid_bits, sp_get_span(value).data[0]);
	sp_value_release(value);
	const unsigned char invalid_bits = 0xff;
	EXPECT_EQ(nullptr, sp_make_bits_class(&invalid_bits, 5, 1));
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
}

TEST(FlowMemory, FixedClassSequencesValidateAndRetainItems)
{
	sp_value *first = sp_make_u64(7);
	sp_value *second = sp_make_u64(9);
	sp_value *wrong = sp_make_i64(-1);
	ASSERT_NE(nullptr, first);
	ASSERT_NE(nullptr, second);
	ASSERT_NE(nullptr, wrong);
	const sp_value *items[] = {first, second};
	const sp_value *wrong_items[] = {first, wrong};
	const sp_value *missing_items[] = {first, nullptr};
	const sp_memory_class_layout classes[] = {
		{0, 0, sp_value_allocation_size(sizeof(items)), 1}};
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 1,
		classes, 1);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	EXPECT_EQ(nullptr,
	          sp_internal_make_sequence_class("u64[1]", items, 2, 0));
	EXPECT_EQ(nullptr,
	          sp_internal_make_sequence_class("u64[2]", wrong_items, 2, 0));
	EXPECT_EQ(nullptr,
		sp_internal_make_sequence_class("u64[2]", missing_items, 2, 0));
	EXPECT_EQ(nullptr,
	          sp_internal_make_sequence_class("u64[2]", nullptr, 2, 0));
	sp_value *empty =
	        sp_internal_make_sequence_class("u64[0]", nullptr, 0, 0);
	ASSERT_NE(nullptr, empty);
	EXPECT_EQ(0u, sp_get_count(empty));
	EXPECT_EQ(nullptr,
	          sp_internal_make_sequence_class("u64[2]", items, 2, 0));
	sp_value_release(empty);
	sp_value *array =
	        sp_internal_make_sequence_class("u64[2]", items, 2, 0);
	ASSERT_NE(nullptr, array);
	sp_value_release(first);
	sp_value_release(second);
	EXPECT_EQ(2u, sp_get_count(array));
	EXPECT_EQ(7u, sp_get_u64(sp_get_item(array, 0)));
	EXPECT_EQ(9u, sp_get_u64(sp_get_item(array, 1)));
	sp_value_release(array);
	sp_value_release(wrong);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
}

TEST(FlowMemory, ClassSequenceCopiesMembersAndRejectsBacking)
{
	sp_value *text = sp_make_text("abc", 3);
	ASSERT_NE(nullptr, text);
	const sp_value *inner_items[] = {text};
	sp_value *inner = sp_make_sequence("text[1]", inner_items, 1);
	ASSERT_NE(nullptr, inner);
	const sp_value *items[] = {inner};
	void *data = std::malloc(1);
	ASSERT_NE(nullptr, data);
	sp_backing *backing = sp_backing_create(data, destroy_backing);
	ASSERT_NE(nullptr, backing);
	const sp_type_memory memory = {sizeof(uint64_t), alignof(uint64_t)};
	const uint64_t payload = 42;
	sp_value *backed =
	        sp_make_backed_object(&inline_type, &memory, &payload, backing);
	ASSERT_NE(nullptr, backed);
	sp_backing_release(backing);
	const sp_memory_class_layout classes[] = {
		{0, 0, sp_value_allocation_size(sizeof(sp_value *)), 2},
		{0, 1, sp_value_allocation_size(4), 1},
		{0, 2, sizeof(sp_value *), 2}};
	sp_memory_pool *pool =
	        sp_memory_pool_create_classes(4096, 1, classes, 3);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_memory_account_require_classes(account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	const sp_value *unsupported[] = {backed};
	std::string type = std::string(sp_value_type(backed)) + "[1]";
	EXPECT_EQ(nullptr, sp_make_sequence_class_copy(type.c_str(),
		unsupported, 1, 0, 1, 2));
	sp_value *copy = sp_make_sequence_class_copy("text[1][1]", items, 1,
		0, 1, 2);
	ASSERT_NE(nullptr, copy);
	EXPECT_NE(inner, sp_get_item(copy, 0));
	EXPECT_NE(sp_get_item(inner, 0), sp_get_item(sp_get_item(copy, 0), 0));
	EXPECT_EQ(nullptr, sp_make_sequence_class_copy("text[1][1]", items, 1,
		0, 1, 2));
	sp_value_release(inner);
	sp_value_release(text);
	sp_span span = sp_get_span(sp_get_item(sp_get_item(copy, 0), 0));
	ASSERT_EQ(3u, span.size);
	EXPECT_EQ(0, memcmp(span.data, "abc", 3));
	sp_value_release(copy);
	sp_value_release(backed);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
}

TEST(FlowMemory, LongShrinkingListTypesFitTailViewClasses)
{
	const char *element = "tuple<optional<u64>,optional<text>>";
	std::string type = std::string(element) + "[2]";
	sp_value *a = sp_make_optional("optional<u64>", nullptr);
	sp_value *b = sp_make_optional("optional<text>", nullptr);
	const sp_value *members[] = {a, b};
	sp_value *tuple = sp_make_tuple(element, members, 2);
	const sp_value *items[] = {tuple, tuple};
	sp_value *list = sp_make_sequence(type.c_str(), items, 2);
	ASSERT_NE(nullptr, list);
	sp_value_release(tuple);
	sp_value_release(a);
	sp_value_release(b);
	const sp_memory_class_layout layout = {
		0, 0, sp_value_allocation_size(type.size() + 1), 2};
	sp_memory_pool *pool = sp_memory_pool_create_classes(4096, 1,
		&layout, 1);
	ASSERT_NE(nullptr, pool);
	auto *previous = sp_memory_use(pool);
	auto *account = sp_memory_account_at(pool, 0, 4096);
	auto *old = sp_memory_use_account(account);
	sp_value *tail = sp_array_tail_class(list, 0);
	sp_value *empty = sp_array_tail_class(tail, 0);
	EXPECT_EQ(std::string(element) + "[1]",
		tail ? sp_value_type(tail) : "");
	EXPECT_EQ(std::string(element) + "[0]",
		empty ? sp_value_type(empty) : "");
	sp_value_release(list);
	EXPECT_EQ(1u, sp_get_count(tail));
	sp_value_release(tail);
	sp_value_release(empty);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
}

TEST(FlowMemory, FailedBackingCreationRetainsCallerOwnership)
{
	backing_destroy_count = 0;
	int data = 1;
	EXPECT_EQ(nullptr, sp_backing_create(nullptr, destroy_backing));
	EXPECT_EQ(nullptr, sp_backing_create(&data, nullptr));
	sp_backing_release(nullptr);
	EXPECT_EQ(nullptr, sp_backing_retain(nullptr));
	size_t bytes = 0;
	EXPECT_FALSE(sp_backing_memory_required(SIZE_MAX, &bytes));
	EXPECT_TRUE(sp_backing_memory_required(1, &bytes));
	EXPECT_GT(bytes, 0u);
	{
		pool_scope scope(bytes);
		void *block = sp_allocate(1);
		ASSERT_NE(nullptr, block);
		EXPECT_EQ(nullptr, sp_backing_create(&data, destroy_backing));
		sp_deallocate(block);
	}
	EXPECT_EQ(0u, backing_destroy_count);
}

TEST(FlowMemory, ForeignValuesAreCopiedIntoTheCurrentPool)
{
	const sp_type_memory memory = {sizeof(uint64_t), alignof(uint64_t)};
	uint64_t payload = 42;
	sp_value *foreign = sp_make_inline_object(&inline_type, &memory,
		&payload);
	ASSERT_NE(nullptr, foreign);
	EXPECT_EQ(nullptr, sp_value_copy_to_current_pool(foreign));
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_required(1024, 8, &bytes));
	{
		pool_scope scope(bytes);
		const sp_value *copy = sp_value_copy_to_current_pool(foreign);
		ASSERT_NE(nullptr, copy);
		EXPECT_NE(foreign, copy);
		EXPECT_TRUE(sp_memory_owns_current(copy));
		EXPECT_EQ(42u, *static_cast<const uint64_t *>(
			sp_get_object(copy, inline_type.name)));
		const sp_value *retained = sp_value_copy_to_current_pool(copy);
		EXPECT_EQ(copy, retained);
		sp_value_release(copy);
		sp_value_release(retained);
	}
	sp_value_release(foreign);
}

TEST(FlowMemory, ForeignBackingIsDelegatedIntoCurrentPool)
{
	backing_destroy_count = 0;
	auto *external = static_cast<uint64_t *>(malloc(sizeof(uint64_t)));
	ASSERT_NE(nullptr, external);
	*external = 123;
	sp_backing *backing = sp_backing_create(external, destroy_backing);
	ASSERT_NE(nullptr, backing);
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_required(1024, 8, &bytes));
	{
		pool_scope scope(bytes);
		uint64_t payload = 9;
		const sp_type_memory memory = {sizeof(payload),
		                               alignof(uint64_t)};
		sp_value *event = sp_make_backed_object(&inline_type, &memory,
			&payload, backing);
		ASSERT_NE(nullptr, event);
		const sp_value *copy = sp_value_copy_to_current_pool(event);
		ASSERT_NE(nullptr, copy);
		EXPECT_NE(event, copy);
		sp_backing *delegate = sp_unsafe_get_backing_handle(
			copy, inline_type.name);
		ASSERT_NE(nullptr, delegate);
		EXPECT_NE(backing, delegate);
		EXPECT_TRUE(sp_memory_owns_current(delegate));
		EXPECT_EQ(external,
		          sp_unsafe_get_backing(copy, inline_type.name));
		sp_value_release(event);
		sp_backing_release(backing);
		EXPECT_EQ(0u, backing_destroy_count);
		sp_value_release(copy);
		EXPECT_EQ(1u, backing_destroy_count);
	}
	EXPECT_EQ(1u, backing_destroy_count);
}

TEST(FlowMemory, DelegatedBackingKeepsOriginalPoolAlive)
{
	backing_destroy_count = 0;
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_required(1024, 8, &bytes));
	sp_memory_pool *first_pool = sp_memory_pool_create(bytes);
	sp_memory_pool *second_pool = sp_memory_pool_create(bytes);
	ASSERT_NE(nullptr, first_pool);
	ASSERT_NE(nullptr, second_pool);
	sp_memory_pool *previous = sp_memory_use(first_pool);
	auto *data = static_cast<uint64_t *>(malloc(sizeof(uint64_t)));
	ASSERT_NE(nullptr, data);
	*data = 77;
	sp_backing *backing = sp_backing_create(data, destroy_backing);
	ASSERT_NE(nullptr, backing);
	uint64_t payload = 3;
	const sp_type_memory memory = {sizeof(payload), alignof(uint64_t)};
	sp_value *event = sp_make_backed_object(&inline_type, &memory,
		&payload, backing);
	ASSERT_NE(nullptr, event);
	sp_memory_use(second_pool);
	const sp_value *copy = sp_value_copy_to_current_pool(event);
	ASSERT_NE(nullptr, copy);
	EXPECT_TRUE(sp_memory_owns_current(copy));
	EXPECT_TRUE(sp_memory_owns_current(sp_unsafe_get_backing_handle(
		copy, inline_type.name)));
	sp_value_release(event);
	sp_backing_release(backing);
	sp_memory_pool_release(first_pool);
	EXPECT_EQ(0u, backing_destroy_count);
	EXPECT_EQ(77u, *static_cast<const uint64_t *>(
		sp_unsafe_get_backing(copy, inline_type.name)));
	sp_value_release(copy);
	EXPECT_EQ(1u, backing_destroy_count);
	sp_memory_use(previous);
	sp_memory_pool_release(second_pool);
}

TEST(FlowMemory, DelegatedBackingKeepsDestructorModuleLoaded)
{
	void *module = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_LOCAL);
	ASSERT_NE(nullptr, module);
	auto destroy = reinterpret_cast<void (*)(void *)>(
		dlsym(module, "fixture_destroy_backing"));
	ASSERT_NE(nullptr, destroy);
	int destroyed = 0;
	sp_backing *backing = sp_backing_create(&destroyed, destroy);
	ASSERT_NE(nullptr, backing);
	uint64_t payload = 7;
	const sp_type_memory memory = {sizeof(payload), alignof(uint64_t)};
	sp_value *event = sp_make_backed_object(&inline_type, &memory,
		&payload, backing);
	ASSERT_NE(nullptr, event);
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_required(1024, 8, &bytes));
	{
		pool_scope scope(bytes);
		ASSERT_NE(nullptr, scope.pool);
		const sp_value *copy = sp_value_copy_to_current_pool(event);
		ASSERT_NE(nullptr, copy);
		sp_value_release(event);
		sp_backing_release(backing);
		ASSERT_EQ(0, dlclose(module));
		void *loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
		ASSERT_NE(nullptr, loaded);
		dlclose(loaded);
		EXPECT_EQ(0, destroyed);
		sp_value_release(copy);
		EXPECT_EQ(1, destroyed);
		loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
		ASSERT_NE(nullptr, loaded);
		dlclose(loaded);
	}
	void *loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
	EXPECT_EQ(nullptr, loaded);
	if (loaded)
		dlclose(loaded);
}

TEST(FlowMemory, ConcurrentFinalBackingReleasesDeferModuleUnloading)
{
	void *module = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_LOCAL);
	ASSERT_NE(nullptr, module);
	auto destroy = reinterpret_cast<void (*)(void *)>(
		dlsym(module, "fixture_destroy_backing"));
	ASSERT_NE(nullptr, destroy);
	sp_memory_pool *pool = sp_memory_pool_create_accounts(8192, 1);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 8192);
	ASSERT_NE(nullptr, account);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	constexpr size_t count = 8;
	int destroyed[count] = {};
	sp_backing *backings[count] = {};
	for (size_t i = 0; i < count; ++i) {
		sp_backing_lease *lease = sp_backing_lease_create(destroy);
		ASSERT_NE(nullptr, lease);
		sp_memory_account_bind_backing_leases(account, &lease, 1);
		backings[i] = sp_backing_create(&destroyed[i], destroy);
		ASSERT_NE(nullptr, backings[i]);
		sp_backing_lease_release(lease);
	}
	sp_memory_account_bind_backing_leases(account, nullptr, 0);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	ASSERT_EQ(0, dlclose(module));
	std::vector<std::thread> threads;
	for (sp_backing *backing : backings) {
		threads.emplace_back([pool, backing] {
			sp_memory_pool *old_pool = sp_memory_use(pool);
			sp_backing_release(backing);
			sp_memory_use(old_pool);
		});
	}
	for (auto &thread : threads)
		thread.join();
	for (int result : destroyed)
		EXPECT_EQ(1, result);
	void *loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
	ASSERT_NE(nullptr, loaded);
	dlclose(loaded);
	sp_memory_pool_release(pool);
	loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
	EXPECT_EQ(nullptr, loaded);
	if (loaded)
		dlclose(loaded);
}

TEST(FlowMemory, RegisteredDestructorLeasePinsModuleUntilLastBacking)
{
	void *module = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_LOCAL);
	ASSERT_NE(nullptr, module);
	auto destroy = reinterpret_cast<void (*)(void *)>(
		dlsym(module, "fixture_destroy_backing"));
	ASSERT_NE(nullptr, destroy);
	sp_backing_lease *lease = sp_backing_lease_create(destroy);
	ASSERT_NE(nullptr, lease);
	sp_memory_pool *pool = sp_memory_pool_create_accounts(4096, 1);
	ASSERT_NE(nullptr, pool);
	sp_memory_account *account = sp_memory_account_at(pool, 0, 4096);
	ASSERT_NE(nullptr, account);
	sp_memory_account_bind_backing_leases(account, &lease, 1);
	sp_memory_pool *previous = sp_memory_use(pool);
	sp_memory_account *old = sp_memory_use_account(account);
	int first_destroyed = 0;
	int second_destroyed = 0;
	sp_backing *first = sp_backing_create(&first_destroyed, destroy);
	sp_backing *second = sp_backing_create(&second_destroyed, destroy);
	ASSERT_NE(nullptr, first);
	ASSERT_NE(nullptr, second);
	ASSERT_EQ(0, dlclose(module));
	sp_backing_release(first);
	EXPECT_EQ(1, first_destroyed);
	void *loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
	ASSERT_NE(nullptr, loaded);
	dlclose(loaded);
	sp_memory_account_bind_backing_leases(account, nullptr, 0);
	sp_memory_use_account(old);
	sp_memory_use(previous);
	sp_memory_pool_release(pool);
	sp_backing_lease_release(lease);
	loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
	ASSERT_NE(nullptr, loaded);
	dlclose(loaded);
	sp_backing_release(second);
	EXPECT_EQ(1, second_destroyed);
	loaded = dlopen(TYPE_MODULE, RTLD_NOW | RTLD_NOLOAD);
	EXPECT_EQ(nullptr, loaded);
	if (loaded)
		dlclose(loaded);
}

TEST(FlowMemory, FailedBackingRehomeReleasesItsDelegate)
{
	backing_destroy_count = 0;
	auto *data = static_cast<uint64_t *>(malloc(sizeof(uint64_t)));
	ASSERT_NE(nullptr, data);
	sp_backing *backing = sp_backing_create(data, destroy_backing);
	ASSERT_NE(nullptr, backing);
	uint64_t payload = 7;
	const sp_type_memory memory = {sizeof(payload), alignof(uint64_t)};
	sp_value *event = sp_make_backed_object(&inline_type, &memory,
		&payload, backing);
	ASSERT_NE(nullptr, event);
	size_t capacity = 0;
	ASSERT_TRUE(sp_memory_reservation(sp_backing_allocation_size(), 1,
		&capacity));
	{
		pool_scope scope(capacity);
		ASSERT_NE(nullptr, scope.pool);
		EXPECT_EQ(nullptr, sp_value_copy_to_current_pool(event));
	}
	sp_value_release(event);
	sp_backing_release(backing);
	EXPECT_EQ(1u, backing_destroy_count);
}

TEST(FlowMemory, ForeignBackedEventCanUseCurrentPoolBacking)
{
	backing_destroy_count = 0;
	size_t bytes = 0;
	ASSERT_TRUE(sp_memory_required(1024, 8, &bytes));
	{
		pool_scope scope(bytes);
		auto *data = static_cast<uint64_t *>(malloc(sizeof(uint64_t)));
		ASSERT_NE(nullptr, data);
		*data = 123;
		sp_backing *backing = sp_backing_create(data, destroy_backing);
		ASSERT_NE(nullptr, backing);
		uint64_t payload = 9;
		const sp_type_memory memory = {sizeof(payload),
		                               alignof(uint64_t)};
		sp_memory_pool *pool = sp_memory_use(nullptr);
		sp_value *foreign = sp_make_backed_object(&inline_type, &memory,
			&payload, backing);
		sp_memory_use(pool);
		ASSERT_NE(nullptr, foreign);
		const sp_value *copy = sp_value_copy_to_current_pool(foreign);
		ASSERT_NE(nullptr, copy);
		EXPECT_NE(foreign, copy);
		EXPECT_TRUE(sp_memory_owns_current(copy));
		EXPECT_EQ(data, sp_unsafe_get_backing(copy, inline_type.name));
		sp_value_release(foreign);
		sp_backing_release(backing);
		EXPECT_EQ(0u, backing_destroy_count);
		sp_value_release(copy);
		EXPECT_EQ(1u, backing_destroy_count);
	}
}

TEST(FlowMemory, DatagramPlannerReportsProtocolLimit)
{
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	size_t checked = 0;
	for (size_t i = 0; i < registry.count; ++i) {
		const sp_action *action = registry.actions[i];
		if (strcmp(action->name, "udp.receive") &&
			strcmp(action->name, "multicast.receive"))
			continue;
		sp_plan_memory plan =
		        sp_registry_memory_plan(&registry, action);
		ASSERT_NE(nullptr, plan);
		sp_value_bound output = {};
		sp_action_memory memory = {};
		ASSERT_EQ(SP_OK, plan({}, nullptr, nullptr, 0, nullptr,
			&output, 1, &memory, &diagnostic));
		EXPECT_TRUE(output.bounded);
		EXPECT_EQ(65507u, output.bytes);
		EXPECT_EQ(0u, memory.persistent_bytes);
		size_t count = 0;
		const sp_allocation_class *classes =
		        sp_registry_allocation_classes(&registry, action,
		                                       &count);
		ASSERT_EQ(2u, count);
		ASSERT_NE(nullptr, classes);
		EXPECT_EQ(1u, classes[0].persistent_count);
		EXPECT_EQ(SP_ALLOCATION_CLASS_OUTPUT, classes[1].size);
		EXPECT_EQ(1u, classes[1].per_event_count);
		EXPECT_TRUE(sp_registry_class_outputs(&registry, action));
		EXPECT_TRUE(sp_registry_class_allocations(&registry, action));
		++checked;
	}
	EXPECT_EQ(2u, checked);
	sp_registry_destroy(&registry);
}

TEST(FlowMemory, DatagramSourcesReserveProtocolSizedClasses)
{
	static const char *const projects[] = {
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
		{"id":"source","action":"udp.receive",
		 "settings":{"address":"127.0.0.1","port":12345}}]}})",
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
		{"id":"source","action":"multicast.receive",
		 "settings":{"group":"239.1.2.3","port":12345}}]}})"};
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	for (const char *project : projects) {
		sp_graph *graph = nullptr;
		ASSERT_EQ(SP_OK, sp_compile(&registry, project, strlen(project),
			&graph, &diagnostic)) << diagnostic.text;
		EXPECT_LT(sp_graph_memory_bytes(graph), 1024u * 1024u);
		sp_graph_destroy(graph);
	}
	sp_registry_destroy(&registry);
}

TEST(FlowMemory, VmfDecoderCacheUsesTheDeclaredLayoutCount)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(&program.registry, true,
		&program.diag));
	ASSERT_EQ(SP_OK, sp_registry_load(&program.registry, VMF_MODULE,
		&program.diag)) << program.diag.text;
	size_t last_cache = 0;
	for (const char *layout : {"", "layout[1]", "layout[]"}) {
		const char *name = *layout ? "vmf.decode-pdu" :
			"vmf.inspect-envelope";
		const sp_action *action = nullptr;
		for (size_t i = 0; i < program.registry.count; ++i)
			if (!strcmp(name, program.registry.actions[i]->name))
				action = program.registry.actions[i];
		ASSERT_NE(nullptr, action);
		auto plan = sp_registry_memory_plan(&program.registry, action);
		ASSERT_NE(nullptr, plan);
		const char *types[] = {layout, "octets"};
		size_t cache = 0;
		for (size_t limit : {1048576u, 8388608u}) {
			std::string settings = R"({"profile":"C",)"
				R"("max_working_bytes":)" +
				std::to_string(limit) + "}";
			size_t sizes[SP_ALLOCATION_CLASS_LIMIT] = {};
			sp_buffer_plan context = {};
			context.output_count = 1;
			context.input_count = action->input_count;
			context.classes = sp_registry_allocation_classes(
				&program.registry, action,
				&context.class_count);
			ASSERT_LE(context.class_count, SP_COUNT(sizes));
			context.class_sizes = sizes;
			sp_action_memory memory = {};
			sp_value_bound output = {}, inputs[2] = {};
			auto *old = sp_use_buffer_plan(&context);
			auto status = plan({settings.data(), settings.size()},
				*layout ? types : types + 1, inputs,
				context.input_count, nullptr, &output, 1,
				&memory, &program.diag);
			sp_use_buffer_plan(old);
			ASSERT_EQ(SP_OK, status) << program.diag.text;
			EXPECT_FALSE(context.invalid);
			if (cache)
				EXPECT_EQ(cache, sizes[3]);
			cache = sizes[3];
			if (*layout)
				EXPECT_EQ(limit, sizes[4]);
			else
				EXPECT_LT(sizes[4], limit);
		}
		EXPECT_GT(cache, last_cache);
		last_cache = cache;
	}
}

TEST(FlowMemory, IoSinksReserveBoundedClasses)
{
	static const char *const projects[] = {
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
		{"id":"source","action":"udp.receive",
		 "settings":{"address":"127.0.0.1","port":12345}},
		{"id":"sink","action":"udp.send",
		 "settings":{"address":"127.0.0.1","port":12346},
		 "inputs":{"data":{"node":"source","output":"data"}}}]}})",
		R"({"format":"stream-pipeline/3","records":{},"pipelines":{},
		"event_queue_capacity":1,"entry":{"name":"main","nodes":[
		{"id":"source","action":"udp.receive",
		 "settings":{"address":"127.0.0.1","port":12345}},
		{"id":"sink","action":"file.write",
		 "settings":{"path":"/tmp/stream-pipeline-test"},
		 "inputs":{"data":{"node":"source","output":"data"}}}]}})"};
	sp_registry registry = {};
	sp_diagnostic diagnostic = {};
	ASSERT_EQ(SP_OK, sp_registry_init(&registry, false, &diagnostic));
	size_t checked = 0;
	for (size_t i = 0; i < registry.count; ++i) {
		const sp_action *action = registry.actions[i];
		if (strcmp(action->name, "udp.send") &&
			strcmp(action->name, "file.write"))
			continue;
		EXPECT_NE(nullptr, sp_registry_memory_plan(&registry, action));
		EXPECT_TRUE(sp_registry_class_allocations(&registry, action));
		++checked;
	}
	EXPECT_EQ(2u, checked);
	for (const char *project : projects) {
		sp_graph *graph = nullptr;
		ASSERT_EQ(SP_OK, sp_compile(&registry, project, strlen(project),
			&graph, &diagnostic)) << diagnostic.text;
		EXPECT_LT(sp_graph_memory_bytes(graph), 1024u * 1024u);
		sp_graph_destroy(graph);
	}
	sp_registry_destroy(&registry);
}

static sp_status add_unbounded(const sp_host_v3 *host)
{
	static const sp_action action = {"test.unbounded", "Unbounded",
		nullptr, 0, nullptr, 0, nullptr, 0, 0, before_open, nullptr,
		nothing, nullptr};
	return host->add_action(host->context, &action);
}

static sp_status plan_oversized(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t count, sp_action_memory *memory,
	sp_diagnostic *)
{
	if (count != 1)
		return SP_ERROR;
	*memory = {};
	outputs[0] = {true, SIZE_MAX};
	return SP_OK;
}

static sp_status add_oversized(const sp_host_v5 *host)
{
	static const sp_port output = {
		"value", "text[1048576][1048576][1048576]", 0};
	static const sp_action action = {"test.oversized", "Oversized",
		nullptr, 0, &output, 1, nullptr, 0, 0, before_open, nullptr,
		nothing, nullptr};
	static const sp_action_memory memory = {};
	static const sp_allocation_class classes[] = {
		{SP_ALLOCATION_CLASS_OUTPUT, 0, 1}};
	if (host->add_action(host->context, &action) != SP_OK ||
	    host->add_action_memory(host->context, &action, &memory) != SP_OK ||
	    host->add_memory_plan(host->context, &action, plan_oversized) !=
	            SP_OK ||
	    host->add_allocation_classes(host->context, &action, classes, 1) !=
	            SP_OK ||
	    host->require_class_outputs(host->context, &action) != SP_OK)
		return SP_ERROR;
	return host->require_class_allocations(host->context, &action);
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
			 "settings":{"path":"/unopened","max_bytes":1}},
			{"id":"bad","action":"test.unbounded"}
		]}
	})"));
	EXPECT_NE(nullptr, strstr(program.diag.text,
		"requires a v5 finite memory plan")) << program.diag.text;
	EXPECT_EQ(0u, prepares);
}

TEST(FlowMemory, CompileRejectsExactShapeOverflowBeforePrepare)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(
				 &program.registry, false, &program.diag));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(
		&program.registry, add_oversized, &program.diag));
	prepares = 0;
	EXPECT_EQ(SP_ERROR, program.compile(R"({
		"format":"stream-pipeline/3",
		"records":{},"pipelines":{},
		"entry":{"name":"run","nodes":[
			{"id":"input","action":"file.read",
			 "settings":{"path":"/unopened","max_bytes":1}},
			{"id":"huge","action":"test.oversized"}
		]}
	})"));
	EXPECT_NE(nullptr, strstr(program.diag.text,
		"allocation class exceeds limits")) << program.diag.text;
	EXPECT_EQ(0u, prepares);
}

TEST(FlowMemory, CompilesRecursiveArgumentsWithConcreteTupleShape)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(
		&program.registry, false, &program.diag));
	EXPECT_EQ(SP_OK, program.compile(R"({
		"format":"stream-pipeline/3",
		"records":{},
		"pipelines":{"walk":{
			"inputs":{"items":{"type":"u64[N]"},
				  "acc":{"type":"tuple<u64,text>"}},
			"result":{"type":"tuple<u64,text>"},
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
			 "settings":{"path":"/unopened","max_bytes":1}}
		]}
	})")) << program.diag.text;
}

static sp_status prepare_probe(void **state, sp_settings,
	const sp_value *const *, size_t, sp_diagnostic *)
{
	*state = sp_allocate_class(0, 1);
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
	const sp_value *value = sp_make_u64_class(42, 1);
	if (!value)
		return SP_ERROR;
	sp_status status = sp_event_push(writer, permit, &value, 1);
	sp_value_release(value);
	return status == SP_OK ? SP_END : status;
}

static sp_status plan_probe(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t count, sp_action_memory *memory,
	sp_diagnostic *)
{
	if (count != 1)
		return SP_ERROR;
	*memory = {};
	outputs[0] = {true, 0};
	return SP_OK;
}

static sp_status add_probe(const sp_host_v5 *host)
{
	static const sp_port output = {"value", "u64", 0};
	static const sp_producer probe = {
		{"test.pool", "Pool probe", nullptr, 0, &output, 1, nullptr, 0,
			SP_SOURCE, prepare_probe, probe_open, nullptr,
			sp_deallocate},
		probe_poll, nullptr};
	static const sp_allocation_class classes[] = {
		{1, 1, 0}, {sp_value_allocation_size(0), 0, 1}};
	sp_action_memory memory = {};
	if (!sp_memory_required(1, 1, &memory.persistent_bytes) ||
		host->add_producer(host->context, &probe) != SP_OK)
		return SP_ERROR;
	return host->add_action_memory(host->context, &probe.action, &memory) ==
	                               SP_OK &&
	                       host->add_memory_plan(host->context,
	                                             &probe.action,
	                                             plan_probe) == SP_OK &&
	                       host->add_allocation_classes(
	                               host->context, &probe.action, classes,
	                               2) == SP_OK &&
	                       host->require_class_outputs(
	                               host->context, &probe.action) == SP_OK
	               ? host->require_class_allocations(host->context,
	                                                 &probe.action)
	               : SP_ERROR;
}

TEST(FlowMemory, OpenAndDispatchUseTheCompiledPool)
{
	program_scope program;
	ASSERT_EQ(SP_OK, sp_registry_init(
		&program.registry, false, &program.diag));
	ASSERT_EQ(SP_OK, sp_registry_register_v5(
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
	ASSERT_EQ(SP_OK, sp_registry_register_v5(
		&program.registry, add_probe, &program.diag));
	ASSERT_EQ(SP_OK, program.compile(project)) << program.diag.text;
	size_t bytes = sp_graph_memory_bytes(program.graph);
	EXPECT_GT(bytes, 0u);
	ASSERT_EQ(SP_OK, sp_graph_open(program.graph, &program.diag));
	EXPECT_EQ(bytes, sp_graph_memory_bytes(program.graph));
}

}
