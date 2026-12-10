#ifndef STREAM_PIPELINE_BUFFER_PLAN_H
#define STREAM_PIPELINE_BUFFER_PLAN_H

#include <stddef.h>
#include <stdint.h>

struct sp_buffer_plan {
	size_t capacity;
	size_t output_count;
	uint64_t inputs;
	uint64_t outputs;
	bool invalid;
};

sp_buffer_plan *sp_use_buffer_plan(sp_buffer_plan *plan);

#endif
