#ifndef COT2VMF_CUSTOM_COT_H_INCLUDED
#define COT2VMF_CUSTOM_COT_H_INCLUDED

#include "bridge.h"

constexpr size_t CUSTOM_COT_MAX_FIELDS = 128;
constexpr size_t CUSTOM_COT_MAX_SELECTORS = 8;
constexpr size_t CUSTOM_COT_MAX_PATH_COMPONENTS = 64;

enum class custom_cot_type {
	text,
	int64,
	uint64,
	real
};

struct custom_cot_selector {
	const char *path;
	const char *attribute;
	const char *elements[CUSTOM_COT_MAX_PATH_COMPONENTS];
	size_t count;
	uint32_t index;
};

struct custom_cot_field {
	const char *id;
	const char *source_path;
	custom_cot_type type;
	const custom_cot_selector *selectors;
	size_t selector_count;
};

struct custom_cot_value {
	bridge_value value;
	bool invalid;
};

const char *custom_cot_type_name(custom_cot_type type);

/* Compiles optional, duplicate-key-checked workspace definitions. The
 * definitions borrow JSON strings and own selector storage in ctx's arena.
 */
bool custom_cot_parse(bridge_context *ctx, yyjson_val *array,
		      const custom_cot_field **fields, size_t *count);

/* Extracts configured sources from a validated original XML datagram. Each
 * field takes the first selector with a usable or invalid value in priority
 * order. Results and text storage live in the event context's arena.
 */
bool custom_cot_extract(bridge_context *ctx, const custom_cot_field *fields,
			size_t count, const uint8_t *data, size_t size,
			const custom_cot_value **values);

/* Extracts the same fields from a protobuf event's residual detail XML. */
bool custom_cot_extract_detail(bridge_context *ctx,
			const custom_cot_field *fields, size_t count,
			const cot_detail *detail, const custom_cot_value **values);

#endif
