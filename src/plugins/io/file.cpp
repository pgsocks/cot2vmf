#include "file.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *read_file(const char *path, size_t *size, sp_diagnostic *diag,
	bool pooled)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (diag)
			snprintf(diag->text, sizeof(diag->text), "%s: %s", path,
				strerror(errno));
		return nullptr;
	}
	struct stat info = {};
	char *data = nullptr;
	if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size >= 0 &&
		static_cast<uintmax_t>(info.st_size) < SIZE_MAX) {
		size_t len = static_cast<size_t>(info.st_size);
		data = static_cast<char *>(
			pooled ? sp_allocate(len + 1) : malloc(len + 1));
		size_t offset = 0;
		unsigned interrupt_retries = 32;
		while (data && offset < len) {
			size_t remaining = len - offset;
			size_t chunk = remaining > SSIZE_MAX ?
				static_cast<size_t>(SSIZE_MAX) : remaining;
			ssize_t read_size = read(fd, data + offset, chunk);
			if (read_size < 0 && errno == EINTR &&
				interrupt_retries) {
				--interrupt_retries;
				continue;
			}
			if (read_size <= 0)
				break;
			offset += read_size;
		}
		if (data && offset == len) {
			*size = len;
			data[len] = 0;
		} else {
			if (pooled)
				sp_deallocate(data);
			else
				free(data);
			data = nullptr;
		}
	}
	close(fd);
	if (!data && diag)
		snprintf(diag->text, sizeof(diag->text),
			"%s: could not read regular file", path);
	return data;
}

char *sp_read_file(const char *path, size_t *size, sp_diagnostic *diag)
{
	return read_file(path, size, diag, false);
}

char *sp_read_pooled_file(const char *path, size_t *size, sp_diagnostic *diag)
{
	return read_file(path, size, diag, true);
}

bool sp_read_file_into(const char *path, char *data, size_t capacity,
	size_t *size, sp_diagnostic *diag)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (diag)
			snprintf(diag->text, sizeof(diag->text), "%s: %s", path,
				strerror(errno));
		return false;
	}
	struct stat info = {};
	bool ok = false;
	if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size >= 0 &&
		static_cast<uintmax_t>(info.st_size) <= capacity) {
		size_t length = static_cast<size_t>(info.st_size);
		size_t offset = 0;
		unsigned interrupts = 32;
		while (offset < length) {
			size_t left = length - offset;
			ssize_t got =
			        read(fd, data + offset,
			             left > SSIZE_MAX
			                     ? static_cast<size_t>(SSIZE_MAX)
			                     : left);
			if (got < 0 && errno == EINTR && interrupts) {
				--interrupts;
				continue;
			}
			if (got <= 0)
				break;
			offset += static_cast<size_t>(got);
		}
		if (offset == length) {
			*size = length;
			ok = true;
		}
	} else if (diag && info.st_size >= 0 &&
		static_cast<uintmax_t>(info.st_size) > capacity) {
		snprintf(diag->text, sizeof(diag->text),
			"%s: file exceeds configured max_bytes", path);
	}
	close(fd);
	if (!ok && diag && !diag->text[0])
		snprintf(diag->text, sizeof(diag->text),
			"%s: could not read regular file", path);
	return ok;
}

static bool write_all(int fd, const uint8_t *bytes, size_t size)
{
	while (size) {
		ssize_t count = write(fd, bytes, size);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			return false;
		bytes += count;
		size -= count;
	}
	return true;
}

static const char file_suffix[] = ".stream-XXXXXX";

size_t sp_write_file_temp_size(size_t path_length)
{
	return path_length <= SIZE_MAX - sizeof(file_suffix) ?
		path_length + sizeof(file_suffix) : 0;
}

static sp_status write_file(const char *path, const void *data, size_t size,
	bool fixed, size_t class_index, sp_diagnostic *diag)
{
	size_t length = strlen(path);
	size_t temp_size = sp_write_file_temp_size(length);
	char *temp = temp_size ? static_cast<char *>(fixed ?
		sp_allocate_class(class_index, temp_size) :
		sp_allocate(temp_size)) : nullptr;
	if (!temp) {
		if (diag)
			snprintf(diag->text, sizeof(diag->text),
				"could not allocate file write path");
		return SP_ERROR;
	}
	memcpy(temp, path, length);
	memcpy(temp + length, file_suffix, sizeof(file_suffix));
	int fd = mkostemp(temp, O_CLOEXEC);
	bool ok = false;
	if (fd >= 0) {
		bool wrote =
			write_all(fd, static_cast<const uint8_t *>(data), size);
		ok = close(fd) == 0 && wrote && rename(temp, path) == 0;
		if (!ok) {
			int reason = errno;
			unlink(temp);
			errno = reason;
		}
	}
	if (!ok && diag)
		snprintf(diag->text, sizeof(diag->text), "file write: %s",
			strerror(errno));
	sp_deallocate(temp);
	return ok ? SP_OK : SP_ERROR;
}

sp_status sp_write_file(
	const char *path, const void *data, size_t size, sp_diagnostic *diag)
{
	return write_file(path, data, size, false, 0, diag);
}

sp_status sp_write_file_class(const char *path, const void *data, size_t size,
	size_t class_index, sp_diagnostic *diag)
{
	return write_file(path, data, size, true, class_index, diag);
}
