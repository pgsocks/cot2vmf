#define _GNU_SOURCE
#include <stream_pipeline/runtime.h>

#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void *lattice_host_open(void);
bool lattice_host_ping(void *client);
void lattice_host_close(void *client);
const sp_value *lattice_host_retain_event(const sp_value *value);

static const char project[] =
	"{\"format\":\"stream-pipeline/3\",\"records\":{},\"pipelines\":{},"
	"\"entry\":{\"name\":\"main\",\"nodes\":[{\"id\":\"lattice\","
	"\"action\":\"lattice.entity.stream\",\"settings\":{"
	"\"max_message_bytes\":65536},\"subcards\":[{\"id\":"
	"\"component-aliases\",\"action\":\"lattice.get.message\","
	"\"settings\":{\"path\":\"entity.aliases\"}}]}]}}";

static const char capture_project[] =
	"{\"format\":\"stream-pipeline/3\",\"records\":{},\"pipelines\":{},"
	"\"entry\":{\"name\":\"main\",\"nodes\":[{\"id\":\"lattice\","
	"\"action\":\"lattice.entity.stream\",\"settings\":{"
	"\"max_message_bytes\":65536},\"subcards\":[{\"id\":"
	"\"component-aliases\",\"action\":\"lattice.get.message\","
	"\"settings\":{\"path\":\"entity.aliases\"}}]},{\"id\":\"aliases\","
	"\"action\":\"lattice.get.message\",\"settings\":{"
	"\"path\":\"entity.aliases\"},\"inputs\":{\"message\":{"
	"\"node\":\"lattice\",\"output\":\"message\"}}},{\"id\":\"capture\","
	"\"action\":\"fixture.capture-lattice\",\"inputs\":{\"value\":{"
	"\"node\":\"aliases\",\"output\":\"value\"}}},{\"id\":\"items\","
	"\"action\":\"lattice.each-item\",\"settings\":{"
	"\"scope\":\"entity.aliases\",\"path\":\"alternate_ids\"},"
	"\"inputs\":{\"message\":{\"node\":\"aliases\","
	"\"output\":\"value\"}}}]}}";

static const sp_value *retained_event;

static sp_status capture_event(void *state, uint64_t event_id,
	const sp_value *const *inputs, size_t count, sp_emit emit,
	void *context, sp_diagnostic *diagnostic)
{
	(void)state;
	(void)event_id;
	(void)emit;
	(void)context;
	(void)diagnostic;
	if (count != 1 || !inputs[0] || retained_event)
		return SP_ERROR;
	retained_event = lattice_host_retain_event(sp_get_item(inputs[0], 0));
	return retained_event ? SP_OK : SP_ERROR;
}

static sp_status capture_plan(sp_settings settings,
	const char *const *input_types, const sp_value_bound *inputs,
	size_t input_count, const char *const *output_types,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diagnostic)
{
	(void)settings;
	(void)input_types;
	(void)inputs;
	(void)input_count;
	(void)output_types;
	(void)outputs;
	(void)output_count;
	(void)diagnostic;
	*memory = (sp_action_memory){0};
	return SP_OK;
}

static sp_status register_capture(const sp_host_v5 *host)
{
	static const sp_port input = {"value", "optional<lattice.message>", 0};
	static const sp_action action = {"fixture.capture-lattice", "Capture",
		&input, 1, NULL, 0, NULL, 0, 0, NULL, NULL, capture_event, NULL};
	static const sp_action_memory memory = {0};
	if (host->add_action(host->context, &action) != SP_OK ||
		host->add_action_memory(host->context, &action, &memory) != SP_OK ||
		host->add_memory_plan(host->context, &action, capture_plan) != SP_OK)
		return SP_ERROR;
	return host->require_class_allocations(host->context, &action);
}

struct resources {
	int descriptors;
	int threads;
};

static int entries(const char *directory)
{
	DIR *dir = opendir(directory);
	if (!dir)
		return -1;
	int count = 0;
	while (readdir(dir))
		++count;
	closedir(dir);
	return count;
}

static struct resources resources(void)
{
	return (struct resources){entries("/proc/self/fd"),
		entries("/proc/self/task")};
}

static bool settled_resources(struct resources *result)
{
	const struct timespec delay = {0, 10000000};
	struct resources previous = {-1, -1};
	unsigned stable = 0;
	for (unsigned attempt = 0; attempt < 300; ++attempt) {
		struct resources current = resources();
		if (current.descriptors < 0 || current.threads < 0)
			return false;
		if (current.descriptors == previous.descriptors &&
			current.threads == previous.threads)
			++stable;
		else
			stable = 0;
		if (stable == 4) {
			*result = current;
			return true;
		}
		previous = current;
		nanosleep(&delay, NULL);
	}
	fprintf(stderr, "Lattice resources did not settle\n");
	return false;
}

