#include "memory.h"

#include <stream_pipeline/plugin.h>

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct memory_class;

struct alignas(max_align_t) memory_block {
	sp_memory_pool *pool;
	sp_memory_account *account;
	memory_class *slot_class;
	memory_block *next;
	memory_block *previous;
	size_t capacity;
	size_t used;
	size_t charge;
};

struct alignas(max_align_t) sp_memory_account {
	sp_memory_pool *pool;
	size_t limit;
	size_t used;
	sp_backing_lease *const *leases;
	size_t lease_count;
	bool class_only;
	uint64_t buffered_outputs;
};

struct alignas(max_align_t) memory_class {
	sp_memory_account *account;
	size_t index;
	size_t size;
	memory_block *free;
	char *shared_start;
	size_t shared_count;
};

struct alignas(max_align_t) sp_memory_pool {
	pthread_mutex_t mutex;
	memory_block *first_free;
	memory_block *first_shared_live;
	size_t references;
	size_t account_count;
	size_t class_count;
	size_t arena_size;
	size_t reserved;
	uint8_t *buffer;
	size_t buffer_capacity;
	size_t buffer_storage;
	size_t buffered_bytes;
	sp_buffer_region *regions;
	sp_buffer_region *writer;
	bool buffer_draining;
};

static thread_local sp_memory_pool *current_pool;
static thread_local sp_memory_account *current_account;
static thread_local sp_memory_account *buffer_callback;
static thread_local sp_memory_linear current_linear;

static constexpr size_t alignment = alignof(max_align_t);

sp_memory_linear sp_memory_begin_linear(sp_memory_pool *pool)
{
	sp_memory_linear previous = current_linear;
	void *first = pool ? reinterpret_cast<sp_memory_account *>(pool + 1) +
		pool->account_count : nullptr;
	current_linear = {pool, first};
	return previous;
}

void sp_memory_restore_linear(sp_memory_linear previous)
{
	current_linear = previous;
}

static size_t aligned_size(size_t size)
{
	if (!size)
		size = 1;
	if (size > SIZE_MAX - (alignment - 1))
		return 0;
	return (size + alignment - 1) & ~(alignment - 1);
}

bool sp_memory_required(size_t bytes, size_t allocations, size_t *required)
{
	constexpr size_t overhead = sizeof(memory_block) + alignment - 1;
	size_t rounded = bytes ? aligned_size(bytes) : 0;
	if (!required || (bytes && !rounded) ||
		allocations > (SIZE_MAX - rounded) / overhead)
		return false;
	size_t capacity = rounded + allocations * overhead;
	size_t result = capacity ? aligned_size(capacity) : 0;
	if (capacity && !result)
		return false;
	*required = result;
	return true;
}

size_t sp_memory_class_stride(size_t size)
{
	size_t aligned = aligned_size(size);
	if (!aligned || aligned > SIZE_MAX - sizeof(memory_block))
		return 0;
	return aligned + sizeof(memory_block);
}

bool sp_memory_reservation(size_t size, size_t count, size_t *total)
{
	if (!count)
		return true;
	size_t stride = sp_memory_class_stride(size);
	if (!stride || count > (SIZE_MAX - *total) / stride)
		return false;
	*total += count * stride;
	return true;
}

sp_memory_pool *sp_memory_pool_create(size_t bytes)
{
	return sp_memory_pool_create_accounts(bytes, 0);
}

sp_memory_pool *sp_memory_pool_create_accounts(size_t bytes, size_t count)
{
	return sp_memory_pool_create_classes(bytes, count, nullptr, 0);
}

