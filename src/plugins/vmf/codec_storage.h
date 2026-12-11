#ifndef SP_VMF_CODEC_STORAGE_H
#define SP_VMF_CODEC_STORAGE_H

#include <stream_pipeline/plugin.h>
#include <vmf/wire.h>

struct sp_vmf_arena {
	unsigned char *data;
	size_t capacity;
	size_t used;
	struct sp_vmf_allocation *last;
};

enum sp_vmf_codec_kind { SP_VMF_INSPECT, SP_VMF_DECODE, SP_VMF_ENCODE };

bool sp_vmf_plan_codec(sp_vmf_codec_kind kind, size_t working, size_t index,
	sp_action_memory *memory);
bool sp_vmf_open_codec(sp_vmf_arena *arena, sp_vmf_codec_kind kind,
	size_t working, size_t index);
bool sp_vmf_open_arena(sp_vmf_arena *arena, size_t bytes, size_t index);
bool sp_vmf_arena_charge(size_t size, size_t *bytes);
vmf_allocator sp_vmf_allocator(sp_vmf_arena *arena);

#endif
