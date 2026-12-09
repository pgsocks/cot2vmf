#ifndef STREAM_PIPELINE_LATTICE_EVENTS_PROTOCOL_H
#define STREAM_PIPELINE_LATTICE_EVENTS_PROTOCOL_H

#include <stream_pipeline/plugin.h>

#include <string.h>

/* A frame has one kind byte and a big-endian uint32 payload length. */
enum {
	LATTICE_SUBSCRIBER_FD = 3,
	LATTICE_FRAME_HEADER_SIZE = 5,
	LATTICE_ERROR_MAX_BYTES = sizeof(sp_diagnostic::text) - 1
};

enum lattice_frame : uint8_t {
	LATTICE_END_FRAME = 2,
	LATTICE_ERROR_FRAME = 3,
	LATTICE_PROTO_EVENT_FRAME = 4
};

static inline bool lattice_frame_size_valid(lattice_frame kind, size_t size)
{
	switch (kind) {
	case LATTICE_PROTO_EVENT_FRAME:
		return size && size <= SP_VALUE_MAX_BYTES;
	case LATTICE_END_FRAME:
		return size == 0;
	case LATTICE_ERROR_FRAME:
		return size && size <= LATTICE_ERROR_MAX_BYTES;
	}
	return false;
}

static inline bool lattice_endpoint_valid(const char *endpoint)
{
	if (!endpoint || !*endpoint || strlen(endpoint) > 253)
		return false;

	size_t label_size = 0;
	char previous = 0;
	for (const char *next = endpoint; *next; ++next) {
		char ch = *next;
		if (ch == '.') {
			if (!label_size || previous == '-')
				return false;
			label_size = 0;
		} else {
			bool alnum = (ch >= '0' && ch <= '9') ||
				(ch >= 'A' && ch <= 'Z') ||
				(ch >= 'a' && ch <= 'z');
			if ((!alnum && (ch != '-' || !label_size)) ||
				++label_size > 63)
				return false;
		}
		previous = ch;
	}
	return label_size && previous != '-';
}

static inline bool lattice_token_valid(const char *token)
{
	if (!token || !*token)
		return false;
	for (; *token; ++token)
		if (*token < '!' || *token > '~')
			return false;
	return true;
}

static inline bool lattice_component_name_valid(const char *name,
	size_t length)
{
	if (!name || !length || name[0] < 'a' || name[0] > 'z')
		return false;
	for (size_t i = 1; i < length; ++i) {
		char ch = name[i];
		if ((ch < 'a' || ch > 'z') && (ch < '0' || ch > '9') &&
			ch != '_')
			return false;
	}
	return true;
}

static inline bool lattice_component_list_valid(const char *list)
{
	if (!list)
		return false;
	const char *start = list;
	for (const char *next = list;; ++next) {
		if (*next != ',' && *next)
			continue;
		size_t length = static_cast<size_t>(next - start);
		if (!length)
			return next == list && !*next;
		if (!lattice_component_name_valid(start, length))
			return false;
		if (!*next)
			return true;
		start = next + 1;
	}
}

/* Returns a fixed diagnostic or NULL. Credential values remain private. */
static inline const char *lattice_config_error(const char *endpoint,
	const char *environment_token, const char *sandboxes_token)
{
	if (!lattice_endpoint_valid(endpoint))
		return "LATTICE_ENDPOINT must contain the sandbox hostname";
	if (!lattice_token_valid(environment_token))
		return "ENVIRONMENT_TOKEN must contain the raw "
			"Lattice Auth Token";
	if (!lattice_token_valid(sandboxes_token))
		return "SANDBOXES_TOKEN must contain the raw Sandboxes token";
	return nullptr;
}

#endif
