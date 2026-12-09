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

size_t sp_record_storage_size(size_t count)
{
	return count <= (SIZE_MAX - sizeof(record_value)) / sizeof(sp_value *) ?
		sizeof(record_value) + count * sizeof(sp_value *) : 0;
}

static sp_value *make_record(const sp_record *schema,
	const sp_value *const *fields, bool fixed, size_t value_class,
	size_t data_class)
{
	size_t count = schema->field_count;
	size_t size = sp_record_storage_size(count);
	if (!size)
		return nullptr;
	for (size_t i = 0; i < count; ++i) {
		if (!fields[i] && schema->fields[i].optional)
			continue;
		if (!sp_matches(
			    schema->fields[i].type, sp_value_type(fields[i])))
			return nullptr;
	}
	auto *record = static_cast<record_value *>(fixed ?
		sp_allocate_class(data_class, size) : sp_allocate(size));
	if (!record)
		return nullptr;
	record->count = count;
	auto **members = reinterpret_cast<const sp_value **>(record + 1);
	for (size_t i = 0; i < count; ++i)
		members[i] = sp_internal_value_retain(fields[i]);
	sp_value *value = fixed ? sp_make_builtin_object_class(schema->type,
		record, destroy_record, value_class) :
		sp_make_builtin_object(schema->type, record, destroy_record);
	if (!value)
		destroy_record(record);
	return value;
}

sp_value *sp_make_record(const sp_record *schema, const sp_value *const *fields)
{
	return make_record(schema, fields, false, 0, 0);
}

sp_value *sp_make_record_class(const sp_record *schema,
	const sp_value *const *fields, size_t value_class, size_t data_class)
{
	return make_record(schema, fields, true, value_class, data_class);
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
