#include "custom_cot.h"
#include <expat.h>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>

const char *custom_cot_type_name(custom_cot_type type)
{
	switch (type) {
	case custom_cot_type::text:
		return "text";
	case custom_cot_type::int64:
		return "int64";
	case custom_cot_type::uint64:
		return "uint64";
	case custom_cot_type::real:
		return "double";
	}
	return "";
}

static bool ascii_name_start(char character)
{
	return (character >= 'A' && character <= 'Z') ||
	       (character >= 'a' && character <= 'z') || character == '_';
}

static bool name_valid(const char *text, size_t size, bool xml)
{
	if (!size || !ascii_name_start(text[0]))
		return false;
	for (size_t i = 1; i < size; ++i) {
		char c = text[i];

		if (!ascii_name_start(c) && !(c >= '0' && c <= '9') &&
		    c != '-' && !(xml && c == '.'))
			return false;
	}
	return true;
}

static bool compile_path(bridge_context *ctx, yyjson_val *value,
			 custom_cot_selector *selector, const char *location)
{
	size_t size = yyjson_get_len(value);
	const char *path = yyjson_get_str(value);

	if (!path || !size || size > 512 || std::memchr(path, '\0', size))
		return bridge_fail(ctx, "invalid %s/path", location);
	auto *copy = static_cast<char *>(bridge_alloc(ctx, size + 1));

	if (!copy)
		return false;
	selector->path = path;
	std::memcpy(copy, path, size + 1);
	for (char *part = copy; part;) {
		char *next = std::strchr(part, '/');
		bool attribute = *part == '@';
		const char *name = attribute ? part + 1 : part;

		if (next)
			*next++ = '\0';
		if (selector->count == CUSTOM_COT_MAX_PATH_COMPONENTS ||
		    (attribute && (!selector->count || next)) ||
		    !name_valid(name, std::strlen(name), true))
			return bridge_fail(ctx, "invalid %s/path", location);
		if (attribute)
			selector->attribute = name;
		else
			selector->elements[selector->count++] = name;
		part = next;
	}
	return true;
}

static bool compile_selector(bridge_context *ctx, yyjson_val *entry,
			     yyjson_val *index, custom_cot_selector *selector,
			     const char *location)
{
	if (index && (!yyjson_is_int(index) ||
		      yyjson_get_uint(index) > UINT32_MAX))
		return bridge_fail(ctx, "invalid %s/index", location);
	selector->index = static_cast<uint32_t>(yyjson_get_uint(index));
	return compile_path(ctx, yyjson_obj_get(entry, "path"), selector,
			    location);
}

static bool compile_selectors(bridge_context *ctx, yyjson_val *entry,
			      yyjson_val *fallbacks, custom_cot_field *field,
			      size_t row)
{
	size_t fallback_count = yyjson_arr_size(fallbacks);

	if (fallbacks && (!yyjson_is_arr(fallbacks) ||
			  fallback_count >= CUSTOM_COT_MAX_SELECTORS))
		return bridge_fail(
			ctx, "invalid /cot_fields/%zu/fallback_paths", row);
	size_t count = fallback_count + 1;
	auto *selectors = static_cast<custom_cot_selector *>(
		bridge_alloc(ctx, count * sizeof(custom_cot_selector)));

	if (!selectors)
		return false;
	char location[96];

	std::snprintf(location, sizeof(location), "/cot_fields/%zu", row);
	if (!compile_selector(ctx, entry, yyjson_obj_get(entry, "index"),
			      selectors, location))
		return false;
	for (size_t i = 0; i < fallback_count; ++i) {
		yyjson_val *fallback = yyjson_arr_get(fallbacks, i);
		yyjson_val *index = yyjson_obj_get(fallback, "index");
		custom_cot_selector *selector = selectors + i + 1;

		std::snprintf(location, sizeof(location),
			      "/cot_fields/%zu/fallback_paths/%zu", row, i);
		if (!yyjson_is_obj(fallback) ||
		    yyjson_obj_size(fallback) != (index ? 2u : 1u))
			return bridge_fail(ctx, "invalid %s object", location);
		if (!compile_selector(ctx, fallback, index, selector, location))
			return false;
		for (size_t j = 0; j <= i; ++j)
			if (selector->index == selectors[j].index &&
			    !std::strcmp(selector->path, selectors[j].path))
				return bridge_fail(ctx, "duplicate %s selector",
						   location);
	}
	field->selectors = selectors;
	field->selector_count = count;
	return true;
}

