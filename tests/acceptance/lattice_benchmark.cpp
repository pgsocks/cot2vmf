#include "lattice_benchmark.h"

#include <stream_pipeline/runtime.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace std::chrono_literals;

struct measurements {
	std::vector<uint64_t> pumps;
	std::vector<uint64_t> events;
	std::vector<uint64_t> udp;
	size_t lattice_messages = 0;
	bool ordered = true;
	bool stop = false;
	bool upstream_stalled = false;
	std::string error;
};

struct udp_sample {
	uint64_t sequence;
	uint64_t sent_ns;
};

static measurements *result;

static uint64_t now_ns()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

static sp_status lattice_sink(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit, void *, sp_diagnostic *)
{
	sp_span id = sp_get_span(sp_get_item(in[0], 0));
	char expected[32];
	int size = snprintf(expected, sizeof(expected), "bench-%zu",
		result->lattice_messages++);
	result->ordered &= id.size == static_cast<size_t>(size) &&
		!memcmp(expected, id.data, id.size);
	return result->ordered ? SP_OK : SP_ERROR;
}

static sp_status udp_sink(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit, void *, sp_diagnostic *)
{
	sp_span packet = sp_get_span(in[0]);
	if (packet.size != sizeof(udp_sample))
		return SP_ERROR;
	udp_sample sample;
	memcpy(&sample, packet.data, sizeof(sample));
	result->ordered &= sample.sequence == result->udp.size();
	result->udp.push_back(now_ns() - sample.sent_ns);
	return result->ordered ? SP_OK : SP_ERROR;
}

static sp_status plan_sink(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *, sp_value_bound *,
	size_t output_count, sp_action_memory *memory, sp_diagnostic *)
{
	if (output_count)
		return SP_ERROR;
	*memory = {};
	return SP_OK;
}

static sp_status register_sinks(const sp_host_v5 *host)
{
	static const sp_port identifier[] = {{"value", "optional<text>", 0}};
	static const sp_port packet[] = {{"data", "octets", 0}};
	static const sp_action actions[] = {
		{"benchmark.entity-id", "Benchmark Entity ID", identifier, 1,
			nullptr, 0, nullptr, 0, 0, nullptr, nullptr,
			lattice_sink, nullptr},
		{"benchmark.udp", "Benchmark UDP", packet, 1, nullptr, 0,
			nullptr, 0, 0, nullptr, nullptr, udp_sink, nullptr}};
	static const sp_action_memory memory = {};
	for (const auto &action : actions)
		if (host->add_action(host->context, &action) != SP_OK ||
			host->add_action_memory(host->context, &action, &memory)
				!= SP_OK ||
			host->add_memory_plan(host->context, &action, plan_sink)
				!= SP_OK ||
			host->require_class_allocations(host->context, &action)
				!= SP_OK)
			return SP_ERROR;
	return SP_OK;
}

static sockaddr_in loopback(uint16_t port)
{
	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons(port);
	return address;
}

static uint16_t free_udp_port()
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	sockaddr_in address = loopback(0);
	auto *generic = reinterpret_cast<sockaddr *>(&address);
	socklen_t size = sizeof(address);
	bool success = !bind(fd, generic, size) &&
		!getsockname(fd, generic, &size);
	close(fd);
	return success ? ntohs(address.sin_port) : 0;
}

static void send_samples(uint16_t port, size_t count, std::atomic_bool &failed)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		failed = true;
		return;
	}
	sockaddr_in address = loopback(port);
	auto *target = reinterpret_cast<const sockaddr *>(&address);
	auto start = std::chrono::steady_clock::now();
	for (size_t i = 0; i < count; ++i) {
		std::this_thread::sleep_until(start + i * 2ms);
		udp_sample sample = {i, now_ns()};
		if (sendto(fd, &sample, sizeof(sample), 0, target,
			    sizeof(address)) != sizeof(sample)) {
			failed = true;
			break;
		}
	}
	close(fd);
}

