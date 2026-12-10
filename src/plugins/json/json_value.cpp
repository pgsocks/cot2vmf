#include "json_value.h"
#include "plugin_support.h"

#include <new>
#include <stdlib.h>
#include <string.h>

static sp_value *parse_json_literal(
	sp_settings json, const sp_literal_reader *, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(json);
	if (!doc) {
		sp_fail(diag, "invalid JSON literal");
		return nullptr;
	}
	return sp_json_from_doc(doc);
}

static const sp_type_descriptor json_type = {
	"json", SP_LITERAL_JSON, parse_json_literal};

struct json_view {
	size_t index;
	size_t content_bytes;
};

static void destroy_document(void *data)
{
	yyjson_doc_free(static_cast<yyjson_doc *>(data));
}

sp_status sp_json_register_backing(const sp_host_v5 *host)
{
	return host && host->add_backing_destructor ?
		host->add_backing_destructor(host->context, destroy_document) :
		SP_ERROR;
}

static sp_value *make_json(sp_backing *backing, size_t index,
	size_t content_bytes, bool fixed_class, size_t class_index)
{
	const json_view view = {index, content_bytes};
	const sp_type_memory memory = {sizeof(view), alignof(json_view)};
	return fixed_class ?
		sp_make_backed_object_class(&json_type, &memory, &view, backing,
			class_index) :
		sp_make_backed_object(&json_type, &memory, &view, backing);
}

static sp_value *json_from_doc(yyjson_doc *doc, bool fixed_class,
	size_t backing_class, size_t value_class)
{
	if (!yyjson_doc_get_root(doc)) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	size_t read_size = yyjson_doc_get_read_size(doc);
	size_t count = yyjson_doc_get_val_count(doc);
	if (read_size > SIZE_MAX - count) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	sp_backing *backing = fixed_class ?
		sp_backing_create_class(doc, destroy_document, backing_class) :
		sp_backing_create(doc, destroy_document);
	if (!backing) {
		yyjson_doc_free(doc);
		return nullptr;
	}
	sp_value *value = make_json(backing, 0, read_size + count,
		fixed_class, value_class);
	sp_backing_release(backing);
	return value;
}

sp_value *sp_json_from_doc(yyjson_doc *doc)
{
	return json_from_doc(doc, false, 0, 0);
}

sp_value *sp_json_from_doc_class(yyjson_doc *doc, size_t backing_class,
	size_t value_class)
{
	return json_from_doc(doc, true, backing_class, value_class);
}

sp_value *sp_json_from_mut(yyjson_mut_doc *doc)
{
	yyjson_doc *copy =
		doc ? yyjson_mut_doc_imut_copy(doc, nullptr) : nullptr;
	yyjson_mut_doc_free(doc);
	return sp_json_from_doc(copy);
}

sp_value *sp_json_from_mut_class(yyjson_mut_doc *doc, size_t backing_class,
	size_t value_class)
{
	yyjson_doc *copy =
	        doc ? yyjson_mut_doc_imut_copy(doc, nullptr) : nullptr;
	yyjson_mut_doc_free(doc);
	return sp_json_from_doc_class(copy, backing_class, value_class);
}

struct alignas(max_align_t) json_storage {
	size_t capacity;
	size_t used;
	size_t end;
	bool owns_document;
};

static void *json_alloc(void *context, size_t size)
{
	auto *store = static_cast<json_storage *>(context);
	size_t pad = -store->used % alignof(max_align_t);
	size_t free = store->end - store->used;
	if (pad > free || size > free - pad)
		return nullptr;
	store->used += pad;
	auto *result = reinterpret_cast<char *>(store + 1) + store->used;
	store->used += size;
	return result;
}

static void *json_resize(void *context, void *ptr, size_t old, size_t size)
{
	auto *store = static_cast<json_storage *>(context);
	auto *base = reinterpret_cast<char *>(store + 1);
	if (old > store->used || ptr != base + (store->used - old) ||
		size > store->end - (store->used - old))
		return nullptr;
	store->used = store->used - old + size;
	return ptr;
}

