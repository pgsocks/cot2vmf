#ifndef STREAM_PIPELINE_MEMORY_H
#define STREAM_PIPELINE_MEMORY_H

#include <stddef.h>

struct sp_memory_pool;

sp_memory_pool *sp_memory_pool_create(size_t bytes);
void sp_memory_pool_release(sp_memory_pool *pool);
sp_memory_pool *sp_memory_use(sp_memory_pool *pool);
bool sp_memory_reservation(size_t size, size_t count, size_t *total);
size_t sp_value_storage_size();

#endif
