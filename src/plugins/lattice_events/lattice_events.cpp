#include "event_frame.h"
#include "json_value.h"
#include "plugin_support.h"

#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char subscriber_name[] = "stream-lattice-subscriber";
static const char default_components[] = "aliases";

struct lattice_source {
	lattice_frame_reader frame;
	int fd;
	pid_t child;
	char *components;
	bool snapshot;
	bool all_components;
	bool closing;
	bool killed;
	timespec reap_at;
};

static char *copy_components(yyjson_val *value)
{
	size_t total = 0;
	size_t count = 0;
	size_t index;
	size_t size;
	yyjson_val *item;
	yyjson_arr_foreach(value, index, size, item) {
		if (!yyjson_is_str(item))
			return nullptr;
		const char *component = yyjson_get_str(item);
		size_t length = yyjson_get_len(item);
		if (!lattice_component_name_valid(component, length))
			return nullptr;
		if (length > SIZE_MAX - total)
			return nullptr;
		total += length;
		if (count) {
			if (total == SIZE_MAX)
				return nullptr;
			++total;
		}
		++count;
	}
	char *result = static_cast<char *>(malloc(total + 1));
	if (!result)
		return nullptr;
	char *next = result;
	count = 0;
	yyjson_arr_foreach(value, index, size, item) {
		const char *component = yyjson_get_str(item);
		size_t length = yyjson_get_len(item);
		if (count)
			*next++ = ',';
		memcpy(next, component, length);
		next += length;
		++count;
	}
	*next = 0;
	return result;
}

static sp_status prepare_source(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	yyjson_val *snapshot = yyjson_obj_get(root, "snapshot");
	yyjson_val *components = yyjson_obj_get(root, "components");
	yyjson_val *all_components =
		yyjson_obj_get(root, "include_all_components");
	bool valid = yyjson_is_obj(root) &&
		(!snapshot || yyjson_is_bool(snapshot)) &&
		(!components || yyjson_is_arr(components)) &&
		(!all_components || yyjson_is_bool(all_components)) &&
		!(components && yyjson_get_bool(all_components));
	char *component_list = nullptr;
	if (valid && components)
		component_list = copy_components(components);
	if (valid && components && !component_list)
		valid = false;
	if (!valid) {
		yyjson_doc_free(doc);
		free(component_list);
		return sp_fail(diag, "invalid Lattice stream settings");
	}
	bool preexisting = yyjson_get_bool(snapshot);
	bool include_all = yyjson_get_bool(all_components);
	if (!include_all && !components)
		component_list = strdup(default_components);
	yyjson_doc_free(doc);
	if (!component_list && !include_all)
		return sp_fail(diag, "could not allocate Lattice component settings");

	auto *source = static_cast<lattice_source *>(
		calloc(1, sizeof(lattice_source)));
	if (!source) {
		free(component_list);
		return sp_fail(diag, "could not allocate Lattice stream state");
	}
	source->fd = -1;
	source->components = component_list;
	source->snapshot = preexisting;
	source->all_components = include_all;
	*state = source;
	return SP_OK;
}

static char *subscriber_path()
{
	Dl_info module;
	if (!dladdr(subscriber_name, &module))
		return nullptr;
	char *path = realpath(module.dli_fname, nullptr);
	if (!path)
		return nullptr;
	const char *slash = strrchr(path, '/');
	size_t directory = slash - path + 1;
	char *subscriber = static_cast<char *>(
		malloc(directory + sizeof(subscriber_name)));
	if (subscriber) {
		memcpy(subscriber, path, directory);
		memcpy(subscriber + directory, subscriber_name,
			sizeof(subscriber_name));
	}
	free(path);
	return subscriber;
}

static int spawn_subscriber(lattice_source *source, char *path, int socket)
{
	posix_spawn_file_actions_t actions;
	int error = posix_spawn_file_actions_init(&actions);
	if (error)
		return error;
	error = posix_spawn_file_actions_adddup2(&actions, socket,
		LATTICE_SUBSCRIBER_FD);
	if (!error)
		error = posix_spawn_file_actions_addclosefrom_np(&actions,
			LATTICE_SUBSCRIBER_FD + 1);
	char snapshot[] = "--snapshot";
	char all_components[] = "--all-components";
	char components[] = "--components";
	char *argv[6] = {path};
	size_t count = 1;
	if (source->snapshot)
		argv[count++] = snapshot;
	if (source->all_components) {
		argv[count++] = all_components;
	} else {
		argv[count++] = components;
		argv[count++] = source->components;
	}
	argv[count] = nullptr;
	pid_t child;
	if (!error)
		error = posix_spawn(&child, path, &actions, nullptr, argv,
			environ);
	if (!error)
		source->child = child;
	posix_spawn_file_actions_destroy(&actions);
	return error;
}

