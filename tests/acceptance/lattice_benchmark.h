#ifndef STREAM_PIPELINE_LATTICE_BENCHMARK_H
#define STREAM_PIPELINE_LATTICE_BENCHMARK_H

#include <stream_pipeline/plugin.h>

#include <stddef.h>
#include <string.h>

struct lattice_benchmark_case {
	const char *name;
	bool snapshot;
	size_t messages;
	size_t alias_bytes;
	size_t udp_messages;
	size_t positions = 0;
};

static constexpr lattice_benchmark_case lattice_benchmark_cases[] = {
	{"quiet-udp", false, 0, 0, 250},
	{"track-udp", false, 256, 24, 250, 1},
	{"route-udp", false, 64, 24, 250, 1024},
	{"burst", true, 1024, 4096, 0},
	{"near-limit", true, 8, SP_VALUE_MAX_BYTES - 65536u, 0},
	{"paused", true, 512, 65536, 0},
	{"reconnect", false, 64, 4096, 0},
	{"cancel", false, 0, 0, 0},
	{"lifecycle", false, 0, 0, 0},
};

inline const lattice_benchmark_case *lattice_benchmark_find(const char *name)
{
	for (const auto &item : lattice_benchmark_cases)
		if (!strcmp(name, item.name))
			return &item;
	return nullptr;
}

#endif
