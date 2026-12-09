#include "entity_event.h"
#include "protocol.h"

#include "anduril/entitymanager/v1/entity_manager_api.pub.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <string>

#ifdef SP_LATTICE_TEST_TRANSPORT
#include <fstream>
#include <iterator>
#endif

namespace em = anduril::entitymanager::v1;

struct sandbox_credentials {
	const char *environment_token;
	const char *sandboxes_token;
};

struct peer_monitor {
	std::mutex mutex;
	std::condition_variable changed;
	int finished_fd;
	grpc::ClientContext *active_rpc = nullptr;
	bool stopped = false;
};

struct attempt_result {
	grpc::StatusCode status;
	bool received_response;
	bool stopped;
	const char *error;
};

static bool send_all(const void *data, size_t size)
{
	const auto *next = static_cast<const uint8_t *>(data);
	while (size) {
		ssize_t written = send(LATTICE_SUBSCRIBER_FD, next, size,
			MSG_NOSIGNAL);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			return false;
		next += written;
		size -= written;
	}
	return true;
}

static bool send_frame(lattice_frame kind, const char *data, size_t size)
{
	if (!lattice_frame_size_valid(kind, size))
		return false;
	uint8_t header[LATTICE_FRAME_HEADER_SIZE] = {kind};
	uint32_t length = htonl(static_cast<uint32_t>(size));
	memcpy(header + 1, &length, sizeof(length));
	return send_all(header, sizeof(header)) && send_all(data, size);
}

static int send_error(const char *message)
{
	send_frame(LATTICE_ERROR_FRAME, message, strlen(message));
	return 1;
}

static void *watch_peer(void *context)
{
	auto *monitor = static_cast<peer_monitor *>(context);
	/* The parent never sends data. Readability marks socket shutdown. */
	pollfd wait[] = {{LATTICE_SUBSCRIBER_FD, POLLIN, 0},
		{monitor->finished_fd, POLLIN, 0}};
	int ready;
	do {
		ready = poll(wait, 2, -1);
	} while (ready < 0 && errno == EINTR);
	if (wait[1].revents & POLLIN)
		return nullptr;

	{
		std::lock_guard lock(monitor->mutex);
		monitor->stopped = true;
		if (monitor->active_rpc)
			monitor->active_rpc->TryCancel();
	}
	monitor->changed.notify_all();
	return nullptr;
}

static bool set_active_rpc(peer_monitor *monitor, grpc::ClientContext *rpc)
{
	std::lock_guard lock(monitor->mutex);
	monitor->active_rpc = monitor->stopped ? nullptr : rpc;
	return !monitor->stopped;
}

static void set_components(em::StreamEntityComponentsRequest *request,
	const char *components)
{
	if (!*components)
		return;
	const char *start = components;
	for (const char *next = components;; ++next) {
		if (*next != ',' && *next)
			continue;
		request->add_components_to_include(
			std::string(start, static_cast<size_t>(next - start)));
		if (!*next)
			return;
		start = next + 1;
	}
}