static bool compile_field(bridge_context *ctx, yyjson_val *entry,
			  custom_cot_field *field, size_t row)
{
	yyjson_val *id = yyjson_obj_get(entry, "id");
	yyjson_val *type = yyjson_obj_get(entry, "type");
	yyjson_val *index = yyjson_obj_get(entry, "index");
	yyjson_val *fallbacks = yyjson_obj_get(entry, "fallback_paths");
	size_t properties = 3 + (index ? 1u : 0u) + (fallbacks ? 1u : 0u);

	if (!yyjson_is_obj(entry) || yyjson_obj_size(entry) != properties)
		return bridge_fail(ctx, "invalid /cot_fields/%zu object", row);
	size_t id_size = yyjson_get_len(id);

	field->id = yyjson_get_str(id);
	if (!field->id || id_size > 128 ||
	    !name_valid(field->id, id_size, false))
		return bridge_fail(ctx, "invalid /cot_fields/%zu/id", row);
	if (yyjson_equals_str(type, "text"))
		field->type = custom_cot_type::text;
	else if (yyjson_equals_str(type, "int64"))
		field->type = custom_cot_type::int64;
	else if (yyjson_equals_str(type, "uint64"))
		field->type = custom_cot_type::uint64;
	else if (yyjson_equals_str(type, "double"))
		field->type = custom_cot_type::real;
	else
		return bridge_fail(ctx, "invalid /cot_fields/%zu/type", row);
	if (!compile_selectors(ctx, entry, fallbacks, field, row))
		return false;
	static constexpr char prefix[] = "custom.";
	auto *source = static_cast<char *>(
		bridge_alloc(ctx, sizeof(prefix) + id_size));

	if (!source)
		return false;
	std::memcpy(source, prefix, sizeof(prefix) - 1);
	std::memcpy(source + sizeof(prefix) - 1, field->id, id_size + 1);
	field->source_path = source;
	return true;
}

bool custom_cot_parse(bridge_context *ctx, yyjson_val *array,
		      const custom_cot_field **fields, size_t *count)
{
	*fields = nullptr;
	*count = 0;
	if (!array)
		return true;
	size_t size = yyjson_arr_size(array);

	if (!yyjson_is_arr(array) || size > CUSTOM_COT_MAX_FIELDS)
		return bridge_fail(ctx, "cot_fields must be an array (max %zu)",
				   CUSTOM_COT_MAX_FIELDS);
	if (!size)
		return true;
	auto *list = static_cast<custom_cot_field *>(
		bridge_alloc(ctx, size * sizeof(custom_cot_field)));

	if (!list)
		return false;
	for (size_t i = 0; i < size; ++i) {
		if (!compile_field(ctx, yyjson_arr_get(array, i), list + i, i))
			return false;
		for (size_t j = 0; j < i; ++j)
			if (!std::strcmp(list[i].id, list[j].id))
				return bridge_fail(
					ctx, "duplicate /cot_fields/%zu/id", i);
	}
	*fields = list;
	*count = size;
	return true;
}

struct custom_cot_match {
	const custom_cot_selector *selector;
	custom_cot_type type;
	custom_cot_value result;
	uint64_t ancestors;
	uint32_t seen;
	bool selected;
};

