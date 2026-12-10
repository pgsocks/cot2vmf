#include "file.h"
#include "frontend.h"

#include <civetweb.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

static const char html[] =
#include "editor_html.h"
	;
static const char css[] =
#include "editor_css.h"
	;
static const char js[] =
#include "editor_js.h"
	;

struct recorded {
	uint64_t id;
	char node[64];
	char label[SP_OUTCOME_LABEL_MAX_BYTES + 1];
	char status[24];
	char diagnostic[256];
	char pipeline[64];
	size_t clause;
};

struct server {
	sp_runtime *runtime;
	const char *path;
	char host[32];
	pthread_mutex_t operations;
	pthread_mutex_t status_lock;
	pthread_t worker;
	bool joinable;
	bool running;
	bool stopping;
	sp_flow *snapshot;
	sp_diagnostic error;
	recorded recent[256];
	size_t next;
	size_t count;
};

static int respond(mg_connection *conn, int status, const char *type,
	const char *text, size_t size)
{
	const char *reason = "OK";
	switch (status) {
	case 400:
		reason = "Bad Request";
		break;
	case 403:
		reason = "Forbidden";
		break;
	case 404:
		reason = "Not Found";
		break;
	case 409:
		reason = "Conflict";
		break;
	case 500:
		reason = "Internal Server Error";
		break;
	}
	mg_printf(conn,
		"HTTP/1.1 %d %s\r\nContent-Type: %s\r\n"
		"Content-Length: %zu\r\nCache-Control: no-store\r\n"
		"X-Content-Type-Options: nosniff\r\n"
		"Content-Security-Policy: default-src 'self'; "
		"frame-ancestors 'none'; base-uri 'none'\r\n\r\n",
		status, reason, type, size);
	mg_write(conn, text, size);
	return status;
}

static int send_json(mg_connection *conn, int status, const char *text)
{
	return respond(conn, status, "application/json", text, strlen(text));
}

static int reply(mg_connection *conn, int status, const char *message)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return send_json(conn, 500, "{}");
	yyjson_mut_val *obj = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, obj);
	yyjson_mut_obj_add_str(doc, obj, "message", message);
	char *data = yyjson_mut_write(doc, 0, nullptr);
	yyjson_mut_doc_free(doc);
	int code = send_json(conn, data ? status : 500, data ? data : "{}");
	free(data);
	return code;
}

static bool stopping(void *context)
{
	auto *web = static_cast<server *>(context);
	pthread_mutex_lock(&web->status_lock);
	bool result = web->stopping;
	pthread_mutex_unlock(&web->status_lock);
	return result;
}

static void record(void *context, const sp_outcome *outcome)
{
	auto *web = static_cast<server *>(context);
	pthread_mutex_lock(&web->status_lock);
	recorded *entry = web->recent + web->next;
	entry->id = outcome->id;
	entry->clause = outcome->clause;
	snprintf(entry->pipeline, sizeof(entry->pipeline), "%s",
		outcome->pipeline ? outcome->pipeline : "");
	snprintf(entry->node, sizeof(entry->node), "%s", outcome->node);
	snprintf(entry->label, sizeof(entry->label), "%s",
		outcome->label ? outcome->label : "");
	snprintf(entry->status, sizeof(entry->status), "%s", outcome->status);
	snprintf(entry->diagnostic, sizeof(entry->diagnostic), "%s",
		outcome->diagnostic);
	size_t capacity = sizeof(web->recent) / sizeof(*web->recent);
	web->next = (web->next + 1) % capacity;
	if (web->count < capacity)
		++web->count;
	pthread_mutex_unlock(&web->status_lock);
}

static void *worker(void *context)
{
	auto *web = static_cast<server *>(context);
	sp_diagnostic diag = {};
	sp_flow_run(web->snapshot, 0, stopping, record, web, &diag);
	sp_flow_destroy(web->snapshot);
	pthread_mutex_lock(&web->status_lock);
	web->snapshot = nullptr;
	web->running = false;
	web->error = diag;
	pthread_mutex_unlock(&web->status_lock);
	return nullptr;
}

static void stop_run(server *web)
{
	pthread_mutex_lock(&web->status_lock);
	web->stopping = true;
	pthread_mutex_unlock(&web->status_lock);
	if (web->joinable) {
		pthread_join(web->worker, nullptr);
		web->joinable = false;
	}
}

