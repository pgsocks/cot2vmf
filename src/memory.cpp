#include "memory.h"

#include <stream_pipeline/plugin.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct alignas(max_align_t) memory_block {
	sp_memory_pool *pool;
	memory_block *next;
	memory_block *previous;
	size_t capacity;
	size_t used;
};

struct alignas(max_align_t) sp_memory_pool {
	pthread_mutex_t mutex;
	size_t references;
};

static thread_local sp_memory_pool *current_pool;

static constexpr size_t alignment = alignof(max_align_t);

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

bool sp_memory_reservation(size_t size, size_t count, size_t *total)
{
	if (!count)
		return true;
	size_t aligned = aligned_size(size);
	if (!aligned || aligned > SIZE_MAX - sizeof(memory_block))
		return false;
	size_t stride = aligned + sizeof(memory_block);
	if (count > (SIZE_MAX - *total) / stride)
		return false;
	*total += count * stride;
	return true;
}

sp_memory_pool *sp_memory_pool_create(size_t bytes)
{
	bytes &= ~(alignment - 1);
	if (bytes < sizeof(memory_block) + alignment ||
		bytes > SIZE_MAX - sizeof(sp_memory_pool))
		return nullptr;
	auto *pool = static_cast<sp_memory_pool *>(
		malloc(sizeof(sp_memory_pool) + bytes));
	if (!pool)
		return nullptr;
	if (pthread_mutex_init(&pool->mutex, nullptr)) {
		free(pool);
		return nullptr;
	}
	pool->references = 1;
	auto *first = reinterpret_cast<memory_block *>(pool + 1);
	*first = {pool, nullptr, nullptr, bytes - sizeof(*first), 0};
	return pool;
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
}

sp_memory_pool *sp_memory_use(sp_memory_pool *pool)
{
	sp_memory_pool *previous = current_pool;
	current_pool = pool;
	return previous;
}

static memory_block *allocate_block(sp_memory_pool *pool, size_t size)
{
	size_t capacity = aligned_size(size);
	if (!capacity || capacity > SIZE_MAX - sizeof(memory_block))
		return nullptr;
	if (!pool) {
		auto *block = static_cast<memory_block *>(
			malloc(sizeof(memory_block) + capacity));
		if (block)
			*block = {nullptr, nullptr, nullptr, capacity, size};
		return block;
	}
	pthread_mutex_lock(&pool->mutex);
	auto *block = reinterpret_cast<memory_block *>(pool + 1);
	for (; block; block = block->next)
		if (!block->used && block->capacity >= capacity)
			break;
	if (block) {
		size_t remaining = block->capacity - capacity;
		if (remaining >= sizeof(memory_block) + alignment) {
			auto *next = reinterpret_cast<memory_block *>(
				reinterpret_cast<char *>(block + 1) + capacity);
			*next = {pool, block->next, block,
				remaining - sizeof(*next), 0};
			if (next->next)
				next->next->previous = next;
			block->next = next;
			block->capacity = capacity;
		}
		block->used = size;
		++pool->references;
	}
	pthread_mutex_unlock(&pool->mutex);
	return block;
}

void *sp_allocate(size_t size)
{
	memory_block *block = allocate_block(current_pool, size ? size : 1);
	return block ? block + 1 : nullptr;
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
	pthread_mutex_lock(&pool->mutex);
	block->used = 0;
	merge_after(block);
	if (block->previous && !block->previous->used)
		merge_after(block->previous);
	release_pool_reference(pool);
}

void *sp_resize(void *data, size_t size)
{
	if (!data)
		return sp_allocate(size);
	auto *block = static_cast<memory_block *>(data) - 1;
	if (!size)
		size = 1;
	if (size <= block->capacity) {
		sp_memory_pool *pool = block->pool;
		if (pool)
			pthread_mutex_lock(&pool->mutex);
		block->used = size;
		if (pool)
			pthread_mutex_unlock(&pool->mutex);
		return data;
	}
	memory_block *larger = allocate_block(
		block->pool ? block->pool : current_pool, size);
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
