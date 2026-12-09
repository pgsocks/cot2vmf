#ifndef STREAM_PIPELINE_MEMORY_H
#define STREAM_PIPELINE_MEMORY_H

#include <stddef.h>

struct sp_memory_pool;
struct sp_memory_account;
struct sp_backing_lease;

struct sp_memory_linear {
	sp_memory_pool *pool;
	void *next;
};
sp_memory_linear sp_memory_begin_linear(sp_memory_pool *pool);
void sp_memory_restore_linear(sp_memory_linear previous);

sp_backing_lease *sp_backing_lease_create(void (*destroy)(void *));
void sp_backing_lease_release(sp_backing_lease *lease);
void sp_backing_leases_drain();
bool sp_backing_lease_matches(const sp_backing_lease *lease,
	void (*destroy)(void *));
void sp_memory_account_bind_backing_leases(sp_memory_account *account,
	sp_backing_lease *const *leases, size_t count);
sp_backing_lease *sp_memory_find_backing_lease(void (*destroy)(void *),
	bool *account_active);

struct sp_memory_class_layout {
	size_t account_index;
	size_t class_index;
	size_t size;
	size_t count;
};

sp_memory_pool *sp_memory_pool_create(size_t bytes);
sp_memory_pool *sp_memory_pool_create_accounts(size_t bytes, size_t count);
sp_memory_pool *sp_memory_pool_create_classes(size_t bytes, size_t accounts,
	const sp_memory_class_layout *classes, size_t count);
size_t sp_memory_pool_reserved(const sp_memory_pool *pool);
void sp_memory_pool_release(sp_memory_pool *pool);
sp_memory_pool *sp_memory_use(sp_memory_pool *pool);
bool sp_memory_has_current();
bool sp_memory_owns_current(const void *data);
bool sp_memory_is_account_class(const void *data,
	const sp_memory_account *account);
sp_memory_account *sp_memory_account_at(sp_memory_pool *pool, size_t index,
	size_t limit);
void sp_memory_account_require_classes(sp_memory_account *account);
sp_memory_account *sp_memory_use_account(sp_memory_account *account);
bool sp_memory_has_class(size_t index);
bool sp_memory_reservation(size_t size, size_t count, size_t *total);
size_t sp_value_storage_size();
size_t sp_memory_live_allocations(sp_memory_pool *pool);
size_t sp_memory_pool_control_size();

#endif
