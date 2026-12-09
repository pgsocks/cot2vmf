#define _GNU_SOURCE
#include <stream_pipeline/runtime.h>

#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char project[] =
	"{\"format\":\"stream-pipeline/3\",\"records\":{},\"pipelines\":{},"
	"\"entry\":{\"name\":\"main\",\"nodes\":[{\"id\":\"lattice\","
	"\"action\":\"lattice.entity.stream\",\"settings\":{"
	"\"max_message_bytes\":65536}}]}}";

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

static bool wait_marker(const char *directory, const char *marker,
	int number, sp_flow *flow, sp_diagnostic *diagnostic)
{
	char path[4096];
	int length = snprintf(path, sizeof(path), "%s/%s-%d", directory,
		marker, number);
	if (length < 0 || (size_t)length >= sizeof(path))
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

static bool cycle(const char *module, const char *directory, int number,
	int descriptors, int threads)
{
	sp_runtime *runtime = NULL;
	sp_flow *flow = NULL;
	sp_diagnostic diagnostic = {0};
	bool ok = sp_runtime_create(false, &runtime, &diagnostic) == SP_OK &&
		sp_runtime_load_module(runtime, module, &diagnostic) == SP_OK &&
		sp_flow_compile(runtime, project, sizeof(project) - 1, &flow,
			&diagnostic) == SP_OK &&
		sp_flow_open(flow, &diagnostic) == SP_OK &&
		wait_marker(directory, "ready", number, flow, &diagnostic);
	sp_flow_destroy(flow);
	int current_fds = entries("/proc/self/fd");
	int current_threads = entries("/proc/self/task");
	if (current_fds != descriptors || current_threads != threads) {
		fprintf(stderr,
			"cycle %d before unload: fds %d/%d, threads %d/%d\n",
			number, current_fds, descriptors, current_threads,
			threads);
		ok = false;
	}
	sp_runtime_destroy(runtime);
	void *loaded = dlopen(module, RTLD_NOW | RTLD_NOLOAD);
	if (loaded) {
		dlclose(loaded);
		fprintf(stderr, "Lattice module still loaded after cycle %d\n",
			number);
		return false;
	}
	if (ok)
		ok = wait_marker(directory, "cancelled", number, NULL,
			&diagnostic);
	if (!ok)
		fprintf(stderr, "Lattice lifecycle cycle %d failed: %s\n",
			number, diagnostic.text);
	return ok;
}

int main(int argc, char **argv)
{
	if (argc != 3)
		return 2;
	int descriptors = entries("/proc/self/fd");
	int threads = entries("/proc/self/task");
	if (descriptors < 0 || threads < 0)
		return 1;
	for (int number = 1; number <= 5; ++number)
		if (!cycle(argv[1], argv[2], number, descriptors, threads))
			return 1;
	return 0;
}
