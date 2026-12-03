#include "file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

char *sp_read_file(const char *path, size_t *size, sp_diagnostic *diag)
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
		data = static_cast<char *>(malloc(len + 1));
		size_t offset = 0;
		while (data && offset < len) {
			ssize_t read_size =
				read(fd, data + offset, len - offset);
			if (read_size < 0 && errno == EINTR)
				continue;
			if (read_size <= 0)
				break;
			offset += read_size;
		}
		if (data && offset == len) {
			*size = len;
			data[len] = 0;
		} else {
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
	char *temp = nullptr;
	int fd = asprintf(&temp, "%s.stream-XXXXXX", path) < 0
			 ? -1
			 : mkostemp(temp, O_CLOEXEC);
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
	free(temp);
	return ok ? SP_OK : SP_ERROR;
}
