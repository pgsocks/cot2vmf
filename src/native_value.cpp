#include "internal.h"
#include "composite.h"
#include "memory.h"

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum representation : unsigned char {
	BOOLEAN,
	SIGNED,
	UNSIGNED,
	REAL,
	TEXT,
	OCTETS,
	BITS,
	BUFFERED_BYTES,
	SEQUENCE,
	OBJECT,
	INLINE_OBJECT,
	BACKED_OBJECT
};

struct sp_backing {
	size_t references;
	void *data;
	sp_backing_lease *lease;
	sp_backing *delegate;
};

struct sp_backing_lease {
	size_t references;
	sp_destroy destroy;
	void *module;
	sp_backing_lease *next;
};

static sp_backing_lease *deferred_backing_leases;

struct alignas(max_align_t) sp_value {
	mutable size_t references;
	union {
		char atom[SP_TYPE_MAX_BYTES + 1];
		const char *signature;
	};
	representation form;
	bool interned;
	bool tail_label;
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
			const sp_value *base;
			const uint8_t *data;
			size_t size;
		} buffered;
		struct {
			size_t count;
			const sp_value *base;
			size_t offset;
		} sequence;
		struct {
			void *data;
			sp_destroy destroy;
			void *(*copy)(const void *data);
		} object;
		struct {
			size_t size;
			sp_backing *backing;
		} backed;
	} as;
};

struct utf8_state {
	uint8_t remaining;
	uint8_t lower;
	uint8_t upper;
};

struct sp_buffer_builder {
	sp_buffer_region region;
	size_t reserved;
	bool pending;
	utf8_state utf8;
};

size_t sp_buffer_value_allocation_size(void)
{
	return sizeof(sp_value) + sizeof(sp_buffer_builder);
}

static sp_value *make_object(const char *type, void *data, sp_destroy destroy,
	void *(*copy)(const void *data));

size_t sp_value_storage_size()
{
	return sizeof(sp_value);
}

size_t sp_backing_allocation_size(void)
{
	return sizeof(sp_backing);
}

size_t sp_value_allocation_size(size_t payload_size)
{
	return payload_size <= SIZE_MAX - sizeof(sp_value) ?
		sizeof(sp_value) + payload_size : 0;
}

size_t sp_backed_object_allocation_size(size_t payload_size)
{
	return sp_value_allocation_size(payload_size);
}

static bool pin_backing_destructor(sp_destroy destroy, void **module)
{
	Dl_info info = {};
	if (!dladdr(reinterpret_cast<const void *>(destroy), &info) ||
		!info.dli_fname)
		return false;
	*module = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
	if (*module)
		return true;
	struct stat executable = {};
	struct stat owner = {};
	return !stat("/proc/self/exe", &executable) &&
		!stat(info.dli_fname, &owner) &&
		executable.st_dev == owner.st_dev &&
		executable.st_ino == owner.st_ino;
}

sp_backing_lease *sp_backing_lease_create(void (*destroy)(void *))
{
	if (!destroy)
		return nullptr;
	auto *lease = static_cast<sp_backing_lease *>(
		malloc(sizeof(sp_backing_lease)));
	if (!lease)
		return nullptr;
	void *module = nullptr;
	if (!pin_backing_destructor(destroy, &module)) {
		free(lease);
		return nullptr;
	}
	*lease = {1, destroy, module, nullptr};
	return lease;
}

static sp_backing_lease *retain_backing_lease(sp_backing_lease *lease)
{
	if (lease)
		__atomic_add_fetch(&lease->references, 1, __ATOMIC_RELAXED);
	return lease;
}

void sp_backing_lease_release(sp_backing_lease *lease)
{
	if (!lease ||
		__atomic_sub_fetch(&lease->references, 1, __ATOMIC_ACQ_REL))
		return;
	if (sp_memory_has_current()) {
		/* dlclose may acquire the loader lock. Defer it until a pool
		 * or runtime teardown outside the current callback. */
		sp_backing_lease *head = __atomic_load_n(
			&deferred_backing_leases, __ATOMIC_RELAXED);
		do {
			lease->next = head;
		} while (!__atomic_compare_exchange_n(
		        &deferred_backing_leases, &head, lease, true,
		        __ATOMIC_RELEASE, __ATOMIC_RELAXED));
		return;
	}
	void *module = lease->module;
	free(lease);
	if (module)
		dlclose(module);
}

void sp_backing_leases_drain()
{
	if (sp_memory_has_current())
		return;
	sp_backing_lease *lease = __atomic_exchange_n(
		&deferred_backing_leases, nullptr, __ATOMIC_ACQUIRE);
	while (lease) {
		sp_backing_lease *next = lease->next;
		void *module = lease->module;
		free(lease);
		if (module)
			dlclose(module);
		lease = next;
	}
}

bool sp_backing_lease_matches(const sp_backing_lease *lease,
	void (*destroy)(void *))
{
	return lease && lease->destroy == destroy;
}

static sp_backing_lease *acquire_backing_lease(sp_destroy destroy)
{
	bool account_active = false;
	sp_backing_lease *lease =
		sp_memory_find_backing_lease(destroy, &account_active);
	return account_active ? retain_backing_lease(lease) :
		sp_backing_lease_create(destroy);
}

sp_backing *sp_backing_create(void *data, void (*destroy)(void *))
{
	if (!data || !destroy)
		return nullptr;
	auto *backing = static_cast<sp_backing *>(
		sp_allocate(sizeof(sp_backing)));
	if (!backing)
		return nullptr;
	sp_backing_lease *lease = acquire_backing_lease(destroy);
	if (!lease) {
		sp_deallocate(backing);
		return nullptr;
	}
	*backing = {1, data, lease, nullptr};
	return backing;
}

