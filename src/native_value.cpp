#include "internal.h"
#include "memory.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum representation {
	BOOLEAN,
	SIGNED,
	UNSIGNED,
	REAL,
	TEXT,
	OCTETS,
	BITS,
	SEQUENCE,
	OBJECT
};

struct sp_value {
	mutable size_t references;
	char type[SP_TYPE_MAX_BYTES + 1];
	representation form;
	unsigned depth;
	union {
		bool boolean;
		int64_t signed_number;
		uint64_t unsigned_number;
		double real;
		struct {
			size_t size;
			size_t bits;
		} bytes;
		struct {
			size_t count;
			const sp_value *base;
			size_t offset;
		} sequence;
		struct {
			void *data;
			sp_destroy destroy;
		} object;
	} as;
};

size_t sp_value_storage_size()
{
	return sizeof(sp_value);
}

bool sp_list_type(const char *type, char *item, size_t capacity,
	size_t *length)
{
	if (!type)
		return false;
	size_t size = strlen(type);
	if (size < 3 || size > SP_TYPE_EXPRESSION_MAX_BYTES ||
		type[size - 1] != ']')
		return false;
	const char *bracket = strrchr(type, '[');
	if (!bracket || bracket == type || size_t(bracket - type) >= capacity)
		return false;
	const char *next = bracket + 1;
	size_t count = 0;
	if (!strcmp(next, "]")) {
		count = SP_LIST_DYNAMIC;
	} else if (!strcmp(next, "N]")) {
		count = SP_LIST_VARIABLE;
	} else if (!strcmp(next, "N-1]")) {
		count = SP_LIST_TAIL;
	} else {
		if (*next == '0' && next[1] != ']')
			return false;
		const size_t maximum = SP_VALUE_MAX_BYTES / sizeof(sp_value *);
		for (; *next != ']'; ++next) {
			if (*next < '0' || *next > '9')
				return false;
			size_t digit = size_t(*next - '0');
			if (count > (maximum - digit) / 10)
				return false;
			count = count * 10 + digit;
		}
		if (next != type + size - 1)
			return false;
	}
	if (size > SP_TYPE_MAX_BYTES && count != SP_LIST_TAIL)
		return false;
	memcpy(item, type, bracket - type);
	item[bracket - type] = 0;
	*length = count;
	return true;
}

bool sp_item_type(const char *array, char *out, size_t capacity)
{
	size_t length;
	return sp_list_type(array, out, capacity, &length);
}

bool sp_list_name(char *out, const char *item, size_t length, size_t capacity)
{
	const char *marker = length == SP_LIST_DYNAMIC ? "" :
		length == SP_LIST_VARIABLE ? "N" :
		length == SP_LIST_TAIL ? "N-1" : nullptr;
	int written = marker ?
		snprintf(out, capacity, "%s[%s]", item, marker) :
		snprintf(out, capacity, "%s[%zu]", item, length);
	return written > 0 && size_t(written) < capacity;
}

bool sp_type_name(const char *type)
{
	if (!type || strlen(type) > SP_TYPE_MAX_BYTES)
		return false;
	bool start = true;
	for (const char *p = type; *p; ++p) {
		char c = *p;
		bool letter = c >= 'a' && c <= 'z';
		if (start && !letter)
			return false;
		if (c == '.') {
			start = true;
		} else {
			if (!letter && !(c >= '0' && c <= '9') && c != '_' &&
				c != '-')
				return false;
			start = false;
		}
	}
	return !start;
}

bool sp_core_type(const char *type)
{
	static const char *const names[] = {"bool", "i64", "u64", "f64", "text",
		"octets", "bits", "tuple"};
	if (!type)
		return false;
	for (const char *name : names)
		if (!strcmp(type, name))
			return true;
	return false;
}

bool sp_type(const char *type)
{
	if (!type || strlen(type) > SP_TYPE_MAX_BYTES || !strcmp(type, "any"))
		return false;
	size_t length = strlen(type);
	if (length > 8 && !strncmp(type, "record<", 7) &&
		type[length - 1] == '>')
		return true; /* The project compiler resolves declared names. */
	char item[SP_TYPE_MAX_BYTES + 1];
	size_t count;
	return sp_type_name(type) ||
		(sp_list_type(type, item, sizeof(item), &count) &&
			(count < SP_LIST_TAIL || count == SP_LIST_DYNAMIC) &&
			sp_type(item));
}

bool sp_fixed_type(const char *type)
{
	char item[SP_TYPE_MAX_BYTES + 1];
	size_t count;
	if (sp_list_type(type, item, sizeof(item), &count))
		return count < SP_LIST_TAIL && sp_fixed_type(item);
	return sp_type(type);
}

