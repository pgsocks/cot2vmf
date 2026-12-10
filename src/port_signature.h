#ifndef STREAM_PIPELINE_PORT_SIGNATURE_H
#define STREAM_PIPELINE_PORT_SIGNATURE_H

#include "composite.h"
#include "internal.h"

#include <stdio.h>
#include <string.h>

struct type_substitutions {
	char names[26][SP_TYPE_EXPRESSION_MAX_BYTES + 1];
};

inline bool type_parameter(const char *name)
{
	return name && name[0] == '$' && name[1] >= 'A' && name[1] <= 'Z' &&
	       !name[2];
}

inline bool generic_signature(const char *name)
{
	return name && strchr(name, '$') && !strstr(name, "$type");
}

inline bool valid_signature(const char *type)
{
	if (!type || strlen(type) > SP_TYPE_EXPRESSION_MAX_BYTES)
		return false;
	if (type_parameter(type))
		return true;
	char member[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t count = sp_composite_arity(type);
	if (count) {
		for (size_t i = 0; i < count; ++i)
			if (!sp_composite_member(type, i, member,
			                         sizeof(member)) ||
			    !valid_signature(member))
				return false;
		return true;
	}
	size_t length;
	if (sp_list_type(type, member, sizeof(member), &length))
		return valid_signature(member);
	return sp_type(type);
}

inline bool infer_signature(type_substitutions *sub, const char *pattern,
	const char *actual, bool allow_lift)
{
	char inner[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	char concrete[sizeof(inner)];
	if (type_parameter(pattern)) {
		char *bound = sub->names[pattern[1] - 'A'];
		if (*bound)
			return !strcmp(bound, actual);
		size_t n = strlen(actual);
		if (n >= sizeof(inner))
			return false;
		memcpy(bound, actual, n + 1);
		return true;
	}
	size_t count = sp_composite_arity(pattern);
	if (count == 1 && allow_lift && sp_composite_arity(actual) != 1)
		return sp_composite_member(pattern, 0, inner, sizeof(inner)) &&
		       infer_signature(sub, inner, actual, false);
	if (count) {
		if (sp_composite_arity(actual) != count)
			return false;
		for (size_t i = 0; i < count; ++i)
			if (!sp_composite_member(pattern, i, inner,
			                         sizeof(inner)) ||
			    !sp_composite_member(actual, i, concrete,
			                         sizeof(concrete)) ||
			    !infer_signature(sub, inner, concrete, false))
				return false;
		return true;
	}
	size_t expected_size, actual_size;
	if (sp_list_type(pattern, inner, sizeof(inner), &expected_size))
		return sp_list_type(actual, concrete, sizeof(concrete),
		                    &actual_size) &&
		       (expected_size == SP_LIST_DYNAMIC ||
		        expected_size == actual_size) &&
		       infer_signature(sub, inner, concrete, false);
	return !strcmp(pattern, actual);
}

inline bool substitute_signature(const type_substitutions *sub,
	const char *pattern, char *out, size_t capacity)
{
	size_t used = 0;
	while (*pattern) {
		const char *part = pattern++;
		size_t size = 1;
		if (*part == '$') {
			if (*pattern < 'A' || *pattern > 'Z')
				return false;
			part = sub->names[*pattern++ - 'A'];
			size = strlen(part);
			if (!size)
				return false;
		}
		if (size >= capacity - used)
			return false;
		memcpy(out + used, part, size);
		used += size;
	}
	out[used] = 0;
	return true;
}

#endif