static void json_free(void *context, void *ptr)
{
	auto *store = static_cast<json_storage *>(context);
	/* yyjson releases the document (the first allocation) last. */
	if (store->owns_document && ptr == store + 1)
		sp_deallocate(store);
}

static yyjson_alc json_allocator(json_storage *store)
{
	return {json_alloc, json_resize, json_free, store};
}

bool sp_json_builder_sizes(size_t limit, size_t *scratch, size_t *retained)
{
	/* A compact document needs at least two bytes per node after the
	 * first. All string bytes and their terminators fit the wire limit.
	 */
	size_t nodes = limit / 2 + 1;
	const size_t header = sizeof(json_storage) + sizeof(yyjson_mut_doc) +
		sizeof(yyjson_mut_val) + 3 * alignof(max_align_t);
	if (limit > SIZE_MAX - header ||
		nodes > (SIZE_MAX - header - limit) / sizeof(yyjson_mut_val))
		return false;
	*scratch = header + nodes * sizeof(yyjson_mut_val) + limit;
	/* yyjson's scalar writer can reserve six escaped bytes per byte.
	 * It reuses the construction slot after the immutable copy.
	 */
	if (limit > (SIZE_MAX - sizeof(json_storage) - 128) / 6)
		return false;
	size_t writer = sizeof(json_storage) + limit * 6 + 128;
	if (*scratch < writer)
		*scratch = writer;
	const size_t prefix = sizeof(json_storage) + sizeof(yyjson_doc) +
		sizeof(yyjson_val) + alignof(max_align_t);
	if (limit > SIZE_MAX - prefix ||
		nodes > (SIZE_MAX - prefix - limit) / sizeof(yyjson_val))
		return false;
	*retained = prefix + nodes * sizeof(yyjson_val) + limit;
	return true;
}

static json_storage *json_block(size_t size, size_t slot)
{
	auto *store = static_cast<json_storage *>(
		sp_allocate_class(slot, size));
	if (store) {
		size_t bytes = size - sizeof(*store);
		new (store) json_storage{bytes, 0, bytes, false};
	}
	return store;
}

yyjson_mut_doc *sp_json_builder_begin(size_t limit, size_t scratch_class)
{
	size_t scratch, retained;
	if (!sp_json_builder_sizes(limit, &scratch, &retained))
		return nullptr;
	json_storage *store = json_block(scratch, scratch_class);
	if (!store)
		return nullptr;
	yyjson_alc alc = json_allocator(store);
	yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
	if (!doc || !yyjson_mut_doc_set_val_pool_size(doc, limit / 2 + 1)) {
		yyjson_mut_doc_free(doc);
		sp_deallocate(store);
		return nullptr;
	}
	store->owns_document = true;
	return doc;
}

char *sp_json_builder_string(yyjson_mut_doc *doc, size_t bytes)
{
	auto *store = static_cast<json_storage *>(doc->alc.ctx);
	if (bytes >= store->end - store->used)
		return nullptr;
	store->end -= bytes + 1;
	char *text = reinterpret_cast<char *>(store + 1) + store->end;
	text[bytes] = '\0';
	return text;
}

static bool json_fits(yyjson_doc *doc, size_t limit, json_storage *scratch)
{
	yyjson_alc alc = json_allocator(scratch);
	yyjson_val *val = yyjson_doc_get_root(doc);
	for (size_t i = 0; i < yyjson_doc_get_val_count(doc); ++i, ++val) {
		size_t bytes = 0;
		if (yyjson_is_ctn(val)) {
			size_t count = yyjson_get_len(val);
			/* Brackets, commas and the colon after each key. */
			bytes = count ? count + 1 : 2;
			if (yyjson_is_obj(val))
				bytes += count;
		} else {
			scratch->used = 0;
			if (!yyjson_val_write_opts(val, 0, &alc, &bytes,
				nullptr))
				return false;
		}
		if (bytes > limit)
			return false;
		limit -= bytes;
	}
	return true;
}

