#include "composite.h"
#include "internal.h"
#include "memory.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct type_string {
	type_string *next;
	size_t refs;
	type_string *members[3];
	char text[1];
};

static pthread_mutex_t names_mutex = PTHREAD_MUTEX_INITIALIZER;
static type_string *names[257];

static size_t name_bucket(const char *type)
{
	size_t hash = 5381;
	for (; *type; ++type)
		hash = (hash * 33) ^ static_cast<unsigned char>(*type);
	return hash % SP_COUNT(names);
}

static void release_name(type_string *entry)
{
	if (--entry->refs)
		return;
	type_string **link = names + name_bucket(entry->text);
	while (*link != entry)
		link = &(*link)->next;
	*link = entry->next;
	for (type_string *member : entry->members)
		if (member)
			release_name(member);
	free(entry);
}

/* The mutex protects names and their member references. Compile a long
 * signature's nested types once, so a plugin can build inner wrappers
 * during its callback without allocating type metadata. */
static type_string *retain_name(const char *type)
{
	size_t bucket = name_bucket(type);
	for (type_string *entry = names[bucket]; entry; entry = entry->next) {
		if (strcmp(entry->text, type))
			continue;
		if (entry->refs == SIZE_MAX)
			return nullptr;
		++entry->refs;
		return entry;
	}
	if (sp_memory_has_current())
		return nullptr;
	auto *entry = static_cast<type_string *>(
		calloc(1, sizeof(type_string) + strlen(type)));
	if (!entry)
		return nullptr;
	sp_type_part parts[3];
	size_t count = 0;
	char member[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length;
	if (!sp_composite_parts(type, parts, &count)) {
		count = 0;
		if (sp_list_type(type, member, sizeof(member), &length)) {
			count = 1;
			parts[0] = {type, strlen(member)};
		}
	}
	for (size_t i = 0; i < count; ++i) {
		if (parts[i].size <= SP_TYPE_MAX_BYTES)
			continue;
		memcpy(member, parts[i].data, parts[i].size);
		member[parts[i].size] = 0;
		entry->members[i] = retain_name(member);
		if (!entry->members[i]) {
			for (size_t j = 0; j < i; ++j)
				if (entry->members[j])
					release_name(entry->members[j]);
			free(entry);
			return nullptr;
		}
	}
	strcpy(entry->text, type);
	entry->refs = 1;
	entry->next = names[bucket];
	names[bucket] = entry;
	return entry;
}

const char *sp_type_intern(const char *type)
{
	if (!type || !*type || strlen(type) > SP_TYPE_EXPRESSION_MAX_BYTES)
		return nullptr;
	pthread_mutex_lock(&names_mutex);
	type_string *entry = retain_name(type);
	pthread_mutex_unlock(&names_mutex);
	return entry ? entry->text : nullptr;
}

void sp_type_release(const char *interned)
{
	if (!interned)
		return;
	auto *entry = reinterpret_cast<type_string *>(
		const_cast<char *>(interned) - offsetof(type_string, text));
	pthread_mutex_lock(&names_mutex);
	release_name(entry);
	pthread_mutex_unlock(&names_mutex);
}

static bool letter(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool digit(char c)
{
	return c >= '0' && c <= '9';
}

static bool identifier_char(char c)
{
	return letter(c) || digit(c) || c == '_' || c == '-';
}

/* Parse in one pass over an expression. Only the outermost composite
 * records spans; recursive calls validate every member and array suffix. */
static bool parse(const char **cursor, bool fixed, bool generic, size_t depth,
	sp_type_part *parts, size_t *part_count)
{
	if (depth >= SP_VALUE_MAX_DEPTH)
		return false;
	const char *p = *cursor;
	bool optional = !strncmp(p, "optional<", 9);
	size_t count = 0;
	if (optional || !strncmp(p, "tuple<", 6)) {
		p += optional ? 9 : 6;
		do {
			const char *member = p;
			if (count == 3 || !parse(&p, fixed, generic,
				depth + 1, nullptr, nullptr))
				return false;
			if (parts)
				parts[count] = {member, size_t(p - member)};
			++count;
			if (*p != ',')
				break;
			++p;
		} while (true);
		if (*p++ != '>' || (optional ? count != 1 : count < 2))
			return false;
	} else if (!strncmp(p, "record<", 7)) {
		p += 7;
		const char *start = p;
		if (!letter(*p) && *p != '_')
			return false;
		while (identifier_char(*p))
			++p;
		if (size_t(p - start) > 20 || *p++ != '>')
			return false;
	} else if (generic && *p == '$') {
		const char *start = ++p;
		if (!letter(*p))
			return false;
		while (identifier_char(*p))
			++p;
		if (size_t(p - start) > SP_TYPE_MAX_BYTES)
			return false;
	} else {
		const char *start = p;
		for (;;) {
			if (*p < 'a' || *p > 'z')
				return false;
			do {
				++p;
			} while ((*p >= 'a' && *p <= 'z') || digit(*p) ||
				 *p == '_' || *p == '-');
			if (*p != '.')
				break;
			++p;
		}
		size_t n = size_t(p - start);
		if (n > SP_TYPE_MAX_BYTES || (n == 5 && !memcmp(start,
			"tuple", 5)) || (n == 8 && !memcmp(start, "optional",
			8)) || (n == 3 && !memcmp(start, "any", 3)))
			return false;
	}
	while (*p == '[') {
		count = 0;
		++p;
		if (*p == ']') {
			if (fixed)
				return false;
		} else {
			if (!digit(*p) || (*p == '0' && p[1] != ']'))
				return false;
			size_t length = 0;
			const size_t maximum = (SIZE_MAX -
				sp_value_storage_size()) / sizeof(sp_value *);
			while (digit(*p)) {
				size_t d = static_cast<size_t>(*p++ - '0');
				if (length > (maximum - d) / 10)
					return false;
				length = length * 10 + d;
			}
			if (*p != ']')
				return false;
		}
		++p;
	}
	if (part_count)
		*part_count = count;
	*cursor = p;
	return true;
}

static bool parse_type(const char *type, bool fixed, bool generic,
	sp_type_part *parts, size_t *count)
{
	return type && strlen(type) <= SP_TYPE_EXPRESSION_MAX_BYTES &&
	       parse(&type, fixed, generic, 0, parts, count) && !*type;
}

bool sp_type(const char *type)
{
	return parse_type(type, false, false, nullptr, nullptr);
}

bool sp_fixed_type(const char *type)
{
	return parse_type(type, true, false, nullptr, nullptr);
}

bool sp_composite_parts(const char *type, sp_type_part parts[3], size_t *count)
{
	return count && type && (!strncmp(type, "tuple<", 6) ||
		!strncmp(type, "optional<", 9)) &&
		parse_type(type, false, true, parts, count) && *count;
}

size_t sp_composite_arity(const char *type)
{
	size_t count = 0;
	return sp_composite_parts(type, nullptr, &count) ? count : 0;
}

bool sp_composite_member(const char *type, size_t index, char *out,
	size_t capacity)
{
	sp_type_part parts[3];
	size_t count = 0;
	if (!out || !sp_composite_parts(type, parts, &count) ||
		index >= count || parts[index].size >= capacity)
		return false;
	memmove(out, parts[index].data, parts[index].size);
	out[parts[index].size] = 0;
	return true;
}

bool sp_composite_path(const char *type, const char *path, char *member)
{
	if (!path || !type || !member ||
	    strlen(type) > SP_TYPE_EXPRESSION_MAX_BYTES)
		return false;
	while (*path) {
		if (*path == '*') {
			char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			if (!sp_item_type(type, item, sizeof(item)))
				return false;
			strcpy(member, item);
		} else if (*path < '0' || *path > '2' ||
		    !sp_composite_member(type, *path - '0', member,
			    SP_TYPE_EXPRESSION_MAX_BYTES + 1))
			return false;
		type = member;
		++path;
	}
	if (type != member)
		strcpy(member, type);
	return true;
}