static std::string flow_document(const lattice_benchmark_case &workload,
	uint16_t udp_port)
{
	std::string nodes =
		R"({"id":"lattice","action":"lattice.entity.stream",)"
		R"("settings":{"max_message_bytes":)" +
		std::to_string(workload.alias_bytes + 65536u);
	if (workload.snapshot)
		nodes += R"(,"snapshot":true)";
	nodes += R"(},"subcards":[{"id":"component-aliases",)"
		R"("action":"lattice.get.message",)"
		R"("settings":{"path":"entity.aliases"}})";
	if (workload.positions)
		nodes += R"(,{"id":"component-location",)"
			R"("action":"lattice.get.message",)"
			R"("settings":{"path":"entity.location"}})";
	if (workload.positions > 1)
		nodes += R"(,{"id":"component-geo-shape",)"
			R"("action":"lattice.get.message",)"
			R"("settings":{"path":"entity.geo_shape"}})";
	nodes += "]}";
	nodes += R"(},{"id":"identity","action":"lattice.get.text",
		"settings":{"path":"entity.entity_id"},
		"inputs":{"message":{"node":"lattice","output":"message"}}},
		{"id":"check","action":"benchmark.entity-id",
		"inputs":{"value":{"node":"identity","output":"value"}}})";
	if (udp_port)
		nodes += R"(,{"id":"udp","action":"udp.receive",
			"settings":{"address":"127.0.0.1","port":)" +
			std::to_string(udp_port) +
			R"(}},{"id":"timing","action":"benchmark.udp","inputs":{
			"data":{"node":"udp","output":"data"}}})";
	return R"({"format":"stream-pipeline/3","event_queue_capacity":1,
		"records":{},"pipelines":{},
		"entry":{"name":"benchmark","nodes":[)" + nodes + "]}}";
}

static bool should_stop(void *user)
{
	return static_cast<measurements *>(user)->stop;
}

static void report_error(void *user, const sp_outcome *outcome)
{
	if (!strcmp(outcome->status, "error")) {
		auto *measure = static_cast<measurements *>(user);
		measure->error = std::string(outcome->node) + ": " +
			outcome->diagnostic;
	}
}

static bool exists(const std::string &path)
{
	return access(path.c_str(), F_OK) == 0;
}

static bool drive(sp_flow *flow, const lattice_benchmark_case &workload,
	const std::string &directory, uint16_t udp_port, measurements &measure,
	sp_diagnostic &diagnostic)
{
	const bool pause = !strcmp(workload.name, "paused");
	const bool cancel = !strcmp(workload.name, "cancel");
	const std::string ready = directory + "/ready";
	const std::string sent = directory + "/sent";
	std::thread sender;
	std::atomic_bool send_failed = false;
	uint64_t ready_at = 0;
	bool paused = false;
	sp_pump_status status = SP_PUMP_IDLE;
	const uint64_t deadline = now_ns() + 15000000000ULL;
	while (now_ns() < deadline && !send_failed) {
		if (!ready_at && (udp_port || cancel) && exists(ready)) {
			ready_at = now_ns();
			if (udp_port)
				sender = std::thread(send_samples, udp_port,
					workload.udp_messages,
					std::ref(send_failed));
		}
		if (!workload.snapshot) {
			if (cancel)
				measure.stop = ready_at &&
					now_ns() - ready_at >= 125000000ULL;
			else
				measure.stop =
					measure.udp.size() == workload.udp_messages &&
					measure.lattice_messages == workload.messages;
		}
		sp_pump_event event = {};
		const uint64_t before = now_ns();
		status = sp_flow_pump(flow, should_stop, report_error, &measure,
			&event, &diagnostic);
		uint64_t duration = now_ns() - before;
		measure.pumps.push_back(duration);
		if (status == SP_PUMP_EVENT) {
			measure.events.push_back(duration);
			if (event.failed)
				break;
			if (pause && !paused) {
				std::ofstream(directory + "/paused").put('\n');
				std::this_thread::sleep_for(400ms);
				measure.upstream_stalled = !exists(sent);
				std::ofstream(directory + "/resumed").put('\n');
				paused = true;
			}
		} else if (status == SP_PUMP_IDLE) {
			std::this_thread::sleep_for(200us);
		} else {
			break;
		}
	}
	if (sender.joinable())
		sender.join();
	return !send_failed && measure.ordered && measure.error.empty() &&
		measure.lattice_messages == workload.messages &&
		measure.udp.size() == workload.udp_messages &&
		(workload.snapshot ? status == SP_PUMP_END
				   : status == SP_PUMP_CANCELLED);
}