sp_backing *sp_backing_create_class(void *data, void (*destroy)(void *),
	size_t class_index)
{
	if (!data || !destroy)
		return nullptr;
	auto *backing = static_cast<sp_backing *>(
		sp_allocate_class(class_index, sizeof(sp_backing)));
	if (!backing)
		return nullptr;
	sp_backing_lease *lease = acquire_backing_lease(destroy);
	if (!lease) {
		sp_deallocate(backing);
		return nullptr;
	}
	*backing = {1, data, lease, nullptr};
	return backing;
}

sp_backing *sp_backing_retain(sp_backing *backing)
{
	if (backing)
		__atomic_add_fetch(&backing->references, 1, __ATOMIC_RELAXED);
	return backing;
}

bool sp_backing_is_unique(const sp_backing *backing)
{
	return backing &&
		__atomic_load_n(&backing->references, __ATOMIC_ACQUIRE) == 1;
}

void sp_backing_release(sp_backing *backing)
{
	if (!backing ||
		__atomic_sub_fetch(&backing->references, 1, __ATOMIC_ACQ_REL))
		return;
	sp_backing_lease *lease = backing->lease;
	if (backing->delegate)
		sp_backing_release(backing->delegate);
	else
		lease->destroy(backing->data);
	sp_deallocate(backing);
	sp_backing_lease_release(lease);
}

bool sp_backing_memory_required(size_t count, size_t *required)
{
	if (count > SIZE_MAX / sizeof(sp_backing))
		return false;
	return sp_memory_required(count * sizeof(sp_backing), count, required);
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
		const size_t maximum = (SIZE_MAX - sizeof(sp_value)) /
			sizeof(sp_value *);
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
	if (!type || strlen(type) > SP_TYPE_MAX_BYTES ||
	    !strcmp(type, "tuple") || !strcmp(type, "optional"))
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
		"octets", "bits"};
	if (!type)
		return false;
	for (const char *name : names)
		if (!strcmp(type, name))
			return true;
	return false;
}

bool sp_matches(const char *type, const char *actual)
{
	return actual && (!strcmp(type, "any") || !strcmp(type, actual));
}

static sp_value *initialize_value(sp_value *value, const char *type,
	representation form)
{
	if (!value)
		return nullptr;
	value->tail_label = false;
	value->interned = strlen(type) >= sizeof(value->atom);
	if (value->interned) {
		value->signature = sp_type_intern(type);
		if (!value->signature) {
			sp_deallocate(value);
			return nullptr;
		}
	} else {
		strcpy(value->atom, type);
	}
	value->references = 1;
	value->form = form;
	value->depth = 0;
	return value;
}

static sp_value *allocate(const char *type, representation form, size_t extra)
{
	if (extra > SIZE_MAX - sizeof(sp_value))
		return nullptr;
	auto *value = static_cast<sp_value *>(
		sp_allocate(sizeof(sp_value) + extra));
	return initialize_value(value, type, form);
}

static sp_value *allocate_class(const char *type, representation form,
	size_t extra, size_t class_index)
{
	size_t size = sp_value_allocation_size(extra);
	if (!size)
		return nullptr;
	auto *value =
	        static_cast<sp_value *>(sp_allocate_class(class_index, size));
	return initialize_value(value, type, form);
}

static bool has_form(const sp_value *value, representation form)
{
	return value && value->form == form;
}

const sp_value *sp_internal_value_retain(const sp_value *value)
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
	if (value->form == BUFFERED_BYTES) {
		if (value->as.buffered.base)
			sp_value_release(value->as.buffered.base);
		else {
			auto *builder = reinterpret_cast<sp_buffer_builder *>(
				const_cast<sp_value *>(value + 1));
			sp_memory_buffer_release(&builder->region);
		}
	}
	/* A producer can resume as soon as its backing becomes unique.
	 * Make this view's slot reusable before releasing that reference.
	 */
	sp_backing *backing = value->form == BACKED_OBJECT ?
		value->as.backed.backing : nullptr;
	if (value->interned)
		sp_type_release(value->signature);
	sp_deallocate(const_cast<sp_value *>(value));
	if (backing)
		sp_backing_release(backing);
}

