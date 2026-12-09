#include "record.h"

#include <stdlib.h>
#include <string.h>

struct record_value {
	size_t count;
};

static void destroy_record(void *data)
{
	const auto *record = static_cast<record_value *>(data);
	auto fields = reinterpret_cast<const sp_value *const *>(record + 1);
	for (size_t i = 0; i < record->count; ++i)
		sp_value_release(fields[i]);
	sp_deallocate(data);
}

sp_value *sp_make_record(const sp_record *schema, const sp_value *const *fields)
{
	size_t count = schema->field_count;
	for (size_t i = 0; i < count; ++i) {
		if (!fields[i] && schema->fields[i].optional)
			continue;
		if (!sp_matches(
			    schema->fields[i].type, sp_value_type(fields[i])))
			return nullptr;
	}
	auto *record = static_cast<record_value *>(
		sp_allocate(sizeof(record_value) + count * sizeof(*fields)));
	if (!record)
		return nullptr;
	record->count = count;
	auto **members = reinterpret_cast<const sp_value **>(record + 1);
	for (size_t i = 0; i < count; ++i)
		members[i] = sp_value_retain(fields[i]);
	sp_value *value =
		sp_make_builtin_object(schema->type, record, destroy_record);
	if (!value)
		destroy_record(record);
	return value;
}

const sp_value *sp_record_item(
	const sp_value *value, const char *type, size_t index)
{
	const auto *record =
		static_cast<const record_value *>(sp_get_object(value, type));
	if (!record || index >= record->count)
		return nullptr;
	auto fields = reinterpret_cast<const sp_value *const *>(record + 1);
	return fields[index];
}
