#include "file.h"

#include <errno.h>
#include <fcntl.h>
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
	struct stat info;
	char *data = nullptr;
	if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size >= 0 &&
		info.st_size <= SP_VALUE_MAX_BYTES) {
		size_t len = info.st_size;
		data = static_cast<char *>(
			pooled ? sp_allocate(len + 1) : malloc(len + 1));
		size_t offset = 0;
		unsigned interrupt_retries = 32;
		while (data && offset < len) {
			ssize_t read_size =
				read(fd, data + offset, len - offset);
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
			"%s: could not read bounded regular file", path);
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

sp_status sp_write_file(
	const char *path, const void *data, size_t size, sp_diagnostic *diag)
{
	static const char suffix[] = ".stream-XXXXXX";
	size_t length = strlen(path);
	char *temp = length <= SIZE_MAX - sizeof(suffix) ?
		static_cast<char *>(sp_allocate(length + sizeof(suffix))) :
		nullptr;
	if (!temp) {
		if (diag)
			snprintf(diag->text, sizeof(diag->text),
				"could not allocate file write path");
		return SP_ERROR;
	}
	memcpy(temp, path, length);
	memcpy(temp + length, suffix, sizeof(suffix));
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