sp_memory_pool *sp_memory_pool_create_classes(size_t bytes, size_t accounts,
	const sp_memory_class_layout *classes, size_t count, size_t buffer_bytes)
{
	bytes &= ~(alignment - 1);
	if (bytes < sizeof(memory_block) + alignment ||
		bytes > SIZE_MAX - sizeof(sp_memory_pool) ||
		accounts > (SIZE_MAX - sizeof(sp_memory_pool) - bytes) /
			sizeof(sp_memory_account) || (count && !classes))
		return nullptr;
	size_t accounts_size = accounts * sizeof(sp_memory_account);
	size_t total = sizeof(sp_memory_pool) + accounts_size + bytes;
	if (count > (SIZE_MAX - total) / sizeof(memory_class))
		return nullptr;
	total += count * sizeof(memory_class);
	size_t buffer_storage = buffer_bytes;
	size_t shared_bytes = 0;
	for (size_t i = 0; i < count; ++i) {
		const auto &layout = classes[i];
		size_t stride = sp_memory_class_stride(layout.size);
		if (layout.account_index >= accounts || !stride)
			return nullptr;
		if (layout.shared_offset_plus_one) {
			size_t offset = layout.shared_offset_plus_one - 1;
			if (offset % alignment || !layout.count ||
			    layout.count > (SIZE_MAX - offset) / stride)
				return nullptr;
			size_t end = offset + layout.count * stride;
			if (end > shared_bytes)
				shared_bytes = end;
		} else {
			if (layout.count > (SIZE_MAX - total) / stride)
				return nullptr;
			total += layout.count * stride;
		}
		/* Text spans require a trailing NUL outside their byte length.
		 * Each simultaneous builder requires a class slot. */
		if (buffer_bytes &&
		    classes[i].size >= sp_buffer_value_allocation_size()) {
			if (classes[i].count > SIZE_MAX - buffer_storage)
				return nullptr;
			buffer_storage += classes[i].count;
		}
	}
	if (shared_bytes > SIZE_MAX - total)
		return nullptr;
	total += shared_bytes;
	if (buffer_storage > SIZE_MAX - total)
		return nullptr;
	total += buffer_storage;
	auto *pool = static_cast<sp_memory_pool *>(
		malloc(total));
	if (!pool)
		return nullptr;
	if (pthread_mutex_init(&pool->mutex, nullptr)) {
		free(pool);
		return nullptr;
	}
	pool->references = 1;
	pool->account_count = accounts;
	pool->class_count = count;
	pool->arena_size = bytes;
	pool->reserved = total;
	pool->first_shared_live = nullptr;
	pool->buffer_capacity = buffer_bytes;
	pool->buffer_storage = buffer_storage;
	pool->buffered_bytes = 0;
	pool->regions = nullptr;
	pool->writer = nullptr;
	pool->buffer_draining = false;
	if (accounts_size)
		memset(pool + 1, 0, accounts_size);
	auto *first = reinterpret_cast<memory_block *>(
		reinterpret_cast<char *>(pool + 1) + accounts_size);
	*first = {pool, nullptr, nullptr, nullptr, nullptr,
		bytes - sizeof(*first), 0, 0};
	pool->first_free = first;
	auto *slot_classes = reinterpret_cast<memory_class *>(
		reinterpret_cast<char *>(first) + bytes);
	char *shared = reinterpret_cast<char *>(slot_classes + count);
	char *next_slot = shared + shared_bytes;
	for (size_t i = 0; i < count; ++i) {
		const auto &layout = classes[i];
		auto *account =
		        reinterpret_cast<sp_memory_account *>(pool + 1) +
		        layout.account_index;
		memory_class *slot_class = slot_classes + i;
		*slot_class = {account, layout.class_index, layout.size};
		if (layout.shared_offset_plus_one) {
			slot_class->shared_start =
				shared + (layout.shared_offset_plus_one - 1);
			slot_class->shared_count = layout.count;
			continue;
		}
		size_t capacity = aligned_size(layout.size);
		for (size_t j = 0; j < layout.count; ++j) {
			auto *slot =
			        reinterpret_cast<memory_block *>(next_slot);
			*slot = {pool, nullptr, slot_class, slot_class->free,
				nullptr, capacity, 0, 0};
			slot_class->free = slot;
			next_slot += sizeof(memory_block) + capacity;
		}
	}
	pool->buffer = buffer_bytes ?
		reinterpret_cast<uint8_t *>(next_slot) : nullptr;
	return pool;
}

size_t sp_memory_pool_reserved(const sp_memory_pool *pool)
{
	return pool ? pool->reserved : 0;
}

