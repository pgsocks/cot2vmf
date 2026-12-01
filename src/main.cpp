#include "internal.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t interrupted = 0;

static void interrupt(int)
{
	interrupted = 1;
}

static bool stop(void *)
{
	return interrupted != 0;
}

static void report(void *, const sp_outcome *outcome)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return;
	yyjson_mut_val *obj = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, obj);
	yyjson_mut_obj_add_uint(doc, obj, "event", outcome->id);
	yyjson_mut_obj_add_str(doc, obj, "node", outcome->node);
	yyjson_mut_obj_add_str(doc, obj, "status", outcome->status);
	if (outcome->pipeline)
		yyjson_mut_obj_add_str(doc, obj, "pipeline", outcome->pipeline);
	if (outcome->clause)
		yyjson_mut_obj_add_uint(doc, obj, "clause", outcome->clause);
	if (*outcome->diagnostic)
		yyjson_mut_obj_add_str(
			doc, obj, "diagnostic", outcome->diagnostic);
	char *line = yyjson_mut_write(doc, 0, nullptr);
	if (line)
		puts(line);
	free(line);
	yyjson_mut_doc_free(doc);
}

static bool positive(const char *text, uint64_t *out)
{
	if (!text || !*text || strspn(text, "0123456789") != strlen(text))
		return false;
	errno = 0;
	*out = strtoull(text, nullptr, 10);
	return !errno && *out > 0;
}

static int usage()
{
	fputs("Usage: stream-pipeline [--no-static-json] [--module PATH]… "
	      "catalog\n"
	      "       stream-pipeline [OPTIONS] types\n"
	      "       stream-pipeline [OPTIONS] validate FLOW\n"
	      "       stream-pipeline [OPTIONS] run FLOW [--events COUNT]\n"
	      "       stream-pipeline [OPTIONS] serve [FLOW] [--port PORT]\n"
	      "       serve uses ./flow.json when FLOW is omitted.\n",
		stderr);
	return 2;
}

int main(int argc, char **argv)
{
	const char *modules[32];
	size_t count = 0;
	bool json = true;
	int index = 1;
	while (index < argc) {
		if (!strcmp(argv[index], "--no-static-json")) {
			json = false;
			++index;
		} else if (!strcmp(argv[index], "--module") &&
			   index + 1 < argc && count < SP_COUNT(modules)) {
			modules[count++] = argv[index + 1];
			index += 2;
		} else {
			break;
		}
	}
	if (index == argc)
		return usage();
	const char *command = argv[index++];
	bool catalog = !strcmp(command, "catalog");
	bool types = !strcmp(command, "types");
	bool validate = !strcmp(command, "validate");
	bool run = !strcmp(command, "run");
	bool serve = !strcmp(command, "serve");
	const char *path = nullptr;
	if (index < argc && !(serve && !strcmp(argv[index], "--port")))
		path = argv[index++];
	uint64_t maximum = 0;
	uint64_t port = 8061;
	if (index + 2 == argc && run && !strcmp(argv[index], "--events") &&
		positive(argv[index + 1], &maximum))
		index += 2;
	if (index + 2 == argc && serve && !strcmp(argv[index], "--port") &&
		positive(argv[index + 1], &port) && port <= 65535)
		index += 2;
	if (index != argc || ((catalog || types) && path) ||
		((validate || run) && !path) ||
		!(catalog || types || validate || run || serve))
		return usage();

	struct sigaction signals = {};
	signals.sa_handler = interrupt;
	sigemptyset(&signals.sa_mask);
	sigaction(SIGTERM, &signals, nullptr);
	sigaction(SIGINT, &signals, nullptr);
	setvbuf(stdout, nullptr, _IOLBF, 0);
	sp_diagnostic diag = {};
	sp_registry registry = {};
	sp_status status = sp_registry_init(&registry, json, &diag);
	for (size_t i = 0; status == SP_OK && i < count; ++i)
		status = sp_registry_load(&registry, modules[i], &diag);
	int exit_code = 1;
	if (status == SP_OK && (catalog || types)) {
		char *output = types ? sp_types_catalog(&registry) :
				       sp_catalog(&registry);
		if (output) {
			puts(output);
			exit_code = 0;
		}
		free(output);
	} else if (status == SP_OK && serve) {
		const char *saved = path ? path : "flow.json";
		exit_code = sp_serve(&registry, saved, port, &interrupted);
	} else if (status == SP_OK) {
		size_t size = 0;
		char *text = sp_read_file(path, &size, &diag);
		sp_graph *graph = nullptr;
		status = text ? sp_compile(&registry, text, size, &graph, &diag)
			      : SP_ERROR;
		free(text);
		if (status == SP_OK && run)
			status = sp_graph_open(graph, &diag);
		if (status == SP_OK && run)
			status = sp_graph_run(
				graph, maximum, stop, report, nullptr, &diag);
		if (status == SP_OK && validate)
			puts("Valid flow");
		sp_graph_destroy(graph);
		exit_code = status == SP_OK ? 0 : 1;
	}
	if (*diag.text)
		fprintf(stderr, "%s\n", diag.text);
	sp_registry_destroy(&registry);
	return exit_code;
}