const char *sp_value_type(const sp_value *value)
{
	if (!value)
		return nullptr;
	if (value->tail_label)
		return reinterpret_cast<const char *>(value + 1);
	return value->interned ? value->signature : value->atom;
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

sp_value *sp_make_bool_class(bool number, size_t class_index)
{
	sp_value *value = allocate_class("bool", BOOLEAN, 0, class_index);
	if (value)
		value->as.boolean = number;
	return value;
}

sp_value *sp_make_i64_class(int64_t number, size_t class_index)
{
	sp_value *value = allocate_class("i64", SIGNED, 0, class_index);
	if (value)
		value->as.signed_number = number;
	return value;
}

sp_value *sp_make_u64_class(uint64_t number, size_t class_index)
{
	sp_value *value = allocate_class("u64", UNSIGNED, 0, class_index);
	if (value)
		value->as.unsigned_number = number;
	return value;
}

sp_value *sp_make_f64_class(double number, size_t class_index)
{
	if (!isfinite(number))
		return nullptr;
	sp_value *value = allocate_class("f64", REAL, 0, class_index);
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

static bool utf8_feed(utf8_state *state, const uint8_t *data, size_t size)
{
	for (size_t i = 0; i < size; ++i) {
		uint8_t byte = data[i];
		if (state->remaining) {
			if (byte < state->lower || byte > state->upper)
				return false;
			--state->remaining;
			state->lower = 0x80;
			state->upper = 0xbf;
			continue;
		}
		if (byte < 0x80)
			continue;
		if (byte < 0xc2 || byte > 0xf4)
			return false;
		state->remaining = byte < 0xe0 ? 1 : byte < 0xf0 ? 2 : 3;
		state->lower = byte == 0xe0 ? 0xa0 : byte == 0xf0 ? 0x90 : 0x80;
		state->upper = byte == 0xed ? 0x9f : byte == 0xf4 ? 0x8f : 0xbf;
	}
	return true;
}

static bool utf8_valid(const uint8_t *data, size_t size)
{
	utf8_state state = {};
	return utf8_feed(&state, data, size) && !state.remaining;
}

static bool buffer_type(const char *type)
{
	return type && (!strcmp(type, "text") || !strcmp(type, "octets"));
}

static sp_value *buffer_value(sp_buffer_builder *builder)
{
	return reinterpret_cast<sp_value *>(builder) - 1;
}

sp_status sp_buffer_begin(const char *type, size_t class_index,
	sp_buffer_builder **out, sp_diagnostic *diag)
{
	if (out)
		*out = nullptr;
	if (!out || !buffer_type(type) || !sp_memory_buffer_enabled())
		return sp_fail(diag, "buffer requires a planned text or octets "
			"output");
	if (sp_memory_previous_root_owns_buffer())
		return SP_IDLE;
	if (sp_buffer_region *writer = sp_memory_current_writer()) {
		if (sp_memory_buffer_active(writer))
			return sp_fail(diag, "action already has a buffer builder");
		return SP_IDLE;
	}
	sp_value *value = allocate_class(type, BUFFERED_BYTES,
		sizeof(sp_buffer_builder), class_index);
	if (!value)
		return sp_fail(diag, "could not allocate buffer builder slot");
	auto *builder = reinterpret_cast<sp_buffer_builder *>(value + 1);
	*builder = {};
	if (!sp_memory_buffer_begin(&builder->region)) {
		sp_deallocate(value);
		return sp_fail(diag, "could not acquire shared byte buffer");
	}
	*out = builder;
	return SP_OK;
}

static sp_status reserve_buffer(sp_buffer_builder *builder, size_t bytes,
	uint8_t **out, size_t *capacity, sp_diagnostic *diag)
{
	if (out)
		*out = nullptr;
	if (capacity)
		*capacity = 0;
	if (!out || !builder || !sp_memory_buffer_active(&builder->region) ||
		builder->pending)
		return sp_fail(diag, "invalid buffer reservation");
	size_t available = sp_memory_buffer_room(&builder->region);
	if (bytes > available) {
		if (!capacity)
			return sp_fail(diag, "buffer_pool_bytes (%zu bytes) "
				"cannot fit %zu additional bytes",
				sp_memory_buffer_capacity(&builder->region),
				bytes);
		bytes = available;
	}
	builder->pending = true;
	builder->reserved = bytes;
	*out = builder->region.data + builder->region.size;
	if (capacity)
		*capacity = bytes;
	return SP_OK;
}

sp_status sp_buffer_reserve(sp_buffer_builder *builder, size_t bytes,
	uint8_t **out, sp_diagnostic *diag)
{
	return reserve_buffer(builder, bytes, out, nullptr, diag);
}

sp_status sp_buffer_reserve_up_to(sp_buffer_builder *builder, size_t maximum,
	uint8_t **out, size_t *capacity, sp_diagnostic *diag)
{
	if (!capacity) {
		if (out)
			*out = nullptr;
		return sp_fail(diag, "missing buffer reservation capacity");
	}
	return reserve_buffer(builder, maximum, out, capacity, diag);
}

sp_status sp_buffer_commit(sp_buffer_builder *builder, size_t used,
	sp_diagnostic *diag)
{
	if (!builder || !sp_memory_buffer_active(&builder->region) ||
		!builder->pending || used > builder->reserved)
		return sp_fail(diag, "invalid buffer commit");
	utf8_state state = builder->utf8;
	const uint8_t *start = builder->region.data + builder->region.size;
	if (!strcmp(sp_value_type(buffer_value(builder)), "text") &&
		!utf8_feed(&state, start, used))
		return sp_fail(diag, "invalid UTF-8 in buffered text");
	builder->utf8 = state;
	sp_memory_buffer_commit(&builder->region, used);
	builder->pending = false;
	return SP_OK;
}

sp_status sp_buffer_finish(sp_buffer_builder *builder, sp_value **out,
	sp_diagnostic *diag)
{
	if (out)
		*out = nullptr;
	if (!out || !builder || !sp_memory_buffer_active(&builder->region) ||
		builder->pending)
		return sp_fail(diag, "invalid buffer completion");
	if (builder->utf8.remaining)
		return sp_fail(diag, "incomplete UTF-8 in buffered text");
	sp_memory_buffer_finish(&builder->region);
	sp_value *value = buffer_value(builder);
	value->as.buffered = {nullptr, builder->region.data,
		builder->region.size};
	*out = value;
	return SP_OK;
}

static void detach_buffer(sp_buffer_builder *builder)
{
	sp_memory_buffer_finish(&builder->region);
	sp_memory_buffer_release(&builder->region);
	builder->region = {};
}

void sp_buffer_abort(sp_buffer_builder *builder)
{
	if (!builder)
		return;
	if (builder->region.pool)
		detach_buffer(builder);
	sp_deallocate(buffer_value(builder));
}

void sp_memory_abort_writer(sp_memory_pool *pool, sp_memory_account *account)
{
	sp_buffer_region *region = sp_memory_unfinished_buffer(pool);
	if (region && region->account == account)
		detach_buffer(reinterpret_cast<sp_buffer_builder *>(region));
}

bool sp_value_is_buffered(const sp_value *value)
{
	return has_form(value, BUFFERED_BYTES);
}

sp_value *sp_buffer_copy_bytes(const char *type, const void *data, size_t size,
	size_t class_index, sp_diagnostic *diag)
{
	if (!data && size) {
		sp_fail(diag, "missing bytes for buffered value");
		return nullptr;
	}
	sp_buffer_builder *builder = nullptr;
	sp_status start = sp_buffer_begin(type, class_index, &builder, diag);
	if (start != SP_OK) {
		if (start == SP_IDLE)
			sp_fail(diag, "shared byte buffer is busy");
		return nullptr;
	}
	uint8_t *destination = nullptr;
	sp_value *value = nullptr;
	if (sp_buffer_reserve(builder, size, &destination, diag) == SP_OK) {
		if (size)
			memcpy(destination, data, size);
		if (sp_buffer_commit(builder, size, diag) == SP_OK &&
			sp_buffer_finish(builder, &value, diag) == SP_OK)
			return value;
	}
	sp_buffer_abort(builder);
	return nullptr;
}

sp_value *sp_buffer_cast_class(const sp_value *input, const char *type,
	size_t class_index, sp_diagnostic *diag)
{
	if (!input || !buffer_type(sp_value_type(input)) ||
	    !buffer_type(type) ||
		!sp_memory_buffer_enabled()) {
		sp_fail(diag, "invalid buffered byte cast");
		return nullptr;
	}
	sp_span bytes = sp_get_span(input);
	if (!sp_value_is_buffered(input) || !sp_memory_owns_current(input))
		return sp_buffer_copy_bytes(type, bytes.data, bytes.size,
			class_index, diag);
	if (!strcmp(type, "text") && strcmp(sp_value_type(input), type) &&
		!utf8_valid(bytes.data, bytes.size)) {
		sp_fail(diag, "invalid UTF-8 in buffered text");
		return nullptr;
	}
	sp_value *alias = allocate_class(type, BUFFERED_BYTES, 0, class_index);
	if (!alias) {
		sp_fail(diag, "could not allocate buffered value slot");
		return nullptr;
	}
	const sp_value *base = input->as.buffered.base;
	alias->as.buffered = {sp_internal_value_retain(base ? base : input),
		bytes.data, bytes.size};
	return alias;
}

static sp_value *make_bytes(const char *type, representation form,
	const void *data, size_t size, size_t bits)
{
	if ((!data && size) || size >= SIZE_MAX - sizeof(sp_value))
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
	if ((!data && size) || size >= SIZE_MAX - sizeof(sp_value) ||
		!utf8_valid(reinterpret_cast<const uint8_t *>(data), size))
		return nullptr;
	return make_bytes("text", TEXT, data, size, 0);
}

sp_value *sp_make_octets(const void *data, size_t size)
{
	return make_bytes("octets", OCTETS, data, size, 0);
}

static sp_value *make_bytes_class(const char *type, representation form,
	const void *data, size_t size, size_t bits, size_t class_index)
{
	if ((!data && size) || size >= SIZE_MAX - sizeof(sp_value))
		return nullptr;
	sp_value *value = allocate_class(type, form, size + 1, class_index);
	if (!value)
		return nullptr;
	value->as.bytes = {size, bits};
	auto *bytes = reinterpret_cast<uint8_t *>(value + 1);
	if (size)
		memcpy(bytes, data, size);
	bytes[size] = 0;
	return value;
}

sp_value *sp_internal_octets_buffer_class(size_t capacity, size_t class_index,
	void **data)
{
	if (!data || capacity >= SIZE_MAX - sizeof(sp_value))
		return nullptr;
	sp_value *value =
	        allocate_class("octets", OCTETS, capacity + 1, class_index);
	if (!value)
		return nullptr;
	value->as.bytes = {capacity, 0};
	*data = value + 1;
	return value;
}

bool sp_internal_octets_buffer_finish(sp_value *value, size_t size)
{
	if (!value || value->form != OCTETS || size > value->as.bytes.size)
		return false;
	value->as.bytes.size = size;
	reinterpret_cast<uint8_t *>(value + 1)[size] = 0;
	return true;
}

sp_value *sp_make_text_class(const char *data, size_t size, size_t class_index)
{
	if ((!data && size) || size >= SIZE_MAX - sizeof(sp_value) ||
		!utf8_valid(reinterpret_cast<const uint8_t *>(data), size))
		return nullptr;
	return make_bytes_class("text", TEXT, data, size, 0, class_index);
}

sp_value *sp_make_octets_class(const void *data, size_t size,
	size_t class_index)
{
	return make_bytes_class("octets", OCTETS, data, size, 0, class_index);
}

sp_value *sp_make_bits(const void *data, size_t count)
{
	size_t size = count / 8 + (count % 8 != 0);
	if ((!data && size) || size >= SIZE_MAX - sizeof(sp_value))
		return nullptr;
	if (count % 8 &&
		(static_cast<const uint8_t *>(data)[size - 1] >> (count % 8)))
		return nullptr;
	return make_bytes("bits", BITS, data, size, count);
}

sp_value *sp_make_bits_class(const void *data, size_t count,
	size_t class_index)
{
	size_t size = count / 8 + (count % 8 != 0);
	if ((!data && size) || size >= SIZE_MAX - sizeof(sp_value))
		return nullptr;
	if (count % 8 &&
		(static_cast<const uint8_t *>(data)[size - 1] >> (count % 8)))
		return nullptr;
	return make_bytes_class("bits", BITS, data, size, count, class_index);
}

sp_span sp_get_span(const sp_value *value)
{
	if (sp_value_is_buffered(value))
		return {value->as.buffered.data, value->as.buffered.size};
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

static sp_value *make_sequence(const char *type, const sp_value *const *items,
	size_t count, bool use_class, size_t class_index)
{
	if (!sp_type(type) || (!items && count) ||
		count > (SIZE_MAX - sizeof(sp_value)) / sizeof(*items))
		return nullptr;
	sp_type_part parts[3];
	size_t arity = 0;
	bool composite = sp_composite_parts(type, parts, &arity);
	char element[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length = 0;
	if (composite) {
		if (arity == 1 ? count > 1 : count != arity)
			return nullptr;
	} else if (!sp_list_type(type, element, sizeof(element), &length) ||
		   (length != SP_LIST_DYNAMIC && length != count)) {
		return nullptr;
	}
	unsigned depth = 1;
	for (size_t i = 0; i < count; ++i) {
		const sp_value *member = items[i];
		const char *actual = sp_value_type(member);
		if (!actual)
			return nullptr;
		if (composite) {
			if (strlen(actual) != parts[i].size ||
			    memcmp(actual, parts[i].data, parts[i].size))
				return nullptr;
		} else if (strcmp(actual, element)) {
			return nullptr;
		}
		if (member->depth >= depth)
			depth = member->depth + 1;
	}
	if (depth > SP_VALUE_MAX_DEPTH)
		return nullptr;
	size_t size = count * sizeof(*items);
	sp_value *value = use_class ?
		allocate_class(type, SEQUENCE, size, class_index) :
		allocate(type, SEQUENCE, size);
	if (!value)
		return nullptr;
	value->as.sequence = {count, nullptr, 0};
	value->depth = depth;
	auto **stored = reinterpret_cast<const sp_value **>(value + 1);
	for (size_t i = 0; i < count; ++i)
		stored[i] = sp_internal_value_retain(items[i]);
	return value;
}

sp_value *sp_internal_make_sequence(
	const char *type, const sp_value *const *items, size_t count)
{
	return make_sequence(type, items, count, false, 0);
}

sp_value *sp_internal_make_sequence_class(const char *type,
	const sp_value *const *items, size_t count, size_t class_index)
{
	return make_sequence(type, items, count, true, class_index);
}

size_t sp_composite_allocation_size(const char *type)
{
	size_t arity = sp_composite_arity(type);
	return arity && sp_type(type) ?
		sp_value_allocation_size(arity * sizeof(sp_value *)) : 0;
}

static sp_value *compose(const char *type, const sp_value *const *items,
	size_t count, bool optional, bool fixed, size_t index)
{
	size_t arity = sp_composite_arity(type);
	if (!arity || (arity == 1) != optional || count > arity ||
		(!items && count))
		return nullptr;
	if (sp_memory_has_current()) {
		for (size_t i = 0; i < count; ++i)
			if (!items[i] || !sp_memory_owns_current(items[i]))
				return nullptr;
	}
	return make_sequence(type, items, count, fixed, index);
}

sp_value *sp_make_tuple(const char *type, const sp_value *const *items,
	size_t count)
{
	return compose(type, items, count, false, false, 0);
}

sp_value *sp_make_tuple_class(const char *type, const sp_value *const *items,
	size_t count, size_t class_index)
{
	return compose(type, items, count, false, true, class_index);
}

sp_value *sp_make_optional(const char *type, const sp_value *item)
{
	return compose(type, &item, item ? 1 : 0, true, false, 0);
}

sp_value *sp_make_optional_class(const char *type, const sp_value *item,
	size_t class_index)
{
	return compose(type, &item, item ? 1 : 0, true, true, class_index);
}

static sp_value *copy_value(const sp_value *value);

static bool list_count_matches(const char *type, size_t count)
{
	char element[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length;
	return sp_list_type(type, element, sizeof(element), &length) &&
	       (length == SP_LIST_DYNAMIC || length == count);
}

sp_value *sp_make_sequence(
	const char *type, const sp_value *const *items, size_t count)
{
	if (!list_count_matches(type, count) || (!items && count) ||
	    count > SIZE_MAX / sizeof(sp_value *))
		return nullptr;
	sp_memory_pool *previous = sp_memory_use(nullptr);
	auto **copies = static_cast<sp_value **>(
		calloc(count ? count : 1, sizeof(sp_value *)));
	bool valid = copies != nullptr;
	for (size_t i = 0; valid && i < count; ++i)
		if (items[i] && !(copies[i] = copy_value(items[i])))
			valid = false;
	sp_value *result =
	        valid ? make_sequence(
	                        type,
	                        const_cast<const sp_value *const *>(copies),
	                        count, false, 0)
	              : nullptr;
	if (copies) {
		for (size_t i = 0; i < count; ++i)
			sp_value_release(copies[i]);
		free(copies);
	}
	sp_memory_use(previous);
	return result;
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

static sp_value *copy_value(const sp_value *value)
{
	if (!value)
		return nullptr;
	switch (value->form) {
	case BOOLEAN:
		return sp_make_bool(value->as.boolean);
	case SIGNED:
		return sp_make_i64(value->as.signed_number);
	case UNSIGNED:
		return sp_make_u64(value->as.unsigned_number);
	case REAL:
		return sp_make_f64(value->as.real);
	case BUFFERED_BYTES: {
		sp_span bytes = sp_get_span(value);
		return !strcmp(sp_value_type(value), "text") ?
			sp_make_text(reinterpret_cast<const char *>(bytes.data),
				bytes.size) : sp_make_octets(bytes.data, bytes.size);
	}
	case TEXT:
		return sp_make_text(reinterpret_cast<const char *>(value + 1),
			value->as.bytes.size);
	case OCTETS:
		return sp_make_octets(value + 1, value->as.bytes.size);
	case BITS:
		return sp_make_bits(value + 1, value->as.bytes.bits);
	case INLINE_OBJECT: {
		sp_value *copy = allocate(sp_value_type(value), INLINE_OBJECT,
			value->as.bytes.size);
		if (copy) {
			copy->as.bytes.size = value->as.bytes.size;
			memcpy(copy + 1, value + 1, value->as.bytes.size);
		}
		return copy;
	}
	case BACKED_OBJECT:
		return nullptr;
	case OBJECT: {
		if (!value->as.object.copy)
			return nullptr;
		void *data = value->as.object.copy(value->as.object.data);
		if (!data)
			return nullptr;
		sp_value *copy = make_object(sp_value_type(value), data,
			value->as.object.destroy, value->as.object.copy);
		if (!copy)
			value->as.object.destroy(data);
		return copy;
	}
	case SEQUENCE:
		break;
	}
	size_t count = value->as.sequence.count;
	if (count > SIZE_MAX / sizeof(sp_value *))
		return nullptr;
	auto **items = static_cast<sp_value **>(
		calloc(count ? count : 1, sizeof(sp_value *)));
	if (!items)
		return nullptr;
	bool success = true;
	for (size_t i = 0; i < count; ++i) {
		const sp_value *item = sp_get_item(value, i);
		if (item && !(items[i] = copy_value(item))) {
			success = false;
			break;
		}
	}
	sp_value *copy = success ? sp_internal_make_sequence(
		sp_value_type(value),
		const_cast<const sp_value *const *>(items), count) : nullptr;
	for (size_t i = 0; i < count; ++i)
		sp_value_release(items[i]);
	free(items);
	return copy;
}

sp_value *sp_value_copy(const sp_value *value)
{
	sp_memory_pool *previous = sp_memory_use(nullptr);
	sp_value *copy = copy_value(value);
	sp_memory_use(previous);
	return copy;
}

static sp_value *copy_value_class(const sp_value *value, size_t sequence_class,
	size_t value_class, size_t scratch_class, size_t depth);

static sp_value *copy_sequence_class(const char *type,
	const sp_value *const *items, const sp_value *source, size_t count,
	size_t sequence_class,
	size_t value_class, size_t scratch_class, size_t depth)
{
	if (depth > SP_VALUE_MAX_DEPTH || (!items && !source && count) ||
		count > SIZE_MAX / sizeof(sp_value *))
		return nullptr;
	auto **copies = count ? static_cast<sp_value **>(sp_allocate_class(
		scratch_class, count * sizeof(sp_value *))) : nullptr;
	if (count && !copies)
		return nullptr;
	if (copies)
		memset(copies, 0, count * sizeof(sp_value *));
	bool valid = true;
	for (size_t i = 0; valid && i < count; ++i) {
		const sp_value *item =
		        source ? sp_get_item(source, i) : items[i];
		if (item && !(copies[i] = copy_value_class(item, sequence_class,
				value_class, scratch_class, depth)))
			valid = false;
	}
	sp_value *result =
	        valid ? sp_internal_make_sequence_class(
	                        type,
	                        const_cast<const sp_value *const *>(copies),
	                        count, sequence_class)
	              : nullptr;
	for (size_t i = 0; i < count; ++i)
		sp_value_release(copies[i]);
	sp_deallocate(copies);
	return result;
}

static sp_value *copy_value_class(const sp_value *value, size_t sequence_class,
	size_t value_class, size_t scratch_class, size_t depth)
{
	if (!value)
		return nullptr;
	switch (value->form) {
	case BOOLEAN:
		return sp_make_bool_class(value->as.boolean, value_class);
	case SIGNED:
		return sp_make_i64_class(value->as.signed_number, value_class);
	case UNSIGNED:
		return sp_make_u64_class(value->as.unsigned_number,
		                         value_class);
	case REAL:
		return sp_make_f64_class(value->as.real, value_class);
	case BUFFERED_BYTES: {
		sp_span bytes = sp_get_span(value);
		return !strcmp(sp_value_type(value), "text") ?
			sp_make_text_class(
				reinterpret_cast<const char *>(bytes.data),
				bytes.size, value_class) :
			sp_make_octets_class(bytes.data, bytes.size, value_class);
	}
	case TEXT:
		return sp_make_text_class(
		        reinterpret_cast<const char *>(value + 1),
		        value->as.bytes.size, value_class);
	case OCTETS:
		return sp_make_octets_class(value + 1, value->as.bytes.size,
			value_class);
	case BITS:
		return sp_make_bits_class(value + 1, value->as.bytes.bits,
			value_class);
	case INLINE_OBJECT: {
		sp_value *copy = allocate_class(sp_value_type(value),
			INLINE_OBJECT,
			value->as.bytes.size, value_class);
		if (copy) {
			copy->as.bytes.size = value->as.bytes.size;
			memcpy(copy + 1, value + 1, value->as.bytes.size);
		}
		return copy;
	}
	case SEQUENCE: {
		if (depth >= SP_VALUE_MAX_DEPTH)
			return nullptr;
		return copy_sequence_class(sp_value_type(value), nullptr, value,
			sp_get_count(value), sequence_class, value_class,
			scratch_class, depth + 1);
	}
	case OBJECT:
	case BACKED_OBJECT:
		return nullptr;
	}
	return nullptr;
}

sp_value *sp_make_sequence_class_copy(const char *type,
	const sp_value *const *items, size_t count, size_t sequence_class,
	size_t value_class, size_t scratch_class)
{
	if (!list_count_matches(type, count))
		return nullptr;
	return copy_sequence_class(type, items, nullptr, count, sequence_class,
		value_class, scratch_class, 1);
}

const sp_value *sp_value_copy_to_current_pool(const sp_value *value)
{
	if (!value || !sp_memory_has_current())
		return nullptr;
	bool foreign_backing = value->form == BACKED_OBJECT &&
		!sp_memory_owns_current(value->as.backed.backing);
	if (!foreign_backing && sp_memory_owns_current(value))
		return sp_internal_value_retain(value);
	if (value->form == OBJECT || value->form == SEQUENCE)
		return nullptr;
	if (value->form != BACKED_OBJECT)
		return copy_value(value);
	sp_backing *backing = value->as.backed.backing;
	if (foreign_backing) {
		auto *delegate = static_cast<sp_backing *>(
			sp_allocate(sizeof(sp_backing)));
		if (!delegate)
			return nullptr;
		sp_backing *owner =
		        backing->delegate ? backing->delegate : backing;
		*delegate = {1, owner->data, nullptr, sp_backing_retain(owner)};
		backing = delegate;
	} else {
		sp_backing_retain(backing);
	}
	sp_value *copy = allocate(sp_value_type(value), BACKED_OBJECT,
		value->as.backed.size);
	if (copy) {
		copy->as.backed = {value->as.backed.size, backing};
		memcpy(copy + 1, value + 1, value->as.backed.size);
	} else {
		sp_backing_release(backing);
	}
	return copy;
}

static thread_local sp_literal_handlers literal_handlers;

sp_literal_handlers sp_literal_use_handlers(sp_literal_handlers handlers)
{
	sp_literal_handlers previous = literal_handlers;
	literal_handlers = handlers;
	return previous;
}

bool sp_literal_memory_required(const sp_value *value, size_t *total)
{
	if (!total)
		return false;
	if (!value)
		return true;
	const char *type = sp_value_type(value);
	if (!strcmp(type, "field") || !strcmp(type, "payload"))
		return literal_handlers.memory &&
		       literal_handlers.memory(value, total);
	if (value->form == OBJECT)
		return !strcmp(type, "xml"); /* Deferred legacy XML. */
	size_t extra = 0;
	if (value->form == TEXT || value->form == OCTETS ||
	    value->form == BITS || value->form == BUFFERED_BYTES) {
		size_t bytes = sp_get_span(value).size;
		if (bytes == SIZE_MAX)
			return false;
		extra = bytes + 1;
	} else if (value->form == INLINE_OBJECT) {
		extra = value->as.bytes.size;
	} else if (value->form == BACKED_OBJECT) {
		extra = value->as.backed.size;
		size_t backing = 0;
		if (!sp_backing_memory_required(1, &backing) ||
			backing > SIZE_MAX - *total)
			return false;
		*total += backing;
	} else if (value->form == SEQUENCE) {
		size_t count = sp_get_count(value);
		if (count > SIZE_MAX / sizeof(sp_value *))
			return false;
		extra = count * sizeof(sp_value *);
		for (size_t i = 0; i < count; ++i)
			if (!sp_literal_memory_required(sp_get_item(value, i),
			                                total))
				return false;
	}
	if (extra > SIZE_MAX - sizeof(sp_value))
		return false;
	return sp_memory_reservation(sizeof(sp_value) + extra, 1, total);
}

sp_value *sp_literal_copy_to_current_pool(const sp_value *value)
{
	if (!value || !sp_memory_has_current())
		return nullptr;
	const char *type = sp_value_type(value);
	if (!strcmp(type, "field") || !strcmp(type, "payload"))
		return literal_handlers.copy ? literal_handlers.copy(value)
		                             : nullptr;
	if (value->form == OBJECT)
		return !strcmp(type, "xml")
		               ? const_cast<sp_value *>(
		                         sp_internal_value_retain(value))
		               : nullptr;
	if (value->form != SEQUENCE)
		return const_cast<sp_value *>(
		        sp_value_copy_to_current_pool(value));
	size_t count = sp_get_count(value);
	if (count > SIZE_MAX / sizeof(sp_value *))
		return nullptr;
	auto **items = static_cast<sp_value **>(
		calloc(count ? count : 1, sizeof(sp_value *)));
	if (!items)
		return nullptr;
	bool valid = true;
	for (size_t i = 0; valid && i < count; ++i) {
		const sp_value *item = sp_get_item(value, i);
		if (item && !(items[i] = sp_literal_copy_to_current_pool(item)))
			valid = false;
	}
	sp_value *copy = valid ? sp_internal_make_sequence(sp_value_type(value),
		const_cast<const sp_value *const *>(items), count) : nullptr;
	for (size_t i = 0; i < count; ++i)
		sp_value_release(items[i]);
	free(items);
	return copy;
}

sp_value *sp_array_tail_class(const sp_value *value, size_t class_index)
{
	if (!sp_get_count(value))
		return nullptr;
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t count;
	if (!sp_list_type(sp_value_type(value), item, sizeof(item), &count) ||
		!sp_list_name(type, item,
			count == SP_LIST_DYNAMIC ? count : count - 1,
			sizeof(type)))
		return nullptr;
	/* A recursively shrinking length can create a spelling that no graph
	 * port mentions. Keep that spelling in the tail's own reserved slot. */
	size_t length = strlen(type);
	bool extended = length > SP_TYPE_MAX_BYTES;
	sp_value *tail = allocate_class(extended ? "" : type, SEQUENCE,
		extended ? length + 1 : 0, class_index);
	if (!tail)
		return nullptr;
	if (extended) {
		memcpy(tail + 1, type, length + 1);
		tail->tail_label = true;
	}
	const sp_value *base =
		value->as.sequence.base ? value->as.sequence.base : value;
	tail->as.sequence = {value->as.sequence.count - 1,
		sp_internal_value_retain(base), value->as.sequence.offset + 1};
	tail->depth = base->depth;
	return tail;
}

static sp_value *make_object(const char *type, void *data, sp_destroy destroy,
	void *(*copy)(const void *data))
{
	if (!type || strlen(type) >= sizeof(sp_value::atom) || !data ||
		!destroy)
		return nullptr;
	sp_value *value = allocate(type, OBJECT, 0);
	if (value)
		value->as.object = {data, destroy, copy};
	return value;
}

sp_value *sp_make_object(const char *type, void *data, sp_destroy destroy)
{
	return sp_type_name(type) && strchr(type, '.') ?
		make_object(type, data, destroy, nullptr) : nullptr;
}

sp_value *sp_make_typed_object(
	const sp_type_descriptor *type, void *data, sp_destroy destroy)
{
	if (!type || !sp_type_name(type->name) || sp_core_type(type->name) ||
		!strcmp(type->name, "any"))
		return nullptr;
	return make_object(type->name, data, destroy, nullptr);
}

static bool valid_inline_object(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data)
{
	return type && sp_type_name(type->name) && !sp_core_type(type->name) &&
		strcmp(type->name, "any") && memory && memory->alignment &&
		memory->alignment <= alignof(max_align_t) &&
		!(memory->alignment & (memory->alignment - 1)) &&
		(data || !memory->size);
}

sp_value *sp_make_inline_object(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data)
{
	if (!valid_inline_object(type, memory, data))
		return nullptr;
	sp_value *value = allocate(type->name, INLINE_OBJECT, memory->size);
	if (!value)
		return nullptr;
	value->as.bytes.size = memory->size;
	if (memory->size)
		memcpy(value + 1, data, memory->size);
	return value;
}

sp_value *sp_make_inline_object_class(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data, size_t class_index)
{
	if (!valid_inline_object(type, memory, data))
		return nullptr;
	sp_value *value = allocate_class(type->name, INLINE_OBJECT,
		memory->size, class_index);
	if (!value)
		return nullptr;
	value->as.bytes.size = memory->size;
	if (memory->size)
		memcpy(value + 1, data, memory->size);
	return value;
}

/* Backed event payloads have the same layout as inline objects. */
sp_value *sp_make_backed_object_class(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data, sp_backing *backing,
	size_t class_index)
{
	if (!backing || !valid_inline_object(type, memory, data))
		return nullptr;
	sp_value *value = allocate_class(type->name, BACKED_OBJECT,
		memory->size, class_index);
	if (!value)
		return nullptr;
	value->as.backed = {memory->size, sp_backing_retain(backing)};
	if (memory->size)
		memcpy(value + 1, data, memory->size);
	return value;
}

bool sp_value_inline_size(const sp_value *value, size_t *size)
{
	if (!value || !size || (value->form != INLINE_OBJECT &&
		value->form != BACKED_OBJECT))
		return false;
	*size = value->form == BACKED_OBJECT ? value->as.backed.size :
		value->as.bytes.size;
	return true;
}

sp_value *sp_make_backed_object(const sp_type_descriptor *type,
	const sp_type_memory *memory, const void *data, sp_backing *backing)
{
	if (!backing)
		return nullptr;
	sp_value *value = sp_make_inline_object(type, memory, data);
	if (!value)
		return nullptr;
	value->form = BACKED_OBJECT;
	value->as.backed = {memory->size, sp_backing_retain(backing)};
	return value;
}

const void *sp_unsafe_get_backing(const sp_value *value, const char *type)
{
	sp_backing *backing = sp_unsafe_get_backing_handle(value, type);
	return backing ? backing->data : nullptr;
}

sp_backing *sp_unsafe_get_backing_handle(const sp_value *value,
	const char *type)
{
	return has_form(value, BACKED_OBJECT) && type &&
		!strcmp(sp_value_type(value), type) ?
		value->as.backed.backing : nullptr;
}

sp_value *sp_make_copyable_object(const sp_type_descriptor *type, void *data,
	sp_destroy destroy, void *(*copy)(const void *data))
{
	if (!type || !sp_type_name(type->name) || sp_core_type(type->name) ||
		!strcmp(type->name, "any") || !copy)
		return nullptr;
	return make_object(type->name, data, destroy, copy);
}

sp_value *sp_make_builtin_object(
	const char *type, void *data, sp_destroy destroy)
{
	return make_object(type, data, destroy, nullptr);
}

sp_value *sp_make_builtin_object_class(
	const char *type, void *data, sp_destroy destroy, size_t class_index)
{
	if (!type || strlen(type) >= sizeof(sp_value::atom) || !data ||
	    !destroy)
		return nullptr;
	sp_value *value = allocate_class(type, OBJECT, 0, class_index);
	if (value)
		value->as.object = {data, destroy, nullptr};
	return value;
}

const void *sp_get_object(const sp_value *value, const char *type)
{
	if (value && (value->form == INLINE_OBJECT ||
		value->form == BACKED_OBJECT) && type &&
		!strcmp(sp_value_type(value), type))
		return value + 1;
	return has_form(value, OBJECT) && type &&
	       !strcmp(sp_value_type(value), type)
		       ? value->as.object.data
		       : nullptr;
}