static double percentile(const std::vector<uint64_t> &sample, unsigned rank)
{
	if (sample.empty())
		return 0;
	size_t index = (sample.size() * rank + 99) / 100 - 1;
	return sample[index] / 1000000.0;
}

int main(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "Usage: %s MODULE WORKLOAD FIXTURE_DIR\n",
			argv[0]);
		return 2;
	}
	const lattice_benchmark_case *workload =
		lattice_benchmark_find(argv[2]);
	if (!workload)
		return 2;
	uint16_t udp_port = workload->udp_messages ? free_udp_port() : 0;
	if (workload->udp_messages && !udp_port)
		return 2;
	sp_runtime *runtime = nullptr;
	sp_flow *flow = nullptr;
	sp_diagnostic diagnostic = {};
	measurements measure;
	measure.pumps.reserve(100000);
	measure.events.reserve(workload->messages + workload->udp_messages);
	measure.udp.reserve(workload->udp_messages);
	result = &measure;
	const std::string document =
		flow_document(*workload, udp_port);
	uint64_t start = now_ns();
	bool ready = sp_runtime_create(true, &runtime, &diagnostic) == SP_OK;
	ready = ready &&
		sp_runtime_load_module(runtime, argv[1], &diagnostic) == SP_OK;
	bool opened = ready &&
		sp_runtime_register_v5(runtime, register_sinks, &diagnostic) ==
			SP_OK &&
		sp_flow_compile(runtime, document.data(), document.size(),
			&flow, &diagnostic) == SP_OK &&
		sp_flow_open(flow, &diagnostic) == SP_OK;
	bool success = opened && drive(flow, *workload, argv[3], udp_port,
		measure, diagnostic);
	uint64_t finished = now_ns();
	size_t planned = sp_flow_memory_bytes(flow);
	sp_flow_destroy(flow);
	sp_runtime_destroy(runtime);
	double cleanup = (now_ns() - finished) / 1000000.0;
	if (!success) {
		fprintf(stderr, "Benchmark %s failed after %zu Lattice and %zu "
			"UDP events: %s %s\n", workload->name,
			measure.lattice_messages, measure.udp.size(),
			measure.error.c_str(), diagnostic.text);
		return 1;
	}
	std::sort(measure.pumps.begin(), measure.pumps.end());
	std::sort(measure.events.begin(), measure.events.end());
	std::sort(measure.udp.begin(), measure.udp.end());
	double elapsed = (finished - start) / 1000000000.0;
	rusage runner = {}, children = {};
	getrusage(RUSAGE_SELF, &runner);
	getrusage(RUSAGE_CHILDREN, &children);
	printf("{\"poll_samples\":%zu,\"poll_p50_ms\":%.6f,"
		"\"poll_p95_ms\":%.6f,\"poll_p99_ms\":%.6f,"
		"\"poll_max_ms\":%.6f,\"dispatch_p99_ms\":%.6f,"
		"\"udp_p99_ms\":%.6f,\"lattice_events\":%zu,\"udp_events\":%zu,"
		"\"lattice_events_per_second\":%.3f,\"elapsed_seconds\":%.6f,"
		"\"planned_pool_bytes\":%zu,\"cleanup_ms\":%.6f,"
		"\"upstream_stalled\":%s,"
		"\"runner_peak_rss_kib\":%ld,\"child_peak_rss_kib\":%ld}\n",
		measure.pumps.size(), percentile(measure.pumps, 50),
		percentile(measure.pumps, 95), percentile(measure.pumps, 99),
		percentile(measure.pumps, 100), percentile(measure.events, 99),
		percentile(measure.udp, 99), measure.lattice_messages,
		measure.udp.size(), measure.lattice_messages / elapsed, elapsed,
		planned, cleanup, measure.upstream_stalled ? "true" : "false",
		runner.ru_maxrss, children.ru_maxrss);
	return 0;
}