struct custom_cot_xml {
	bridge_context *ctx;
	XML_Parser parser;
	size_t depth;
	bool event;
	bool detail;
	bool failed;
	custom_cot_match *matches;
	size_t match_count;
	custom_cot_match **text_matches;
	size_t text_count;
	char *text;
	size_t text_size;
	size_t text_capacity;
};

static bool xml_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool decode_value(bridge_context *ctx, custom_cot_type type,
			 const char *text, size_t size,
			 custom_cot_value *result)
{
	if (!size)
		return true;
	bridge_value *value = &result->value;

	if (type == custom_cot_type::text) {
		auto *copy = static_cast<char *>(bridge_alloc(ctx, size));

		if (!copy)
			return false;
		std::memcpy(copy, text, size);
		value->kind = BRIDGE_TEXT;
		value->text = copy;
		value->size = size;
		return true;
	}
	const char *end = text + size;

	while (text != end && xml_space(*text))
		++text;
	while (end != text && xml_space(end[-1]))
		--end;
	if (text == end)
		return true;
	if (*text == '+') {
		++text;
		if (text == end || *text == '-') {
			result->invalid = true;
			return true;
		}
	}
	std::from_chars_result parsed = {};

	switch (type) {
	case custom_cot_type::text:
		break;
	case custom_cot_type::int64:
		value->kind = BRIDGE_INT;
		parsed = std::from_chars(text, end, value->i);
		break;
	case custom_cot_type::uint64:
		value->kind = BRIDGE_UINT;
		parsed = std::from_chars(text, end, value->u);
		break;
	case custom_cot_type::real:
		value->kind = BRIDGE_REAL;
		parsed = std::from_chars(text, end, value->real,
					 std::chars_format::general);
		break;
	}
	if (parsed.ec != std::errc{} || parsed.ptr != end ||
	    (value->kind == BRIDGE_REAL && !std::isfinite(value->real))) {
		*value = {};
		result->invalid = true;
	}
	return true;
}

static bool path_matches(custom_cot_match *match, const char *name,
			 size_t depth)
{
	const custom_cot_selector *selector = match->selector;

	if (match->selected || depth >= selector->count)
		return false;
	uint64_t bit = UINT64_C(1) << depth;

	/* The parent's bit still reflects this branch. Overwrite the bit for
	 * this depth before traversing any of its children.
	 */
	match->ancestors &= ~bit;
	if ((depth && !(match->ancestors & (bit >> 1))) ||
	    std::strcmp(selector->elements[depth], name))
		return false;
	match->ancestors |= bit;
	return depth + 1 == selector->count;
}

static const char *find_attribute(const char **attrs, const char *name)
{
	for (; *attrs; attrs += 2)
		if (!std::strcmp(attrs[0], name))
			return attrs[1];
	return nullptr;
}

static void stop(custom_cot_xml *xml, const char *code)
{
	xml->ctx->error_code = code;
	xml->failed = true;
	XML_StopParser(xml->parser, XML_FALSE);
}

static void XMLCALL start_element(void *user, const char *name,
				  const char **attrs)
{
	auto *xml = static_cast<custom_cot_xml *>(user);

	if (xml->failed)
		return;
	/* A new child proves that any pending text selections for the
	 * enclosing element have a non-leaf target.
	 */
	for (size_t i = 0; i < xml->text_count; ++i)
		xml->text_matches[i]->result.invalid = true;
	xml->text_count = xml->text_size = 0;
	++xml->depth;
	if (xml->depth == 1)
		xml->event = !std::strcmp(name, "event");
	if (xml->depth == 2)
		xml->detail = xml->event && !std::strcmp(name, "detail");
	if (xml->depth <= 2 || !xml->detail ||
	    xml->depth - 2 > CUSTOM_COT_MAX_PATH_COMPONENTS)
		return;
	for (size_t i = 0; i < xml->match_count; ++i) {
		custom_cot_match *match = xml->matches + i;
		const custom_cot_selector *selector = match->selector;

		if (!path_matches(match, name, xml->depth - 3))
			continue;
		const char *attribute = selector->attribute;
		const char *text = attribute ? find_attribute(attrs, attribute)
					     : nullptr;

		if (attribute && !text)
			continue;
		if (match->seen < selector->index) {
			++match->seen;
			continue;
		}
		match->selected = true;
		if (!attribute) {
			xml->text_matches[xml->text_count++] = match;
		} else if (!decode_value(xml->ctx, match->type, text,
					 std::strlen(text), &match->result)) {
			stop(xml, "allocation");
			return;
		}
	}
}