static attempt_result read_events(em::EntityManagerAPI::Stub *stub,
	const sandbox_credentials &credentials, bool snapshot,
	bool all_components, const char *components, int max_message_bytes,
	peer_monitor *monitor)
{
	grpc::ClientContext context;
	context.AddMetadata("authorization",
		std::string("Bearer ") + credentials.environment_token);
	context.AddMetadata("anduril-sandbox-authorization",
		std::string("Bearer ") + credentials.sandboxes_token);
	if (snapshot)
		context.set_deadline(std::chrono::system_clock::now() +
			std::chrono::seconds(60));

	em::StreamEntityComponentsRequest request;
	if (all_components)
		request.set_include_all_components(true);
	else
		set_components(&request, components);
	request.set_heartbeat_period_millis(5000);
	request.set_preexisting_only(snapshot);
	if (!set_active_rpc(monitor, &context))
		return {grpc::StatusCode::CANCELLED, false, true, nullptr};

	auto stream = stub->StreamEntityComponents(&context, request);
	attempt_result result = {};
	bool warned = false;
	em::StreamEntityComponentsResponse response;
	std::string encoded;
	while (stream->Read(&response)) {
		result.received_response = true;
		if (!response.has_entity_event() && response.has_heartbeat())
			continue;
		if (!response.has_entity_event() ||
			!lattice_entity_event_valid(response.entity_event())) {
			if (!warned)
				fputs("Lattice stream skipped an unknown or "
					"incomplete event\n", stderr);
			warned = true;
			continue;
		}
		const auto &event = response.entity_event();
		if (response.ByteSizeLong() > static_cast<size_t>(max_message_bytes) ||
			event.ByteSizeLong() > static_cast<size_t>(max_message_bytes)) {
			result.error = "Lattice response exceeds max_message_bytes";
			break;
		}
		if (!event.SerializeToString(&encoded)) {
			result.error = "could not serialize Lattice entity "
				"event";
			break;
		}
		if (!send_frame(LATTICE_PROTO_EVENT_FRAME, encoded.data(),
			encoded.size())) {
			result.stopped = true;
			break;
		}
	}
	if (result.error || result.stopped)
		context.TryCancel();
	result.status = stream->Finish().error_code();
	if (!set_active_rpc(monitor, nullptr))
		result.stopped = true;
	return result;
}

static int report_failure(grpc::StatusCode status)
{
	switch (status) {
	case grpc::StatusCode::UNAUTHENTICATED:
		return send_error("Lattice stream failed: UNAUTHENTICATED "
			"(check both sandbox tokens)");
	case grpc::StatusCode::PERMISSION_DENIED:
		return send_error("Lattice stream failed: PERMISSION_DENIED");
	case grpc::StatusCode::DEADLINE_EXCEEDED:
		return send_error("Lattice stream failed: DEADLINE_EXCEEDED");
	case grpc::StatusCode::INVALID_ARGUMENT:
		return send_error("Lattice stream failed: INVALID_ARGUMENT");
	case grpc::StatusCode::RESOURCE_EXHAUSTED:
		return send_error("Lattice stream failed: RESOURCE_EXHAUSTED "
			"(check max_message_bytes)");
	case grpc::StatusCode::UNAVAILABLE:
		return send_error("Lattice stream failed: UNAVAILABLE");
	default:
		char message[LATTICE_ERROR_MAX_BYTES + 1];
		snprintf(message, sizeof(message),
			"Lattice stream failed (gRPC status %d)", status);
		return send_error(message);
	}
}

static bool wait_before_retry(peer_monitor *monitor, unsigned delay_ms)
{
	std::unique_lock lock(monitor->mutex);
	return !monitor->changed.wait_for(lock,
		std::chrono::milliseconds(delay_ms),
		[monitor] { return monitor->stopped; });
}

static int subscribe(em::EntityManagerAPI::Stub *stub,
	const sandbox_credentials &credentials, bool snapshot,
	bool all_components, const char *components, int max_message_bytes,
	peer_monitor *monitor)
{
	constexpr unsigned initial_delay_ms = 1000;
	constexpr unsigned maximum_delay_ms = 30000;
	unsigned window_ms = initial_delay_ms;
	auto seed = std::chrono::steady_clock::now().time_since_epoch().count();
	std::minstd_rand random(static_cast<unsigned>(seed) ^ getpid());
	while (true) {
		auto result = read_events(stub, credentials, snapshot,
			all_components, components, max_message_bytes, monitor);
		if (result.stopped)
			return 0;
		if (result.error)
			return send_error(result.error);
		if (snapshot && result.status == grpc::StatusCode::OK) {
			send_frame(LATTICE_END_FRAME, nullptr, 0);
			return 0;
		}
		if (snapshot || (result.status != grpc::StatusCode::OK &&
			result.status != grpc::StatusCode::UNAVAILABLE))
			return report_failure(result.status);

		if (result.received_response)
			window_ms = initial_delay_ms;
		std::uniform_int_distribution<unsigned> jitter(window_ms / 2,
			window_ms);
		fputs("Lattice live stream disconnected, reconnecting\n",
			stderr);
		if (!wait_before_retry(monitor, jitter(random)))
			return 0;
		window_ms = window_ms >= maximum_delay_ms / 2 ?
			maximum_delay_ms : window_ms * 2;
	}
}