static bool marker_path(char *path, size_t capacity, const char *directory,
	const char *marker, int number)
{
	int length = snprintf(path, capacity, "%s/%s-%d", directory,
		marker, number);
	return length >= 0 && (size_t)length < capacity;
}

static bool wait_marker(const char *directory, const char *marker,
	int number, sp_flow *flow, sp_diagnostic *diagnostic)
{
	char path[4096];
	if (!marker_path(path, sizeof(path), directory, marker, number))
		return false;
	const struct timespec delay = {0, 1000000};
	for (int attempt = 0; attempt < 3000; ++attempt) {
		if (access(path, F_OK) == 0)
			return true;
		if (flow && sp_flow_pump(flow, NULL, NULL, NULL, NULL,
			diagnostic) != SP_PUMP_IDLE)
			return false;
		nanosleep(&delay, NULL);
	}
	return false;
}

static bool module_loaded(const char *path)
{
	void *loaded = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
	if (!loaded)
		return false;
	dlclose(loaded);
	return true;
}

static bool check_unloaded(const char *module, const char *provider)
{
	if (module_loaded(module)) {
		fprintf(stderr, "Lattice module still loaded after runtime close\n");
		return false;
	}
	if (provider && !module_loaded(provider)) {
		fprintf(stderr, "Lattice provider did not remain resident\n");
		return false;
	}
	return true;
}

static bool open_flow(const char *module, sp_runtime **runtime,
	sp_flow **flow, sp_diagnostic *diagnostic)
{
	return sp_runtime_create(false, runtime, diagnostic) == SP_OK &&
		sp_runtime_load_module(*runtime, module, diagnostic) == SP_OK &&
		sp_flow_compile(*runtime, project, sizeof(project) - 1, flow,
			diagnostic) == SP_OK &&
		sp_flow_open(*flow, diagnostic) == SP_OK;
}

static bool overlap(const char *module, const char *provider,
	const char *directory, void *host)
{
	sp_runtime *first_runtime = NULL;
	sp_runtime *second_runtime = NULL;
	sp_flow *first = NULL;
	sp_flow *second = NULL;
	sp_diagnostic diagnostic = {0};
	bool ok = open_flow(module, &first_runtime, &first, &diagnostic) &&
		wait_marker(directory, "ready", 1, first, &diagnostic) &&
		open_flow(module, &second_runtime, &second, &diagnostic) &&
		wait_marker(directory, "ready", 2, second, &diagnostic);
	sp_flow_destroy(first);
	sp_runtime_destroy(first_runtime);
	if (ok && !module_loaded(module)) {
		fprintf(stderr, "Closing one runtime unloaded the active module\n");
		ok = false;
	}
	if (ok)
		ok = wait_marker(directory, "cancelled", 1, NULL, &diagnostic);
	if (ok && !lattice_host_ping(host)) {
		fprintf(stderr, "Host gRPC failed while another flow was open\n");
		ok = false;
	}
	char cancelled[4096];
	if (ok && !marker_path(cancelled, sizeof(cancelled), directory,
			"cancelled", 2))
		ok = false;
	const struct timespec delay = {0, 1000000};
	for (int i = 0; ok && i < 100; ++i) {
		if (access(cancelled, F_OK) == 0 ||
			sp_flow_pump(second, NULL, NULL, NULL, NULL,
				&diagnostic) != SP_PUMP_IDLE) {
			fprintf(stderr, "Closing one runtime disrupted another\n");
			ok = false;
		}
		nanosleep(&delay, NULL);
	}
	sp_flow_destroy(second);
	sp_runtime_destroy(second_runtime);
	if (ok)
		ok = check_unloaded(module, provider) &&
			wait_marker(directory, "cancelled", 2, NULL, &diagnostic);
	if (ok && !lattice_host_ping(host)) {
		fprintf(stderr, "Host gRPC failed after plugin unload\n");
		ok = false;
	}
	if (!ok)
		fprintf(stderr, "Overlapping Lattice runtimes failed: %s\n",
			diagnostic.text);
	return ok;
}

static bool cycle(const char *module, const char *provider,
	const char *directory, int number, struct resources baseline, void *host)
{
	sp_runtime *runtime = NULL;
	sp_flow *flow = NULL;
	sp_diagnostic diagnostic = {0};
	bool ok = open_flow(module, &runtime, &flow, &diagnostic) &&
		wait_marker(directory, "ready", number, flow, &diagnostic);
	sp_flow_destroy(flow);
	sp_runtime_destroy(runtime);
	if (ok)
		ok = check_unloaded(module, provider) &&
			wait_marker(directory, "cancelled", number, NULL,
				&diagnostic);
	if (ok && !lattice_host_ping(host)) {
		fprintf(stderr, "Host gRPC failed after cycle %d\n", number);
		ok = false;
	}
	struct resources current;
	if (ok)
		ok = settled_resources(&current);
	if (ok && (current.descriptors > baseline.descriptors ||
			current.threads > baseline.threads)) {
		fprintf(stderr, "cycle %d: fds %d/%d, threads %d/%d\n",
			number, current.descriptors, baseline.descriptors,
			current.threads, baseline.threads);
		ok = false;
	}
	if (!ok)
		fprintf(stderr, "Lattice lifecycle cycle %d failed: %s\n",
			number, diagnostic.text);
	return ok;
}