static int start_run(mg_connection *conn, server *web)
{
	pthread_mutex_lock(&web->status_lock);
	bool busy = web->running;
	pthread_mutex_unlock(&web->status_lock);
	if (busy)
		return reply(conn, 409, "A flow is already running");
	stop_run(web);
	sp_diagnostic diag = {};
	size_t size = 0;
	char *text = sp_read_file(web->path, &size, &diag);
	if (!text)
		return reply(conn, 400, diag.text);
	sp_flow *flow = nullptr;
	sp_status status =
		sp_flow_compile(web->runtime, text, size, &flow, &diag);
	free(text);
	if (status == SP_OK)
		status = sp_flow_open(flow, &diag);
	if (status != SP_OK) {
		sp_flow_destroy(flow);
		return reply(conn, 400, diag.text);
	}
	pthread_mutex_lock(&web->status_lock);
	web->stopping = false;
	web->running = true;
	web->snapshot = flow;
	web->error = {};
	web->count = 0;
	web->next = 0;
	int error = pthread_create(&web->worker, nullptr, worker, web);
	if (error) {
		web->running = false;
		web->snapshot = nullptr;
	}
	pthread_mutex_unlock(&web->status_lock);
	if (error) {
		sp_flow_destroy(flow);
		return reply(conn, 500, strerror(error));
	}
	web->joinable = true;
	return reply(conn, 200, "Started saved flow");
}

static int send_status(mg_connection *conn, server *web)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return reply(conn, 500, "Could not allocate status");
	yyjson_mut_val *root = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, root);
	yyjson_mut_val *items = yyjson_mut_obj_add_arr(doc, root, "outcomes");
	size_t capacity = sizeof(web->recent) / sizeof(*web->recent);
	pthread_mutex_lock(&web->status_lock);
	yyjson_mut_obj_add_bool(doc, root, "running", web->running);
	yyjson_mut_obj_add_strcpy(doc, root, "diagnostic", web->error.text);
	for (size_t i = 0; i < web->count; ++i) {
		size_t index =
			(web->next + capacity - web->count + i) % capacity;
		const recorded *entry = web->recent + index;
		yyjson_mut_val *row = yyjson_mut_obj(doc);
		yyjson_mut_arr_append(items, row);
		yyjson_mut_obj_add_uint(doc, row, "event", entry->id);
		yyjson_mut_obj_add_strcpy(doc, row, "node", entry->node);
		if (*entry->label)
			yyjson_mut_obj_add_strcpy(
				doc, row, "label", entry->label);
		yyjson_mut_obj_add_strcpy(doc, row, "status", entry->status);
		if (*entry->pipeline)
			yyjson_mut_obj_add_strcpy(
				doc, row, "pipeline", entry->pipeline);
		if (entry->clause)
			yyjson_mut_obj_add_uint(
				doc, row, "clause", entry->clause);
		yyjson_mut_obj_add_strcpy(
			doc, row, "diagnostic", entry->diagnostic);
	}
	pthread_mutex_unlock(&web->status_lock);
	char *text = yyjson_mut_write(doc, 0, nullptr);
	yyjson_mut_doc_free(doc);
	int result = text ? send_json(conn, 200, text)
			  : reply(conn, 500, "Could not encode status");
	free(text);
	return result;
}

static int load_saved(mg_connection *conn, server *web)
{
	static const char empty_project[] = "{\"format\":\"stream-pipeline/3\","
		"\"entry\":{\"name\":\"main\",\"nodes\":[]},"
		"\"records\":{},\"pipelines\":{}}";
	if (access(web->path, F_OK) && errno == ENOENT)
		return send_json(conn, 200, empty_project);
	size_t size = 0;
	sp_diagnostic diag = {};
	char *text = sp_read_file(web->path, &size, &diag);
	if (!text)
		return reply(conn, 500, diag.text);
	int code = strspn(text, " \t\r\n") == size
			   ? send_json(conn, 200, empty_project)
			   : respond(conn, 200, "application/json", text, size);
	free(text);
	return code;
}

static char *request_body(mg_connection *conn, long long len)
{
	if (len <= 0 || len > SP_VALUE_MAX_BYTES)
		return nullptr;
	size_t size = len;
	char *text = static_cast<char *>(malloc(size));
	size_t done = 0;
	while (text && done < size) {
		int count = mg_read(conn, text + done, size - done);
		if (count <= 0) {
			free(text);
			return nullptr;
		}
		done += count;
	}
	return text;
}

