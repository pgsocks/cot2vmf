#ifndef STREAM_PIPELINE_BUFFER_PLAN_H
#define STREAM_PIPELINE_BUFFER_PLAN_H

#include <stream_pipeline/plugin.h>

struct sp_member_forward {
	sp_member_forward *next;
	size_t output;
	size_t input;
	const char *output_path;
	const char *input_path;
};

struct sp_class_lifetimes {
	uint64_t borrowed_inputs;
	uint32_t scratch_classes;
	/* A nonzero entry identifies the fresh output port plus one. */
	uint8_t fresh_ports[SP_ALLOCATION_CLASS_LIMIT];
};

struct sp_buffer_plan {
	size_t capacity;
	size_t input_count;
	size_t output_count;
	size_t class_count;
	const sp_allocation_class *classes;
	size_t *class_sizes;
	uint64_t inputs;
	uint64_t outputs;
	sp_class_lifetimes lifetimes;
	const char *const *input_types;
	const char *const *output_types;
	sp_member_forward *forwards;
	bool invalid;
};

sp_buffer_plan *sp_use_buffer_plan(sp_buffer_plan *plan);

#endif
