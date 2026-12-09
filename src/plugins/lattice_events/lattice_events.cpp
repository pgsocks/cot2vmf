#include "entity_event.h"
#include "field_event.h"
#include "json_value.h"
#include "plugin_support.h"
#include "protocol.h"

#ifdef SP_LATTICE_ASYNC
#include "async_source.h"
#else
#include "event_frame.h"
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <new>

static const char default_components[] = "aliases";

struct lattice_source {
#ifdef SP_LATTICE_ASYNC
	lattice_async_source *async;
#else
	lattice_frame_reader frame;
	lattice_field_walk *walk;
	bool pending_abort_error;
	sp_diagnostic abort_error;
	int fd;
	pid_t child;
	bool closing;
	bool killed;
	timespec reap_at;
#endif
	char *components;
	bool snapshot;
	bool all_components;
	int max_message_bytes;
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
	if (total == SIZE_MAX)
		return nullptr;
	char *result = static_cast<char *>(sp_allocate_class(3, total + 1));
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
	yyjson_val *maximum = yyjson_obj_get(root, "max_message_bytes");
	bool valid = yyjson_is_obj(root) &&
		(!snapshot || yyjson_is_bool(snapshot)) &&
		(!components || yyjson_is_arr(components)) &&
		(!all_components || yyjson_is_bool(all_components)) &&
		!(components && yyjson_get_bool(all_components)) &&
		yyjson_is_uint(maximum) && yyjson_get_uint(maximum) > 0 &&
		yyjson_get_uint(maximum) <= INT_MAX;
	int max_message_bytes = valid ? static_cast<int>(yyjson_get_uint(maximum)) : 0;
	char *component_list = nullptr;
	if (valid && components)
		component_list = copy_components(components);
	if (valid && components && !component_list)
		valid = false;
	if (!valid) {
		yyjson_doc_free(doc);
		sp_deallocate(component_list);
		return sp_fail(diag, "invalid Lattice stream settings");
	}
	bool preexisting = yyjson_get_bool(snapshot);
	bool include_all = yyjson_get_bool(all_components);
	if (!include_all && !components) {
		component_list = static_cast<char *>(sp_allocate_class(3,
			sizeof(default_components)));
		if (component_list)
			memcpy(component_list, default_components,
				sizeof(default_components));
	}
	yyjson_doc_free(doc);
	if (!component_list && !include_all)
		return sp_fail(diag, "could not allocate Lattice component settings");

	auto *source = static_cast<lattice_source *>(
		sp_allocate_class(2, sizeof(lattice_source)));
	if (!source) {
		sp_deallocate(component_list);
		return sp_fail(diag, "could not allocate Lattice stream state");
	}
	*source = {};
#ifndef SP_LATTICE_ASYNC
	source->frame.grow_body = true;
	source->frame.max_event_bytes = max_message_bytes;
	source->fd = -1;
#endif
	source->components = component_list;
	source->snapshot = preexisting;
	source->all_components = include_all;
	source->max_message_bytes = max_message_bytes;
	*state = source;
	return SP_OK;
}

#ifndef SP_LATTICE_ASYNC
static const char subscriber_name[] = "stream-lattice-subscriber";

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
		sp_allocate_class(4, directory + sizeof(subscriber_name)));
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
	char maximum[] = "--max-message-bytes";
	char maximum_text[32];
	snprintf(maximum_text, sizeof(maximum_text), "%d", source->max_message_bytes);
	char *argv[8] = {path};
	size_t count = 1;
	if (source->snapshot)
		argv[count++] = snapshot;
	if (source->all_components) {
		argv[count++] = all_components;
	} else {
		argv[count++] = components;
		argv[count++] = source->components;
	}
	argv[count++] = maximum;
	argv[count++] = maximum_text;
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
		sp_deallocate(path);
		return sp_fail(diag, "could not open Lattice socket");
	}
	int error = spawn_subscriber(source, path, sockets[1]);
	close(sockets[1]);
	sp_deallocate(path);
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

static void destroy_transport(lattice_source *source)
{
	close_source(source);
	while (!reap_subscriber(source) && !source->killed) {
		const timespec interval = {0, 5000000};
		nanosleep(&interval, nullptr);
	}
	if (source->child)
		while (waitpid(source->child, nullptr, 0) < 0 && errno == EINTR)
			;
	lattice_field_walk_destroy(source->walk);
	free(source->frame.body);
}

static sp_status emit_event(lattice_source *source, sp_emit emit, void *context,
	sp_diagnostic *diag)
{
	lattice_frame_reader *frame = &source->frame;
	if (frame->size > INT_MAX) {
		close_source(source);
		return sp_fail(diag, "Lattice message exceeds SDK limit");
	}
	auto *event = new (std::nothrow) anduril::entitymanager::v1::EntityEvent;
	if (!event || !event->ParseFromArray(frame->body, frame->size) ||
		!lattice_entity_event_valid(*event)) {
		delete event;
		close_source(source);
		return sp_fail(diag, "invalid Lattice entity event");
	}
	source->walk = lattice_field_walk_create(event, true, diag);
	lattice_frame_clear(frame);
	if (!source->walk) {
		delete event;
		close_source(source);
		return SP_ERROR;
	}
	(void)emit;
	(void)context;
	return SP_IDLE;
}