size_t sp_memory_pool_control_size()
{
	return sizeof(sp_memory_pool);
}

size_t sp_memory_live_allocations(sp_memory_pool *pool)
{
	if (!pool)
		return 0;
	pthread_mutex_lock(&pool->mutex);
	size_t count = pool->references - 1;
	pthread_mutex_unlock(&pool->mutex);
	return count;
}

sp_memory_account *sp_memory_account_at(sp_memory_pool *pool, size_t index,
	size_t limit)
{
	if (!pool || index >= pool->account_count)
		return nullptr;
	auto *account = reinterpret_cast<sp_memory_account *>(pool + 1) + index;
	*account = {pool, limit, 0, nullptr, 0, false, 0};
	return account;
}

void sp_memory_account_require_classes(sp_memory_account *account)
{
	if (account)
		account->class_only = true;
}

void sp_memory_account_allow_buffer(sp_memory_account *account,
	uint64_t buffered_byte_outputs)
{
	if (account)
		account->buffered_outputs = buffered_byte_outputs;
}

bool sp_output_is_buffered(size_t port)
{
	return port < 64 && current_account && current_pool &&
		current_account->pool == current_pool &&
		(current_account->buffered_outputs & (UINT64_C(1) << port));
}

size_t sp_internal_output_buffer_capacity(size_t port)
{
	return sp_output_is_buffered(port) ? current_pool->buffer_capacity : 0;
}

bool sp_memory_buffer_enabled()
{
	return current_pool && current_pool->buffer && current_account &&
		current_account->pool == current_pool &&
		current_account == buffer_callback &&
		current_account->buffered_outputs;
}

sp_memory_account *sp_memory_buffer_callback(sp_memory_account *account)
{
	sp_memory_account *previous = buffer_callback;
	buffer_callback = account;
	return previous;
}

void sp_memory_buffer_end_root(sp_memory_pool *pool)
{
	if (!pool || !pool->buffer)
		return;
	pthread_mutex_lock(&pool->mutex);
	pool->buffer_draining = pool->regions != nullptr;
	pthread_mutex_unlock(&pool->mutex);
}

bool sp_memory_buffer_draining(sp_memory_pool *pool)
{
	if (!pool || !pool->buffer)
		return false;
	pthread_mutex_lock(&pool->mutex);
	bool draining = pool->buffer_draining;
	pthread_mutex_unlock(&pool->mutex);
	return draining;
}

bool sp_memory_previous_root_owns_buffer()
{
	return sp_memory_buffer_draining(current_pool);
}

/* Only the flow thread changes the unfinished writer. Published regions
 * may be released on any thread and share the pool's existing mutex. */
sp_buffer_region *sp_memory_unfinished_buffer(sp_memory_pool *pool)
{
	return pool ? pool->writer : nullptr;
}

sp_memory_account *sp_memory_buffer_writer(sp_memory_pool *pool)
{
	return pool && pool->writer ? pool->writer->account : nullptr;
}

sp_buffer_region *sp_memory_current_writer()
{
	return sp_memory_unfinished_buffer(current_pool);
}

bool sp_memory_buffer_active(const sp_buffer_region *region)
{
	return region && current_pool && current_pool->writer == region &&
		current_account == region->account &&
		current_account == buffer_callback;
}

size_t sp_memory_buffer_capacity(const sp_buffer_region *region)
{
	return region->pool->buffer_capacity;
}

bool sp_memory_buffer_begin(sp_buffer_region *region)
{
	if (!sp_memory_buffer_enabled() || current_pool->writer)
		return false;
	sp_memory_pool *pool = current_pool;
	pthread_mutex_lock(&pool->mutex);
	uint8_t *start = pool->buffer;
	uint8_t *best = nullptr;
	size_t largest = 0;
	sp_buffer_region *before = nullptr;
	sp_buffer_region *previous = nullptr;
	for (sp_buffer_region *next = pool->regions;; next = next->next) {
		uint8_t *end = next ? next->data :
			pool->buffer + pool->buffer_storage;
		size_t gap = end - start;
		if (gap > largest) {
			largest = gap;
			best = start;
			before = previous;
		}
		if (!next)
			break;
		previous = next;
		start = next->data + next->size + 1;
	}
	if (best) {
		sp_buffer_region **link = before ? &before->next :
			&pool->regions;
		*region = {pool, current_account, before, *link, best, 0};
		if (region->next)
			region->next->previous = region;
		*link = region;
		pool->writer = region;
	}
	pthread_mutex_unlock(&pool->mutex);
	return best != nullptr;
}

