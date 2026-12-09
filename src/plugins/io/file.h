#ifndef STREAM_PIPELINE_FILE_H
#define STREAM_PIPELINE_FILE_H

#include <stream_pipeline/plugin.h>

char *sp_read_file(const char *path, size_t *size, sp_diagnostic *diag);
char *sp_read_pooled_file(const char *path, size_t *size, sp_diagnostic *diag);
bool sp_read_file_into(const char *path, char *data, size_t capacity,
	size_t *size, sp_diagnostic *diag);
sp_status sp_write_file(
	const char *path, const void *data, size_t size, sp_diagnostic *diag);
size_t sp_write_file_temp_size(size_t path_length);
sp_status sp_write_file_class(const char *path, const void *data, size_t size,
	size_t class_index, sp_diagnostic *diag);

#endif