static bool parse_arguments(int argc, char **argv, bool *snapshot,
	bool *all_components, const char **components, int *max_message_bytes)
{
	bool components_seen = false;
	for (int index = 1; index < argc; ++index) {
		if (!strcmp(argv[index], "--snapshot") && !*snapshot) {
			*snapshot = true;
		} else if (!strcmp(argv[index], "--all-components") &&
			!*all_components) {
			*all_components = true;
		} else if (!strcmp(argv[index], "--components") &&
			!components_seen && index + 1 < argc) {
			*components = argv[++index];
			components_seen = true;
		} else if (!strcmp(argv[index], "--max-message-bytes") &&
			!*max_message_bytes && index + 1 < argc) {
			const char *text = argv[++index];
			if (!*text || strspn(text, "0123456789") != strlen(text))
				return false;
			errno = 0;
			char *end = nullptr;
			unsigned long number = strtoul(text, &end, 10);
			if (errno || *end || !number || number > INT_MAX)
				return false;
			*max_message_bytes = static_cast<int>(number);
		} else {
			return false;
		}
	}
	if (*all_components && components_seen)
		return false;
	if (!*max_message_bytes)
		return false;
	if (*all_components)
		return true;
	if (!components_seen)
		*components = "aliases";
	return lattice_component_list_valid(*components);
}

int main(int argc, char **argv)
{
	bool snapshot = false;
	bool all_components = false;
	const char *components = nullptr;
	int max_message_bytes = 0;
	if (!parse_arguments(argc, argv, &snapshot, &all_components,
		&components, &max_message_bytes))
		return 2;

	sockaddr_storage peer = {};
	socklen_t peer_size = sizeof(peer);
	if (getpeername(LATTICE_SUBSCRIBER_FD,
		reinterpret_cast<sockaddr *>(&peer), &peer_size) ||
		peer.ss_family != AF_UNIX)
		return 2;

	const char *endpoint = getenv("LATTICE_ENDPOINT");
	sandbox_credentials credentials = {getenv("ENVIRONMENT_TOKEN"),
		getenv("SANDBOXES_TOKEN")};
	const char *error = lattice_config_error(endpoint,
		credentials.environment_token, credentials.sandboxes_token);
	if (error)
		return send_error(error);

	/* HTTP tracing can log the authentication metadata. */
	unsetenv("GRPC_TRACE");
	std::string address = std::string(endpoint) + ":443";
	grpc::SslCredentialsOptions tls;
#ifdef SP_LATTICE_TEST_TRANSPORT
	const char *test_address = getenv("SP_TEST_LATTICE_ADDRESS");
	const char *test_roots = getenv("SP_TEST_LATTICE_ROOTS");
	if (!test_address || !test_roots)
		return send_error("missing Lattice fixture configuration");
	std::ifstream roots(test_roots);
	tls.pem_root_certs.assign(std::istreambuf_iterator<char>(roots), {});
	if (tls.pem_root_certs.empty())
		return send_error("could not read Lattice fixture CA");
	address = test_address;
#endif

	grpc::ChannelArguments args;
	args.SetMaxReceiveMessageSize(max_message_bytes);
	auto channel = grpc::CreateCustomChannel(address,
		grpc::SslCredentials(tls), args);
	auto stub = em::EntityManagerAPI::NewStub(channel);
	peer_monitor monitor;
	monitor.finished_fd = eventfd(0, EFD_CLOEXEC);
	if (monitor.finished_fd < 0)
		return send_error("could not create Lattice subscriber wakeup");
	pthread_t watcher;
	if (pthread_create(&watcher, nullptr, watch_peer, &monitor)) {
		close(monitor.finished_fd);
		return send_error("could not monitor the Lattice "
			"subscriber socket");
	}
	int status = subscribe(stub.get(), credentials, snapshot,
		all_components, components, max_message_bytes, &monitor);
	while (eventfd_write(monitor.finished_fd, 1) < 0 && errno == EINTR) {
	}
	pthread_join(watcher, nullptr);
	close(monitor.finished_fd);
	return status;
}