static void XMLCALL end_element(void *user, const char *)
{
	auto *xml = static_cast<custom_cot_xml *>(user);

	if (xml->failed)
		return;
	for (size_t i = 0; i < xml->text_count; ++i) {
		custom_cot_match *match = xml->text_matches[i];

		if (!decode_value(xml->ctx, match->type, xml->text,
				  xml->text_size, &match->result)) {
			stop(xml, "allocation");
			return;
		}
	}
	xml->text_count = xml->text_size = 0;
	--xml->depth;
}

static void XMLCALL character_data(void *user, const char *data, int size)
{
	auto *xml = static_cast<custom_cot_xml *>(user);

	if (xml->failed || !xml->text_count || !size)
		return;
	if (static_cast<size_t>(size) > xml->text_capacity - xml->text_size) {
		bridge_fail(xml->ctx, "custom CoT text exceeds XML input size");
		stop(xml, "cot_decode");
		return;
	}
	if (!xml->text)
		xml->text = static_cast<char *>(bridge_alloc(xml->ctx,
							   xml->text_capacity));
	if (!xml->text) {
		stop(xml, "allocation");
		return;
	}
	std::memcpy(xml->text + xml->text_size, data, size);
	xml->text_size += static_cast<size_t>(size);
}

static void XMLCALL doctype(void *user, const char *, const char *,
			    const char *, int)
{
	auto *xml = static_cast<custom_cot_xml *>(user);

	bridge_fail(xml->ctx, "DOCTYPE is unsupported in CoT XML");
	stop(xml, "cot_decode");
}

static void set_parser_salt(custom_cot_xml *xml)
{
	/* As in the native CoT decoder, supply per-operation salt so Expat
	 * does not access an external entropy source during parsing.
	 */
	uintptr_t state = reinterpret_cast<uintptr_t>(xml);
	uintptr_t parser = reinterpret_cast<uintptr_t>(xml->parser);
	uint8_t salt[16];

	for (size_t i = 0; i < sizeof(salt); ++i) {
		uintptr_t a = state >> ((i % sizeof(state)) * 8);
		uintptr_t b = parser >> (((i + 3) % sizeof(parser)) * 8);

		salt[i] = static_cast<uint8_t>(a ^ b ^ (i * 37 + 1));
	}
	XML_SetHashSalt16Bytes(xml->parser, salt);
}

static bool prepare_matches(custom_cot_xml *xml,
			    const custom_cot_field *fields, size_t count)
{
	for (size_t i = 0; i < count; ++i)
		xml->match_count += fields[i].selector_count;
	xml->matches = static_cast<custom_cot_match *>(bridge_alloc(
		xml->ctx, xml->match_count * sizeof(*xml->matches)));
	xml->text_matches = static_cast<custom_cot_match **>(bridge_alloc(
		xml->ctx, xml->match_count * sizeof(*xml->text_matches)));
	if (!xml->matches || !xml->text_matches)
		return false;
	size_t offset = 0;

	for (size_t i = 0; i < count; ++i)
		for (size_t j = 0; j < fields[i].selector_count; ++j) {
			custom_cot_match *match = xml->matches + offset++;

			match->selector = fields[i].selectors + j;
			match->type = fields[i].type;
		}
	return true;
}