static sp_status open_source(void *state, sp_diagnostic *diag)
{
	auto *source = static_cast<lattice_source *>(state);
	const char *configuration_error = lattice_config_error(
		getenv("LATTICE_ENDPOINT"), getenv("ENVIRONMENT_TOKEN"),
		getenv("SANDBOXES_TOKEN"));
	if (configuration_error)
		return sp_fail(diag, "%s", configuration_error);

	char *path = subscriber_path();
	if (!path)
		return sp_fail(diag, "could not locate the Lattice subscriber");
	int sockets[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0) {
		free(path);
		return sp_fail(diag, "could not open Lattice socket");
	}
	int error = spawn_subscriber(source, path, sockets[1]);
	close(sockets[1]);
	free(path);
	if (error) {
		close(sockets[0]);
		return sp_fail(diag, "could not start Lattice subscriber: %s",
			strerror(error));
	}
	source->fd = sockets[0];
	return SP_OK;
}

static void close_source(lattice_source *source)
{
	if (source->closing)
		return;
	source->closing = true;
	lattice_frame_clear(&source->frame);
	if (source->fd >= 0) {
		close(source->fd);
		source->fd = -1;
	}
	clock_gettime(CLOCK_MONOTONIC, &source->reap_at);
	source->reap_at.tv_nsec += 500000000;
	if (source->reap_at.tv_nsec >= 1000000000) {
		++source->reap_at.tv_sec;
		source->reap_at.tv_nsec -= 1000000000;
	}
}

static bool reap_subscriber(lattice_source *source)
{
	if (!source->child)
		return true;
	pid_t reaped = waitpid(source->child, nullptr, WNOHANG);
	if (reaped > 0 || (reaped < 0 && errno == ECHILD)) {
		source->child = 0;
		return true;
	}
	if (reaped < 0 || source->killed)
		return false;
	timespec now = {};
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (now.tv_sec > source->reap_at.tv_sec ||
		(now.tv_sec == source->reap_at.tv_sec &&
		 now.tv_nsec >= source->reap_at.tv_nsec)) {
		kill(source->child, SIGKILL);
		source->killed = true;
	}
	return false;
}

static void destroy_source(void *state)
{
	auto *source = static_cast<lattice_source *>(state);
	if (!source)
		return;
	close_source(source);
	while (!reap_subscriber(source) && !source->killed) {
		const timespec interval = {0, 5000000};
		nanosleep(&interval, nullptr);
	}
	if (source->child)
		while (waitpid(source->child, nullptr, 0) < 0 && errno == EINTR)
			;
	free(source->components);
	free(source);
}

static sp_status emit_event(lattice_source *source, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	lattice_frame_reader *frame = &source->frame;
	yyjson_doc *doc = yyjson_read(frame->body, frame->size, 0);
	lattice_frame_clear(frame);
	if (!yyjson_is_obj(yyjson_doc_get_root(doc))) {
		yyjson_doc_free(doc);
		close_source(source);
		return sp_fail(diag, "invalid JSON from Lattice subscriber");
	}
	if (sp_emit_owned(emit, context, 0, sp_json_from_doc(doc)) != SP_OK)
		return sp_fail(diag, "could not emit Lattice entity event");
	return SP_OK;
}

static sp_status poll_source(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *source = static_cast<lattice_source *>(state);
	if (source->closing)
		return reap_subscriber(source) ? SP_END : SP_IDLE;
	lattice_frame_reader *frame = &source->frame;
	sp_status status = lattice_frame_read(source->fd, frame, diag);
	if (status == SP_IDLE)
		return status;
	if (status == SP_OK) {
		if (frame->header[0] == LATTICE_EVENT_FRAME)
			return emit_event(source, emit, context, diag);
		if (frame->header[0] == LATTICE_ERROR_FRAME)
			status = sp_fail(diag, "%.*s",
				static_cast<int>(frame->size), frame->body);
		else
			status = SP_IDLE;
	}
	close_source(source);
	return status;
}

static const sp_setting settings[] = {
	{"snapshot", "bool", 0},
	{"components", "json", 0},
	{"include_all_components", "bool", 0}};
static const sp_port outputs[] = {{"event", "json", 0}};
static const sp_action actions[] = {
	{"lattice.entity.stream", "Stream Lattice Entities", nullptr, 0,
		outputs, SP_COUNT(outputs), settings, SP_COUNT(settings),
		SP_SOURCE, prepare_source, open_source, poll_source,
		destroy_source}
};

extern "C" __attribute__((visibility("default"))) sp_status sp_register_v3(
	const sp_host_v3 *host)
{
	if (sp_json_register_type(host) != SP_OK)
		return SP_ERROR;
	return sp_register(host, actions, SP_COUNT(actions));
}