size_t sp_memory_buffer_room(const sp_buffer_region *region)
{
	sp_memory_pool *pool = region->pool;
	pthread_mutex_lock(&pool->mutex);
	uint8_t *end = region->next ? region->next->data :
		pool->buffer + pool->buffer_storage;
	size_t contiguous = end - (region->data + region->size + 1);
	size_t budget = pool->buffer_capacity - pool->buffered_bytes;
	pthread_mutex_unlock(&pool->mutex);
	return contiguous < budget ? contiguous : budget;
}

void sp_memory_buffer_commit(sp_buffer_region *region, size_t used)
{
	sp_memory_pool *pool = region->pool;
	pthread_mutex_lock(&pool->mutex);
	region->size += used;
	pool->buffered_bytes += used;
	pthread_mutex_unlock(&pool->mutex);
}

void sp_memory_buffer_finish(sp_buffer_region *region)
{
	region->data[region->size] = 0;
	region->pool->writer = nullptr;
}

void sp_memory_buffer_release(sp_buffer_region *region)
{
	sp_memory_pool *pool = region->pool;
	pthread_mutex_lock(&pool->mutex);
	if (region->previous)
		region->previous->next = region->next;
	else
		pool->regions = region->next;
	if (region->next)
		region->next->previous = region->previous;
	pool->buffered_bytes -= region->size;
	if (!pool->regions)
		pool->buffer_draining = false;
	pthread_mutex_unlock(&pool->mutex);
}

void sp_memory_account_bind_backing_leases(sp_memory_account *account,
	sp_backing_lease *const *leases, size_t count)
{
	if (account) {
		account->leases = leases;
		account->lease_count = count;
	}
}

sp_backing_lease *sp_memory_find_backing_lease(void (*destroy)(void *),
	bool *account_active)
{
	sp_memory_account *account = current_account;
	bool active = account && current_pool && account->pool == current_pool;
	if (account_active)
		*account_active = active;
	if (!active)
		return nullptr;
	for (size_t i = 0; i < account->lease_count; ++i)
		if (sp_backing_lease_matches(account->leases[i], destroy))
			return account->leases[i];
	return nullptr;
}

sp_memory_account *sp_memory_use_account(sp_memory_account *account)
{
	sp_memory_account *previous = current_account;
	current_account = account;
	return previous;
}

static void release_pool_reference(sp_memory_pool *pool)
{
	bool last = --pool->references == 0;
	pthread_mutex_unlock(&pool->mutex);
	if (last) {
		pthread_mutex_destroy(&pool->mutex);
		free(pool);
	}
}

void sp_memory_pool_release(sp_memory_pool *pool)
{
	if (!pool)
		return;
	pthread_mutex_lock(&pool->mutex);
	release_pool_reference(pool);
	if (!sp_memory_has_current())
		sp_backing_leases_drain();
}

sp_memory_pool *sp_memory_use(sp_memory_pool *pool)
{
	sp_memory_pool *previous = current_pool;
	current_pool = pool;
	return previous;
}

bool sp_memory_has_current()
{
	return current_pool != nullptr;
}

bool sp_memory_owns_current(const void *data)
{
	if (!data || !current_pool)
		return false;
	const auto *block = static_cast<const memory_block *>(data) - 1;
	return block->pool == current_pool;
}

bool sp_memory_is_account_class(const void *data,
	const sp_memory_account *account)
{
	if (!data || !account)
		return false;
	const auto *block = static_cast<const memory_block *>(data) - 1;
	return block->slot_class && block->account == account;
}