bool sp_matches(const char *type, const char *actual)
{
	return actual && (!strcmp(type, "any") || !strcmp(type, actual));
}

static sp_value *allocate(const char *type, representation form, size_t extra)
{
	if (extra > SIZE_MAX - sizeof(sp_value))
		return nullptr;
	auto *value = static_cast<sp_value *>(
		sp_allocate(sizeof(sp_value) + extra));
	if (!value)
		return nullptr;
	value->references = 1;
	strcpy(value->type, type);
	value->form = form;
	value->depth = 0;
	return value;
}

static bool has_form(const sp_value *value, representation form)
{
	return value && value->form == form;
}

const sp_value *sp_value_retain(const sp_value *value)
{
	if (value)
		__atomic_add_fetch(&value->references, 1, __ATOMIC_RELAXED);
	return value;
}

void sp_value_release(const sp_value *value)
{
	if (!value ||
		__atomic_sub_fetch(&value->references, 1, __ATOMIC_ACQ_REL))
		return;
	if (value->form == SEQUENCE && value->as.sequence.base) {
		sp_value_release(value->as.sequence.base);
	} else if (value->form == SEQUENCE) {
		auto items =
			reinterpret_cast<const sp_value *const *>(value + 1);
		for (size_t i = 0; i < value->as.sequence.count; ++i)
			sp_value_release(items[i]);
	}
	if (value->form == OBJECT)
		value->as.object.destroy(value->as.object.data);
	sp_deallocate(const_cast<sp_value *>(value));
}

const char *sp_value_type(const sp_value *value)
{
	return value ? value->type : nullptr;
}

sp_value *sp_make_bool(bool number)
{
	sp_value *value = allocate("bool", BOOLEAN, 0);
	if (value)
		value->as.boolean = number;
	return value;
}

sp_value *sp_make_i64(int64_t number)
{
	sp_value *value = allocate("i64", SIGNED, 0);
	if (value)
		value->as.signed_number = number;
	return value;
}

sp_value *sp_make_u64(uint64_t number)
{
	sp_value *value = allocate("u64", UNSIGNED, 0);
	if (value)
		value->as.unsigned_number = number;
	return value;
}

sp_value *sp_make_f64(double number)
{
	if (!isfinite(number))
		return nullptr;
	sp_value *value = allocate("f64", REAL, 0);
	if (value)
		value->as.real = number;
	return value;
}

bool sp_get_bool(const sp_value *value)
{
	return has_form(value, BOOLEAN) && value->as.boolean;
}

int64_t sp_get_i64(const sp_value *value)
{
	return has_form(value, SIGNED) ? value->as.signed_number : 0;
}

uint64_t sp_get_u64(const sp_value *value)
{
	return has_form(value, UNSIGNED) ? value->as.unsigned_number : 0;
}

double sp_get_f64(const sp_value *value)
{
	return has_form(value, REAL) ? value->as.real : 0;
}

static bool utf8_valid(const uint8_t *data, size_t size)
{
	for (size_t i = 0; i < size;) {
		uint8_t byte = data[i++];
		if (byte < 0x80)
			continue;
		if (byte < 0xc2 || byte > 0xf4)
			return false;
		unsigned rest = byte < 0xe0 ? 1 : byte < 0xf0 ? 2 : 3;
		uint8_t low = byte == 0xe0 ? 0xa0 : byte == 0xf0 ? 0x90 : 0x80;
		uint8_t high = byte == 0xed ? 0x9f : byte == 0xf4 ? 0x8f : 0xbf;
		if (rest > size - i || data[i] < low || data[i] > high)
			return false;
		++i;
		for (unsigned j = 1; j < rest; ++j)
			if ((data[i++] & 0xc0) != 0x80)
				return false;
	}
	return true;
}

static sp_value *make_bytes(const char *type, representation form,
	const void *data, size_t size, size_t bits)
{
	if ((!data && size) || size > SP_VALUE_LIMIT)
		return nullptr;
	sp_value *value = allocate(type, form, size + 1);
	if (!value)
		return nullptr;
	value->as.bytes = {size, bits};
	auto *bytes = reinterpret_cast<uint8_t *>(value + 1);
	if (size)
		memcpy(bytes, data, size);
	bytes[size] = 0;
	return value;
}

sp_value *sp_make_text(const char *data, size_t size)
{
	if ((!data && size) || size > SP_VALUE_LIMIT ||
		!utf8_valid(reinterpret_cast<const uint8_t *>(data), size))
		return nullptr;
	return make_bytes("text", TEXT, data, size, 0);
}

sp_value *sp_make_octets(const void *data, size_t size)
{
	return make_bytes("octets", OCTETS, data, size, 0);
}