static int validate_request(
	mg_connection *conn, server *web, bool save, long long length)
{
	char *text = request_body(conn, length);
	if (!text)
		return reply(conn, 400, "Expected a complete flow JSON body");
	sp_diagnostic diag = {};
	sp_flow *flow = nullptr;
	sp_status status =
		sp_flow_compile(web->runtime, text, length, &flow, &diag);
	size_t memory_bytes = sp_flow_memory_bytes(flow);
	size_t buffer_bytes = sp_flow_buffer_pool_bytes(flow);
	sp_flow_destroy(flow);
	if (status == SP_OK && save)
		status = sp_write_file(web->path, text, length, &diag);
	free(text);
	if (status != SP_OK)
		return reply(conn, 400, diag.text);
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return send_json(conn, 500, "{}");
	yyjson_mut_val *obj = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, obj);
	yyjson_mut_obj_add_str(doc, obj, "message",
		save ? "Flow saved" : "Valid flow");
	yyjson_mut_obj_add_uint(doc, obj, "memory_bytes", memory_bytes);
	yyjson_mut_obj_add_uint(doc, obj, "buffer_pool_bytes", buffer_bytes);
	char *data = yyjson_mut_write(doc, 0, nullptr);
	yyjson_mut_doc_free(doc);
	int code = send_json(conn, data ? 200 : 500, data ? data : "{}");
	free(data);
	return code;
}

static int get(mg_connection *conn, server *web, const char *path)
{
	if (!strcmp(path, "/"))
		return respond(conn, 200, "text/html; charset=utf-8", html,
			sizeof(html) - 1);
	if (!strcmp(path, "/editor.css"))
		return respond(conn, 200, "text/css; charset=utf-8", css,
			sizeof(css) - 1);
	if (!strcmp(path, "/editor.js"))
		return respond(conn, 200, "text/javascript; charset=utf-8", js,
			sizeof(js) - 1);
	bool catalog = !strcmp(path, "/api/catalog");
	if (catalog || !strcmp(path, "/api/types")) {
		char *text = catalog ? sp_runtime_catalog(web->runtime) :
				       sp_runtime_types(web->runtime);
		int code = text ? send_json(conn, 200, text)
				: reply(conn, 500, "Could not read catalog");
		sp_runtime_free(text);
		return code;
	}
	if (!strcmp(path, "/api/flow"))
		return load_saved(conn, web);
	if (!strcmp(path, "/api/status"))
		return send_status(conn, web);
	return reply(conn, 404, "Unknown endpoint");
}

static int post(
	mg_connection *conn, server *web, const char *path, long long length)
{
	const char *type = mg_get_header(conn, "Content-Type");
	const char *origin = mg_get_header(conn, "Origin");
	char expected[48];
	snprintf(expected, sizeof(expected), "http://%s", web->host);
	if (!type || strcmp(type, "application/json") ||
		(origin && strcmp(origin, expected)))
		return reply(conn, 403, "Expected a local JSON request");
	if (!strcmp(path, "/api/validate"))
		return validate_request(conn, web, false, length);
	pthread_mutex_lock(&web->operations);
	int code;
	if (!strcmp(path, "/api/flow")) {
		code = validate_request(conn, web, true, length);
	} else if (!strcmp(path, "/api/start")) {
		code = start_run(conn, web);
	} else if (!strcmp(path, "/api/stop")) {
		stop_run(web);
		code = reply(conn, 200, "Flow stopped");
	} else {
		code = reply(conn, 404, "Unknown endpoint");
	}
	pthread_mutex_unlock(&web->operations);
	return code;
}

static int request(mg_connection *conn, void *context)
{
	auto *web = static_cast<server *>(context);
	const mg_request_info *info = mg_get_request_info(conn);
	const char *host = mg_get_header(conn, "Host");
	if (!host || strcmp(host, web->host))
		return reply(
			conn, 403, "Use the loopback address shown by serve");
	if (!strcmp(info->request_method, "GET"))
		return get(conn, web, info->local_uri);
	if (!strcmp(info->request_method, "POST"))
		return post(conn, web, info->local_uri, info->content_length);
	return reply(conn, 404, "Unknown endpoint");
}

int sp_serve(sp_runtime *runtime, const char *path, unsigned port,
	volatile sig_atomic_t *stop)
{
	server web = {};
	web.runtime = runtime;
	web.path = path;
	snprintf(web.host, sizeof(web.host), "127.0.0.1:%u", port);
	pthread_mutex_init(&web.operations, nullptr);
	pthread_mutex_init(&web.status_lock, nullptr);
	const char *options[] = {"listening_ports", web.host, "num_threads",
		"4", "request_timeout_ms", "5000", nullptr};
	mg_context *http = mg_start(nullptr, nullptr, options);
	if (http) {
		mg_set_request_handler(http, "/", request, &web);
		printf("Editor at http://%s/\n", web.host);
		while (!*stop) {
			const timespec interval = {0, 50000000};
			nanosleep(&interval, nullptr);
		}
		mg_stop(http);
		stop_run(&web);
	} else {
		fprintf(stderr, "Could not serve on %s\n", web.host);
	}
	pthread_mutex_destroy(&web.status_lock);
	pthread_mutex_destroy(&web.operations);
	return http ? 0 : 1;
}