static memory_block *allocate_block(sp_memory_pool *pool, size_t size,
	sp_memory_account *account)
{
	size_t capacity = aligned_size(size);
	if (!capacity || capacity > SIZE_MAX - sizeof(memory_block))
		return nullptr;
	if (!pool) {
		auto *block = static_cast<memory_block *>(
			malloc(sizeof(memory_block) + capacity));
		if (block)
			*block = {nullptr, nullptr, nullptr, nullptr, nullptr,
				capacity, size, 0};
		return block;
	}
	pthread_mutex_lock(&pool->mutex);
	size_t charge = sizeof(memory_block) + capacity;
	if (account && (account->pool != pool ||
		charge > account->limit - account->used)) {
		pthread_mutex_unlock(&pool->mutex);
		return nullptr;
	}
	const bool linear = current_linear.pool == pool && !account;
	auto *block = linear ? static_cast<memory_block *>(current_linear.next)
	                     : pool->first_free;
	for (; block; block = block->next)
		if (!block->used && block->capacity >= capacity)
			break;
	if (block) {
		size_t remaining = block->capacity - capacity;
		if (remaining >= sizeof(memory_block) + alignment) {
			auto *next = reinterpret_cast<memory_block *>(
				reinterpret_cast<char *>(block + 1) + capacity);
			*next = {pool, nullptr, nullptr, block->next, block,
				remaining - sizeof(*next), 0, 0};
			if (next->next)
				next->next->previous = next;
			block->next = next;
			block->capacity = capacity;
		}
		block->used = size;
		block->account = account;
		block->charge = account ? charge : 0;
		if (account)
			account->used += charge;
		++pool->references;
		if (pool->first_free == block) {
			pool->first_free = block->next;
			while (pool->first_free && pool->first_free->used)
				pool->first_free = pool->first_free->next;
		}
	}
	if (linear)
		current_linear.next = block ? block->next : nullptr;
	pthread_mutex_unlock(&pool->mutex);
	return block;
}

void *sp_allocate(size_t size)
{
	if (current_pool && current_account && current_account->class_only)
		return nullptr;
	memory_block *block = allocate_block(current_pool, size ? size : 1,
		current_pool ? current_account : nullptr);
	return block ? block + 1 : nullptr;
}

static memory_class *find_class(sp_memory_pool *pool,
	sp_memory_account *account, size_t index)
{
	if (!pool || !account || account->pool != pool)
		return nullptr;
	auto *classes = reinterpret_cast<memory_class *>(
		reinterpret_cast<char *>(pool + 1) +
		pool->account_count * sizeof(sp_memory_account) +
		pool->arena_size);
	for (size_t i = 0; i < pool->class_count; ++i)
		if (classes[i].account == account && classes[i].index == index)
			return classes + i;
	return nullptr;
}

bool sp_memory_has_class(size_t index)
{
	return find_class(current_pool, current_account, index) != nullptr;
}

/* Headers of overlapping classes can occupy different addresses. Only
 * initialize a header once its entire planned slot is free. The sorted
 * live list also protects values retained past a declared lifetime. */
static memory_block *take_shared_slot(sp_memory_pool *pool,
	memory_class *slot_class, size_t stride)
{
	char *candidate = slot_class->shared_start;
	size_t remaining = slot_class->shared_count;
	memory_block *previous = nullptr;
	memory_block *next = pool->first_shared_live;
	for (; next; previous = next, next = next->next) {
		if (candidate + stride <= reinterpret_cast<char *>(next))
			break;
		char *end = reinterpret_cast<char *>(next + 1) + next->capacity;
		if (end <= candidate)
			continue;
		size_t length = static_cast<size_t>(end - candidate);
		size_t occupied = 1 + (length - 1) / stride;
		if (occupied >= remaining)
			return nullptr;
		candidate += occupied * stride;
		remaining -= occupied;
	}
	auto *block = reinterpret_cast<memory_block *>(candidate);
	*block = {pool, nullptr, slot_class, next, previous,
		stride - sizeof(memory_block), 0, 0};
	if (previous)
		previous->next = block;
	else
		pool->first_shared_live = block;
	if (next)
		next->previous = block;
	return block;
}