sp_value *sp_json_builder_finish(yyjson_mut_doc *doc, size_t limit,
	size_t document_class, size_t backing_class, size_t value_class,
	sp_diagnostic *diag)
{
	size_t scratch_bytes, retained;
	if (!doc || !sp_json_builder_sizes(limit, &scratch_bytes, &retained)) {
		yyjson_mut_doc_free(doc);
		sp_fail(diag, "invalid JSON report builder");
		return nullptr;
	}
	json_storage *store = json_block(retained, document_class);
	if (!store) {
		yyjson_mut_doc_free(doc);
		sp_fail(diag, "could not allocate JSON report storage");
		return nullptr;
	}
	auto *scratch = static_cast<json_storage *>(doc->alc.ctx);
	yyjson_alc alc = json_allocator(store);
	yyjson_doc *copy = yyjson_mut_doc_imut_copy(doc, &alc);
	scratch->owns_document = false;
	yyjson_mut_doc_free(doc);
	scratch->end = scratch->capacity;
	bool fits = copy && json_fits(copy, limit, scratch);
	sp_deallocate(scratch);
	if (!fits) {
		yyjson_doc_free(copy);
		sp_deallocate(store);
		sp_fail(diag, "JSON report exceeds max_json_bytes");
		return nullptr;
	}
	store->owns_document = true;
	sp_value *value =
		sp_json_from_doc_class(copy, backing_class, value_class);
	if (!value)
		sp_fail(diag, "could not allocate JSON report value");
	return value;
}

yyjson_val *sp_get_json(const sp_value *value)
{
	auto *view =
		static_cast<const json_view *>(sp_get_object(value, "json"));
	auto *doc = const_cast<yyjson_doc *>(static_cast<const yyjson_doc *>(
		sp_unsafe_get_backing(value, "json")));
	if (!view || !doc || view->index >= yyjson_doc_get_val_count(doc))
		return nullptr;
	return yyjson_doc_get_root(doc) + view->index;
}

static sp_value *json_child(const sp_value *parent, yyjson_val *child,
	bool fixed_class, size_t class_index)
{
	sp_backing *backing = sp_unsafe_get_backing_handle(parent, "json");
	const auto *view = static_cast<const json_view *>(
		sp_get_object(parent, "json"));
	const auto *doc = static_cast<const yyjson_doc *>(
		sp_unsafe_get_backing(parent, "json"));
	if (!backing || !view || !doc || !child)
		return nullptr;
	auto *mutable_doc = const_cast<yyjson_doc *>(doc);
	uintptr_t start = reinterpret_cast<uintptr_t>(
		yyjson_doc_get_root(mutable_doc));
	uintptr_t address = reinterpret_cast<uintptr_t>(child);
	if (address < start || (address - start) % sizeof(yyjson_val))
		return nullptr;
	size_t index = (address - start) / sizeof(yyjson_val);
	return index < yyjson_doc_get_val_count(mutable_doc) ?
		make_json(backing, index, view->content_bytes, fixed_class,
			class_index) : nullptr;
}

sp_value *sp_json_child(const sp_value *parent, yyjson_val *child)
{
	return json_child(parent, child, false, 0);
}

sp_value *sp_json_child_class(const sp_value *parent, yyjson_val *child,
	size_t value_class)
{
	return json_child(parent, child, true, value_class);
}

bool sp_json_content_bound(const sp_value *value, size_t *size)
{
	const auto *view = static_cast<const json_view *>(
		sp_get_object(value, "json"));
	if (!size || !view || !sp_get_json(value))
		return false;
	*size = view->content_bytes;
	return true;
}

size_t sp_json_view_allocation_size()
{
	return sp_backed_object_allocation_size(sizeof(json_view));
}

size_t sp_json_view_size()
{
	return sizeof(json_view);
}