sp_value *sp_make_bits(const void *data, size_t count)
{
	size_t size = count / 8 + (count % 8 != 0);
	if ((!data && size) || size > SP_VALUE_LIMIT)
		return nullptr;
	if (count % 8 &&
		(static_cast<const uint8_t *>(data)[size - 1] >> (count % 8)))
		return nullptr;
	return make_bytes("bits", BITS, data, size, count);
}

sp_span sp_get_span(const sp_value *value)
{
	if (!value || (value->form != TEXT && value->form != OCTETS &&
			      value->form != BITS))
		return {};
	return {reinterpret_cast<const uint8_t *>(value + 1),
		value->as.bytes.size};
}

size_t sp_get_bit_count(const sp_value *value)
{
	return has_form(value, BITS) ? value->as.bytes.bits : 0;
}

sp_value *sp_make_sequence(
	const char *type, const sp_value *const *items, size_t count)
{
	if (!sp_type(type) || (!items && count) ||
		count > SP_VALUE_LIMIT / sizeof(*items))
		return nullptr;
	bool tuple = !strcmp(type, "tuple");
	char item[32];
	size_t length;
	if (!tuple && (!sp_list_type(type, item, sizeof(item), &length) ||
		(length != SP_LIST_DYNAMIC && length != count)))
		return nullptr;
	unsigned depth = 1;
	for (size_t i = 0; i < count; ++i) {
		const sp_value *member = items[i];
		if (!tuple && (!member || strcmp(member->type, item)))
			return nullptr;
		if (member && member->depth >= depth)
			depth = member->depth + 1;
	}
	if (depth > SP_VALUE_MAX_DEPTH)
		return nullptr;
	sp_value *value = allocate(type, SEQUENCE, count * sizeof(*items));
	if (!value)
		return nullptr;
	value->as.sequence = {count, nullptr, 0};
	value->depth = depth;
	auto **stored = reinterpret_cast<const sp_value **>(value + 1);
	for (size_t i = 0; i < count; ++i)
		stored[i] = sp_value_retain(items[i]);
	return value;
}

size_t sp_get_count(const sp_value *value)
{
	return has_form(value, SEQUENCE) ? value->as.sequence.count : 0;
}

const sp_value *sp_get_item(const sp_value *value, size_t index)
{
	if (!has_form(value, SEQUENCE) || index >= value->as.sequence.count)
		return nullptr;
	if (value->as.sequence.base)
		return sp_get_item(value->as.sequence.base,
			value->as.sequence.offset + index);
	auto items = reinterpret_cast<const sp_value *const *>(value + 1);
	return items[index];
}

sp_value *sp_array_tail(const sp_value *value)
{
	if (!sp_get_count(value) || !strcmp(value->type, "tuple"))
		return nullptr;
	char item[SP_TYPE_MAX_BYTES + 1];
	char type[SP_TYPE_MAX_BYTES + 1];
	size_t count;
	if (!sp_list_type(value->type, item, sizeof(item), &count) ||
		!sp_list_name(type, item,
			count == SP_LIST_DYNAMIC ? count : count - 1))
		return nullptr;
	sp_value *tail = allocate(type, SEQUENCE, 0);
	if (!tail)
		return nullptr;
	const sp_value *base =
		value->as.sequence.base ? value->as.sequence.base : value;
	tail->as.sequence = {value->as.sequence.count - 1,
		sp_value_retain(base), value->as.sequence.offset + 1};
	tail->depth = base->depth;
	return tail;
}

static sp_value *make_object(const char *type, void *data, sp_destroy destroy)
{
	if (!type || strlen(type) >= sizeof(sp_value::type) || !data ||
		!destroy)
		return nullptr;
	sp_value *value = allocate(type, OBJECT, 0);
	if (value)
		value->as.object = {data, destroy};
	return value;
}

sp_value *sp_make_object(const char *type, void *data, sp_destroy destroy)
{
	return sp_type_name(type) && strchr(type, '.') ?
		make_object(type, data, destroy) : nullptr;
}

sp_value *sp_make_typed_object(
	const sp_type_descriptor *type, void *data, sp_destroy destroy)
{
	if (!type || !sp_type_name(type->name) || sp_core_type(type->name) ||
		!strcmp(type->name, "any"))
		return nullptr;
	return make_object(type->name, data, destroy);
}

sp_value *sp_make_builtin_object(
	const char *type, void *data, sp_destroy destroy)
{
	return make_object(type, data, destroy);
}

const void *sp_get_object(const sp_value *value, const char *type)
{
	return has_form(value, OBJECT) && type && !strcmp(value->type, type)
		       ? value->as.object.data
		       : nullptr;
}