static sp_status poll_source(void *state, uint64_t, const sp_value *const *,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	auto *source = static_cast<lattice_source *>(state);
	if (source->closing)
		return reap_subscriber(source) ? SP_END : SP_IDLE;
	if (source->pending_abort_error) {
		source->pending_abort_error = false;
		if (diag)
			*diag = source->abort_error;
		close_source(source);
		return SP_ERROR;
	}
	if (source->walk) {
		sp_value *event = nullptr;
		sp_status status = SP_IDLE;
		for (unsigned step = 0; step < 16 && status == SP_IDLE; ++step)
			status = lattice_field_walk_next(source->walk, &event, diag);
		if (status == SP_OK) {
			if (sp_emit_owned(emit, context, 0, event) == SP_OK)
				return SP_OK;
			lattice_field_walk_destroy(source->walk);
			source->walk = nullptr;
			close_source(source);
			return sp_fail(diag,
				"could not publish Lattice field event");
		}
		if (status == SP_IDLE)
			return SP_IDLE;
		if (status != SP_END) {
			if (diag)
				source->abort_error = *diag;
			sp_value *abort = nullptr;
			sp_diagnostic abort_diag = {};
			if (lattice_field_walk_abort(source->walk, &abort,
				    &abort_diag) == SP_OK &&
				sp_emit_owned(emit, context, 0, abort) == SP_OK) {
				source->pending_abort_error = true;
				lattice_field_walk_destroy(source->walk);
				source->walk = nullptr;
				return SP_OK;
			}
		}
		lattice_field_walk_destroy(source->walk);
		source->walk = nullptr;
		if (status == SP_END)
			return SP_IDLE;
		close_source(source);
		return SP_ERROR;
	}
	lattice_frame_reader *frame = &source->frame;
	sp_status status = lattice_frame_read(source->fd, frame, diag);
	if (status == SP_IDLE)
		return status;
	if (status == SP_OK) {
		if (frame->header[0] == LATTICE_PROTO_EVENT_FRAME)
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
#else
static sp_status open_source(void *state, sp_diagnostic *diag)
{
	auto *source = static_cast<lattice_source *>(state);
	return lattice_async_open(source->snapshot, source->all_components,
		source->components, source->max_message_bytes, &source->async, diag);
}

static void destroy_transport(lattice_source *source)
{
	lattice_async_destroy(source->async);
}

static void reset_source(void *state)
{
	auto *source = static_cast<lattice_source *>(state);
	lattice_async_cancel(source->async);
}
#endif

static void destroy_source(void *state)
{
	auto *source = static_cast<lattice_source *>(state);
	if (!source)
		return;
	destroy_transport(source);
	sp_deallocate(source->components);
	sp_deallocate(source);
}

static const sp_setting settings[] = {
	{"snapshot", "bool", 0},
	{"components", "json", 0},
	{"include_all_components", "bool", 0},
	{"max_message_bytes", "u64", 1}};
static const sp_port outputs[] = {{"event", "lattice.field_event", 0}};

static sp_status produce_source(void *state, uint64_t, bool,
	const sp_value *const *, size_t, sp_event_writer *writer,
	sp_diagnostic *diag)
{
#ifdef SP_LATTICE_ASYNC
	auto *source = static_cast<lattice_source *>(state);
	return lattice_async_poll(source->async, writer, diag);
#else
	return sp_produce_one(poll_source, state, writer, diag);
#endif
}

static const sp_producer producer = {
	{"lattice.entity.stream", "Stream Lattice Entities", nullptr, 0,
		outputs, SP_COUNT(outputs), settings, SP_COUNT(settings),
		SP_SOURCE, prepare_source, open_source, nullptr,
		destroy_source},
	produce_source,
#ifdef SP_LATTICE_ASYNC
	reset_source
#else
	nullptr
#endif
};

static sp_status plan_source(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count || output_count != 1)
		return sp_fail(diag, "invalid Lattice source ports");
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *maximum = yyjson_obj_get(yyjson_doc_get_root(doc),
		"max_message_bytes");
	bool valid = yyjson_is_uint(maximum) && yyjson_get_uint(maximum) > 0 &&
		yyjson_get_uint(maximum) <= INT_MAX;
	yyjson_doc_free(doc);
	if (!valid)
		return sp_fail(diag, "Lattice source requires max_message_bytes "
			"between 1 and INT_MAX");
	if (settings.size > SIZE_MAX - sizeof(default_components))
		return sp_fail(diag, "Lattice source memory exceeds limits");
	size_t persistent = settings.size + sizeof(default_components);
	*memory = {};
	if (!sp_memory_required(persistent, 3, &memory->persistent_bytes))
		return sp_fail(diag, "Lattice source memory exceeds limits");
	outputs[0] = {true, lattice_field_event_size()};
	return SP_OK;
}

extern "C" __attribute__((visibility("default"))) sp_status sp_register_v5(
	const sp_host_v5 *host)
{
	if (lattice_field_register(host) != SP_OK)
		return SP_ERROR;
	if (host->add_producer(host->context, &producer) != SP_OK)
		return SP_ERROR;
	static const sp_allocation_class classes[] = {
		{sp_backing_allocation_size(), 0, 1},
		{sp_backed_object_allocation_size(sizeof(lattice_field_value)),
			0, 1},
		{sizeof(lattice_source), 1, 0},
		{SP_ALLOCATION_CLASS_PERSISTENT, 1, 0},
#ifdef SP_LATTICE_ASYNC
		{lattice_async_state_size(), 1, 0}};
#else
		{PATH_MAX + sizeof(subscriber_name), 1, 0}};
#endif
	if (host->add_memory_plan(host->context, &producer.action, plan_source) !=
		SP_OK)
		return SP_ERROR;
	if (host->add_allocation_classes(host->context, &producer.action,
		    classes, SP_COUNT(classes)) != SP_OK)
		return SP_ERROR;
	return host->require_class_outputs(host->context, &producer.action) == SP_OK &&
		host->require_class_allocations(host->context, &producer.action) == SP_OK ?
		SP_OK : SP_ERROR;
}