sp_status sp_json_register_type(const sp_host_v3 *host)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_type)
		return SP_ERROR;
	return host->add_type(host->context, &json_type);
}

sp_status sp_json_register_type_v4(const sp_host_v4 *host)
{
	if (!host || host->abi_version != SP_ABI_V4)
		return SP_ERROR;
	static const sp_type_memory memory = {
		sizeof(json_view), alignof(json_view)};
	return host->add_type(host->context, &json_type) == SP_OK
		? host->add_type_memory(host->context, &json_type, &memory)
		: SP_ERROR;
}

sp_json_scalar_kind sp_json_scalar_type(const char *type)
{
	if (!type)
		return SP_JSON_NOT_SCALAR;
	if (!strcmp(type, "bool"))
		return SP_JSON_BOOL;
	if (!strcmp(type, "text"))
		return SP_JSON_TEXT;
	if (!strcmp(type, "i64"))
		return SP_JSON_I64;
	if (!strcmp(type, "u64"))
		return SP_JSON_U64;
	if (!strcmp(type, "f64"))
		return SP_JSON_F64;
	return SP_JSON_NOT_SCALAR;
}

static bool float_matches(yyjson_val *value)
{
	double rounded = yyjson_get_num(value);
	if (yyjson_is_uint(value))
		return rounded < 0x1p64 &&
		       static_cast<uint64_t>(rounded) == yyjson_get_uint(value);
	if (yyjson_is_sint(value))
		return rounded >= -0x1p63 && rounded < 0x1p63 &&
		       static_cast<int64_t>(rounded) == yyjson_get_sint(value);
	return yyjson_is_real(value);
}

bool sp_json_scalar_matches(sp_json_scalar_kind kind, yyjson_val *value)
{
	switch (kind) {
	case SP_JSON_BOOL:
		return yyjson_is_bool(value);
	case SP_JSON_TEXT:
		return yyjson_is_str(value);
	case SP_JSON_I64:
		return yyjson_is_sint(value) ||
		       (yyjson_is_uint(value) &&
			yyjson_get_uint(value) <= INT64_MAX);
	case SP_JSON_U64:
		return yyjson_is_uint(value);
	case SP_JSON_F64:
		return float_matches(value);
	case SP_JSON_NOT_SCALAR:
		return false;
	}
	return false;
}

sp_value *sp_json_to_scalar(sp_json_scalar_kind kind, yyjson_val *value)
{
	if (!sp_json_scalar_matches(kind, value))
		return nullptr;
	switch (kind) {
	case SP_JSON_BOOL:
		return sp_make_bool(yyjson_get_bool(value));
	case SP_JSON_TEXT:
		return sp_make_text(
			yyjson_get_str(value), yyjson_get_len(value));
	case SP_JSON_I64:
		return sp_make_i64(yyjson_get_sint(value));
	case SP_JSON_U64:
		return sp_make_u64(yyjson_get_uint(value));
	case SP_JSON_F64:
		return sp_make_f64(yyjson_get_num(value));
	case SP_JSON_NOT_SCALAR:
		return nullptr;
	}
	return nullptr;
}

sp_value *sp_json_to_scalar_class(sp_json_scalar_kind kind, yyjson_val *value,
	size_t class_index)
{
	if (!sp_json_scalar_matches(kind, value))
		return nullptr;
	switch (kind) {
	case SP_JSON_BOOL:
		return sp_make_bool_class(yyjson_get_bool(value), class_index);
	case SP_JSON_TEXT:
		return sp_make_text_class(yyjson_get_str(value),
			yyjson_get_len(value), class_index);
	case SP_JSON_I64:
		return sp_make_i64_class(yyjson_get_sint(value), class_index);
	case SP_JSON_U64:
		return sp_make_u64_class(yyjson_get_uint(value), class_index);
	case SP_JSON_F64:
		return sp_make_f64_class(yyjson_get_num(value), class_index);
	case SP_JSON_NOT_SCALAR:
		return nullptr;
	}
	return nullptr;
}