void *sp_allocate_class(size_t index, size_t size)
{
	sp_memory_pool *pool = current_pool;
	sp_memory_account *account = current_account;
	memory_class *slot_class = find_class(pool, account, index);
	if (!slot_class || size > slot_class->size)
		return nullptr;
	size_t charge = sp_memory_class_stride(slot_class->size);
	pthread_mutex_lock(&pool->mutex);
	memory_block *block = nullptr;
	if (charge <= account->limit - account->used) {
		if (slot_class->shared_start) {
			block = take_shared_slot(pool, slot_class, charge);
		} else if (slot_class->free) {
			block = slot_class->free;
			slot_class->free = block->next;
			block->next = nullptr;
		}
	}
	if (!block) {
		pthread_mutex_unlock(&pool->mutex);
		return nullptr;
	}
	block->account = account;
	block->used = size ? size : 1;
	block->charge = charge;
	account->used += block->charge;
	++pool->references;
	pthread_mutex_unlock(&pool->mutex);
	return block + 1;
}

void *sp_allocate_zeroed(size_t count, size_t size)
{
	if (size && count > SIZE_MAX / size)
		return nullptr;
	size_t total = count * size;
	void *data = sp_allocate(total);
	if (data)
		memset(data, 0, total);
	return data;
}

static void merge_after(memory_block *block)
{
	memory_block *next = block->next;
	if (!next || next->used)
		return;
	if (block->pool->first_free == next)
		block->pool->first_free = block;
	block->capacity += sizeof(*next) + next->capacity;
	block->next = next->next;
	if (block->next)
		block->next->previous = block;
}

void sp_deallocate(void *data)
{
	if (!data)
		return;
	auto *block = static_cast<memory_block *>(data) - 1;
	sp_memory_pool *pool = block->pool;
	if (!pool) {
		free(block);
		return;
	}
	/* Coalescing can invalidate the construction cursor. */
	if (current_linear.pool == pool)
		current_linear = {};
	pthread_mutex_lock(&pool->mutex);
	if (block->account) {
		block->account->used -= block->charge;
		block->account = nullptr;
		block->charge = 0;
	}
	block->used = 0;
	if (block->slot_class) {
		if (block->slot_class->shared_start) {
			if (block->previous)
				block->previous->next = block->next;
			else
				pool->first_shared_live = block->next;
			if (block->next)
				block->next->previous = block->previous;
		} else {
			block->next = block->slot_class->free;
			block->slot_class->free = block;
		}
		release_pool_reference(pool);
		return;
	}
	merge_after(block);
	if (block->previous && !block->previous->used) {
		block = block->previous;
		merge_after(block);
	}
	if (!pool->first_free || reinterpret_cast<uintptr_t>(block) <
		reinterpret_cast<uintptr_t>(pool->first_free))
		pool->first_free = block;
	release_pool_reference(pool);
}

void *sp_resize(void *data, size_t size)
{
	if (!data)
		return sp_allocate(size);
	auto *block = static_cast<memory_block *>(data) - 1;
	if (!size)
		size = 1;
	if (block->slot_class && size > block->slot_class->size)
		return nullptr;
	if (size <= block->capacity) {
		sp_memory_pool *pool = block->pool;
		if (pool)
			pthread_mutex_lock(&pool->mutex);
		block->used = size;
		if (pool)
			pthread_mutex_unlock(&pool->mutex);
		return data;
	}
	if (block->slot_class)
		return nullptr;
	if (current_pool && current_account && current_account->class_only)
		return nullptr;
	sp_memory_pool *pool = block->pool ? block->pool : current_pool;
	sp_memory_account *account = pool == current_pool && current_account ?
		current_account : block->account;
	memory_block *larger = allocate_block(pool, size, account);
	if (!larger)
		return nullptr;
	memcpy(larger + 1, data, block->used);
	sp_deallocate(data);
	return larger + 1;
}

char *sp_copy_string(const char *text)
{
	if (!text)
		return nullptr;
	size_t size = strlen(text);
	if (size == SIZE_MAX)
		return nullptr;
	auto *copy = static_cast<char *>(sp_allocate(size + 1));
	if (copy)
		memcpy(copy, text, size + 1);
	return copy;
}