static void collect_values(const custom_cot_field *fields, size_t count,
			   const custom_cot_match *matches,
			   custom_cot_value *values)
{
	/* Match state follows configured order even when the XML presents
	 * fallback entries before their higher-priority selectors.
	 */
	for (size_t i = 0; i < count; ++i) {
		for (size_t j = 0; j < fields[i].selector_count; ++j) {
			const custom_cot_value *result = &matches[j].result;

			if (result->invalid ||
			    result->value.kind != BRIDGE_MISSING) {
				values[i] = *result;
				break;
			}
		}
		matches += fields[i].selector_count;
	}
}

bool custom_cot_extract(bridge_context *ctx, const custom_cot_field *fields,
			size_t count, const uint8_t *data, size_t size,
			const custom_cot_value **values)
{
	*values = nullptr;
	if (!count)
		return true;
	if (size > 65507 || count > CUSTOM_COT_MAX_FIELDS) {
		ctx->error_code = "cot_decode";
		return bridge_fail(ctx, "custom CoT extraction exceeds limits");
	}
	custom_cot_xml xml = {};

	xml.ctx = ctx;
	xml.text_capacity = size;
	auto *results = static_cast<custom_cot_value *>(
		bridge_alloc(ctx, count * sizeof(custom_cot_value)));
	if (!results || !prepare_matches(&xml, fields, count)) {
		ctx->error_code = "allocation";
		return false;
	}
	xml.parser = XML_ParserCreateNS("UTF-8", '\x1f');
	if (!xml.parser) {
		ctx->error_code = "allocation";
		return bridge_fail(ctx, "cannot allocate CoT XML parser");
	}
	set_parser_salt(&xml);
	XML_SetUserData(xml.parser, &xml);
	XML_SetElementHandler(xml.parser, start_element, end_element);
	XML_SetCharacterDataHandler(xml.parser, character_data);
	XML_SetStartDoctypeDeclHandler(xml.parser, doctype);
	XML_Status status = XML_Parse(xml.parser,
		reinterpret_cast<const char *>(data), static_cast<int>(size),
		XML_TRUE);
	XML_Error error = XML_GetErrorCode(xml.parser);

	XML_ParserFree(xml.parser);
	if (xml.failed)
		return false;
	if (status != XML_STATUS_OK) {
		ctx->error_code = error == XML_ERROR_NO_MEMORY ? "allocation"
							      : "cot_decode";
		return bridge_fail(ctx, "cannot parse custom CoT XML");
	}
	collect_values(fields, count, xml.matches, results);
	*values = results;
	return true;
}

bool custom_cot_extract_detail(bridge_context *ctx,
			const custom_cot_field *fields, size_t count,
			const cot_detail *detail, const custom_cot_value **values)
{
	static constexpr char prefix[] = "<event><detail>";
	static constexpr char suffix[] = "</detail></event>";
	constexpr size_t overhead = sizeof(prefix) + sizeof(suffix) - 2;
	size_t detail_size = detail ? detail->xml.size : 0;

	if (detail_size > SIZE_MAX - overhead ||
		detail_size > 65507 - overhead) {
		ctx->error_code = "cot_decode";
		return bridge_fail(ctx, "custom CoT extraction exceeds limits");
	}
	size_t size = detail_size + overhead;
	auto *data = static_cast<uint8_t *>(bridge_alloc(ctx, size));

	if (!data) {
		ctx->error_code = "allocation";
		return false;
	}
	size_t offset = 0;
	std::memcpy(data + offset, prefix, sizeof(prefix) - 1);
	offset += sizeof(prefix) - 1;
	if (detail_size) {
		std::memcpy(data + offset, detail->xml.data, detail_size);
		offset += detail_size;
	}
	std::memcpy(data + offset, suffix, sizeof(suffix) - 1);
	return custom_cot_extract(ctx, fields, count, data, size, values);
}