static bool wait_capture(sp_flow *flow, sp_diagnostic *diagnostic)
{
	const struct timespec delay = {0, 1000000};
	for (int i = 0; !retained_event && i < 3000; ++i) {
		sp_pump_event event = {0};
		sp_pump_status status = sp_flow_pump(flow, NULL, NULL, NULL,
			&event, diagnostic);
		if ((status != SP_PUMP_EVENT && status != SP_PUMP_IDLE) ||
			(status == SP_PUMP_EVENT && event.failed))
			return false;
		if (!retained_event)
			nanosleep(&delay, NULL);
	}
	return retained_event != NULL;
}

static bool retained_case(const char *module, const char *provider,
	const char *directory, struct resources baseline, void *host)
{
	sp_runtime *runtime = NULL;
	sp_flow *flow = NULL;
	sp_diagnostic diagnostic = {0};
	bool ok = sp_runtime_create(false, &runtime, &diagnostic) == SP_OK &&
		sp_runtime_load_module(runtime, module, &diagnostic) == SP_OK &&
		sp_runtime_register_v5(runtime, register_capture, &diagnostic) ==
			SP_OK &&
		sp_flow_compile(runtime, capture_project, sizeof(capture_project) - 1,
			&flow, &diagnostic) == SP_OK &&
		sp_flow_open(flow, &diagnostic) == SP_OK &&
		wait_marker(directory, "ready", 8, flow, &diagnostic);
	size_t planned = sp_flow_memory_bytes(flow);
	if (ok)
		ok = planned && wait_capture(flow, &diagnostic);
	/* The fixture has already sent a second update. Its read waits for
	 * the host to release the last nested view of the first update.
	 */
	const struct timespec delay = {0, 1000000};
	for (unsigned i = 0; ok && i < 100; ++i) {
		ok = sp_flow_pump(flow, NULL, NULL, NULL, NULL, &diagnostic)
			== SP_PUMP_IDLE;
		nanosleep(&delay, NULL);
	}
	sp_value_release(retained_event);
	retained_event = NULL;
	if (ok)
		ok = wait_capture(flow, &diagnostic);
	for (int i = 0; ok && i < 2048; ++i) {
		sp_pump_event event;
		ok = sp_flow_pump(flow, NULL, NULL, NULL, &event, &diagnostic)
			== SP_PUMP_EVENT && !event.failed &&
			sp_flow_memory_bytes(flow) == planned;
	}
	if (ok)
		ok = sp_flow_pump(flow, NULL, NULL, NULL, NULL, &diagnostic)
			== SP_PUMP_IDLE;
	sp_flow_destroy(flow);
	sp_runtime_destroy(runtime);
	if (ok)
		ok = check_unloaded(module, provider) &&
			wait_marker(directory, "cancelled", 8, NULL, &diagnostic);
	if (ok && (!sp_get_object(retained_event, "lattice.message") ||
			!sp_unsafe_get_backing(retained_event,
				"lattice.message"))) {
		fprintf(stderr, "Retained Lattice event lost its backing\n");
		ok = false;
	}
	sp_value_release(retained_event);
	retained_event = NULL;
	if (ok && !lattice_host_ping(host)) {
		fprintf(stderr, "Host gRPC failed after event release\n");
		ok = false;
	}
	struct resources current;
	if (ok)
		ok = settled_resources(&current);
	if (ok && (current.descriptors > baseline.descriptors ||
			current.threads > baseline.threads)) {
		fprintf(stderr, "retained event: fds %d/%d, threads %d/%d\n",
			current.descriptors, baseline.descriptors,
			current.threads, baseline.threads);
		ok = false;
	}
	if (!ok)
		fprintf(stderr, "Retained Lattice event test failed: %s\n",
			diagnostic.text);
	return ok;
}

int main(int argc, char **argv)
{
	if (argc != 3 && argc != 4)
		return 2;
	const char *provider = argc == 4 ? argv[3] : NULL;
	void *host = lattice_host_open();
	if (!host || !lattice_host_ping(host)) {
		fprintf(stderr, "Could not establish host gRPC client\n");
		lattice_host_close(host);
		return 1;
	}
	bool ok = overlap(argv[1], provider, argv[2], host);
	struct resources baseline;
	if (ok)
		ok = settled_resources(&baseline);
	for (int number = 3; ok && number <= 7; ++number)
		ok = cycle(argv[1], provider, argv[2], number, baseline, host);
	if (ok && provider)
		ok = retained_case(argv[1], provider, argv[2], baseline, host);
	lattice_host_close(host);
	return ok ? 0 : 1;
}
