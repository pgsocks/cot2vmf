#include "codec_storage.h"

#include <stddef.h>
#include <new>

struct alignas(max_align_t) sp_vmf_allocation {
	sp_vmf_allocation *previous;
	bool released;
};

static void *allocate(void *user, size_t size)
{
	auto *arena = static_cast<sp_vmf_arena *>(user);
	const size_t alignment = alignof(max_align_t);
	if (size > SIZE_MAX - (alignment - 1))
		return nullptr;
	size_t padded = (size + alignment - 1) & ~(alignment - 1);
	size_t free = arena->capacity - arena->used;
	if (free < sizeof(sp_vmf_allocation) ||
		padded > free - sizeof(sp_vmf_allocation))
		return nullptr;
	auto *block = new (arena->data + arena->used)
		sp_vmf_allocation{arena->last, false};
	arena->used += sizeof(*block) + padded;
	arena->last = block;
	return block + 1;
}

static void release(void *user, void *ptr)
{
	if (!ptr)
		return;
	auto *arena = static_cast<sp_vmf_arena *>(user);
	auto *block = static_cast<sp_vmf_allocation *>(ptr) - 1;
	block->released = true;
	/* Validation temporaries and per-packet metadata are released before
	 * the next invocation. Coalesce them even if freed out of order. */
	while (arena->last && arena->last->released) {
		block = arena->last;
		arena->last = block->previous;
		arena->used = reinterpret_cast<unsigned char *>(block) -
			arena->data;
	}
}

vmf_allocator sp_vmf_allocator(sp_vmf_arena *arena)
{
	return {allocate, release, arena};
}

static size_t capacity(sp_vmf_codec_kind kind, size_t working)
{
	size_t bytes = 0;
	if (kind != SP_VMF_ENCODE) {
		vmf_limits limits = vmf_default_limits();
		vmf_layout layout = vmf_decoder_state_layout(&limits);
		/* Decoder, prepared handle, and the decoder's storage block. */
		size_t headers = 3 * sizeof(sp_vmf_allocation);
		if (!layout.size || layout.size > SIZE_MAX - headers)
			return 0;
		bytes = layout.size + headers;
	}
	if (kind == SP_VMF_INSPECT)
		return bytes;
	/* A registry and the writer's workspace have different lifetimes.
	 * Permit up to working bytes of schema data, separately from the
	 * author's own working budget. Both use aligned SDK allocations. */
	size_t regions = kind == SP_VMF_ENCODE ? 2 : 1;
	if (working > (SIZE_MAX - bytes) / regions)
		return 0;
	return bytes + regions * working;
}

bool sp_vmf_plan_codec(sp_vmf_codec_kind kind, size_t working, size_t index,
	sp_action_memory *memory)
{
	size_t bytes = capacity(kind, working);
	size_t charge;
	if (!bytes || !sp_memory_required(bytes, 1, &charge) ||
		charge > SIZE_MAX - memory->persistent_bytes ||
		!sp_plan_class_size(index, bytes))
		return false;
	memory->persistent_bytes += charge;
	return true;
}

bool sp_vmf_open_codec(sp_vmf_arena *arena, sp_vmf_codec_kind kind,
	size_t working, size_t index)
{
	arena->capacity = capacity(kind, working);
	arena->data = static_cast<unsigned char *>(
		sp_allocate_class(index, arena->capacity));
	return arena->data != nullptr;
}
