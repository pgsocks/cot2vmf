#include "async_source.h"
#include "entity_event.h"
#include "field_event.h"
#include "plugin_support.h"
#include "protocol.h"

#include <anduril/entitymanager/v1/entity_manager_api.pub.grpc.pb.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/support/time.h>
#include <grpcpp/grpcpp.h>

#include <new>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef SP_LATTICE_TEST_EVENT_ENGINE
#include "lattice_tick_engine.h"
#include "src/core/lib/iomgr/timer_manager.h"
#endif

namespace em = anduril::entitymanager::v1;
namespace ee = grpc_event_engine::experimental;

using entity_reader =
	grpc::ClientAsyncReader<em::StreamEntityComponentsResponse>;

enum async_phase {
	START_PENDING,
	READ_READY,
	READ_PENDING,
	EVENT_READY,
	WALK_READY,
	FINISH_READY,
	FINISH_PENDING,
	RETRY_WAIT,
	STREAM_END
};

struct lattice_async_source {
	grpc::CompletionQueue queue;
	em::EntityManagerAPI::Stub *stub;
	em::StreamEntityComponentsRequest request;
	em::StreamEntityComponentsResponse response;
	grpc::Status finish_status;
	std::string authorization;
	std::string sandbox_authorization;
	alignas(grpc::ClientContext)
		unsigned char context_storage[sizeof(grpc::ClientContext)];
	grpc::ClientContext *rpc;
	entity_reader *reader;
	gpr_timespec retry_at;
	unsigned retry_ms;
	unsigned jitter;
	lattice_field_walk *walk;
	async_phase phase;
	bool snapshot;
	bool received_response;
	bool failed;
	bool cancelled;
	bool pending_abort_error;
	sp_diagnostic abort_error;
};

static_assert(alignof(lattice_async_source) <= alignof(max_align_t));

static pthread_mutex_t sdk_lifetime = PTHREAD_MUTEX_INITIALIZER;
static size_t sdk_sources;

#ifdef SP_LATTICE_TEST_EVENT_ENGINE
static bool manual_legacy_timer;

static void step_fixture_engine()
{
	if (manual_legacy_timer)
		grpc_timer_manager_tick();
	lattice_tick_engine_step();
}
#endif

static void retain_sdk()
{
	pthread_mutex_lock(&sdk_lifetime);
	if (!sdk_sources++) {
#ifdef SP_LATTICE_TEST_EVENT_ENGINE
		manual_legacy_timer =
			getenv("SP_TEST_COOPERATIVE_LEGACY_TIMER") != nullptr;
		grpc_timer_manager_set_start_threaded(!manual_legacy_timer);
		ee::SetDefaultEventEngine(lattice_tick_engine_create());
		grpc_init();
#else
		grpc_init();
		/* Keep the engine alive until it can be shut down on the host
		 * thread. Otherwise the last RPC can release it on a worker.
		 */
		ee::SetDefaultEventEngine(ee::GetDefaultEventEngine());
#endif
	}
	pthread_mutex_unlock(&sdk_lifetime);
}

static void release_sdk()
{
	pthread_mutex_lock(&sdk_lifetime);
	if (!--sdk_sources) {
#ifdef SP_LATTICE_TEST_EVENT_ENGINE
		for (unsigned i = 0; i < 64; ++i)
			step_fixture_engine();
		if (!lattice_tick_engine_report()) {
			fputs("Lattice fixture engine could not drain\n", stderr);
			abort();
		}
#endif
		grpc_shutdown_blocking();
		ee::ShutdownDefaultEventEngine();
	}
	pthread_mutex_unlock(&sdk_lifetime);
}

size_t lattice_async_state_size()
{
	return sizeof(lattice_async_source);
}

static void set_components(em::StreamEntityComponentsRequest *request,
	const char *components)
{
	const char *start = components;
	for (const char *next = components; *start; ++next) {
		if (*next != ',' && *next)
			continue;
		request->add_components_to_include(
			start, static_cast<size_t>(next - start));
		if (!*next)
			break;
		start = next + 1;
	}
}

static void start_attempt(lattice_async_source *source)
{
	auto *rpc = new (source->context_storage) grpc::ClientContext;
	source->rpc = rpc;
	rpc->AddMetadata("authorization", source->authorization);
	rpc->AddMetadata("anduril-sandbox-authorization",
		source->sandbox_authorization);
	if (source->snapshot)
		rpc->set_deadline(gpr_time_add(gpr_now(GPR_CLOCK_REALTIME),
			gpr_time_from_seconds(60, GPR_TIMESPAN)));
	source->received_response = false;
	source->reader = source->stub->PrepareAsyncStreamEntityComponents(
		rpc, source->request, &source->queue).release();
	source->reader->StartCall(source);
	source->phase = START_PENDING;
}

static void finish_attempt(lattice_async_source *source)
{
	delete source->reader;
	source->reader = nullptr;
	source->rpc->~ClientContext();
	source->rpc = nullptr;
	source->finish_status = grpc::Status();
}

static void queue_finish(lattice_async_source *source)
{
	source->reader->Finish(&source->finish_status, source);
	source->phase = FINISH_PENDING;
}

#ifdef SP_LATTICE_TEST_TRANSPORT
static bool load_fixture_roots(grpc::SslCredentialsOptions *tls,
	const char *path)
{
	FILE *file = fopen(path, "rb");
	if (!file)
		return false;
	char roots[64u * 1024u];
	size_t size = fread(roots, 1, sizeof(roots), file);
	bool valid = size && feof(file) && !ferror(file);
	fclose(file);
	if (valid)
		tls->pem_root_certs.assign(roots, size);
	return valid;
}
#endif

sp_status lattice_async_open(bool snapshot, bool all_components,
	const char *components, int max_message_bytes, lattice_async_source **out,
	sp_diagnostic *diag)
{
	*out = nullptr;
	const char *endpoint = getenv("LATTICE_ENDPOINT");
	const char *environment_token = getenv("ENVIRONMENT_TOKEN");
	const char *sandboxes_token = getenv("SANDBOXES_TOKEN");
	const char *configuration_error = lattice_config_error(
		endpoint, environment_token, sandboxes_token);
	if (configuration_error)
		return sp_fail(diag, "%s", configuration_error);
	const char *trace = getenv("GRPC_TRACE");
	if (trace && *trace)
		return sp_fail(diag,
			"disable GRPC_TRACE before opening in-process Lattice");

	char address[253 + sizeof(":443")];
	snprintf(address, sizeof(address), "%s:443", endpoint);
	const char *target = address;
	grpc::SslCredentialsOptions tls;
#ifdef SP_LATTICE_TEST_TRANSPORT
	target = getenv("SP_TEST_LATTICE_ADDRESS");
	const char *roots = getenv("SP_TEST_LATTICE_ROOTS");
	if (!target || !roots)
		return sp_fail(diag, "missing Lattice fixture configuration");
	if (!load_fixture_roots(&tls, roots))
		return sp_fail(diag, "could not read Lattice fixture CA");
#endif
#ifdef SP_LATTICE_TEST_EVENT_ENGINE
	if (strncmp(target, "127.0.0.1:", sizeof("127.0.0.1:") - 1))
		return sp_fail(diag, "EventEngine fixture requires IPv4 loopback");
	std::string numeric_target = std::string("ipv4:") + target;
	target = numeric_target.c_str();
#endif
	void *storage = sp_allocate_class(4, sizeof(lattice_async_source));
	if (!storage)
		return sp_fail(diag, "could not allocate Lattice async state");

	retain_sdk();
	auto *source = new (storage) lattice_async_source{};
	source->authorization.assign("Bearer ").append(environment_token);
	source->sandbox_authorization.assign("Bearer ").append(sandboxes_token);
	source->snapshot = snapshot;
	source->retry_ms = 1000;
	gpr_timespec now = gpr_now(GPR_CLOCK_MONOTONIC);
	source->jitter = static_cast<unsigned>(now.tv_nsec) ^
		static_cast<unsigned>(getpid());
	source->request.set_heartbeat_period_millis(5000);
	source->request.set_preexisting_only(snapshot);
	if (all_components)
		source->request.set_include_all_components(true);
	else
		set_components(&source->request, components);
	grpc::ChannelArguments args;
#ifdef SP_LATTICE_TEST_EVENT_ENGINE
	args.SetSslTargetNameOverride("127.0.0.1");
#endif
	args.SetMaxReceiveMessageSize(max_message_bytes);
	source->stub = em::EntityManagerAPI::NewStub(grpc::CreateCustomChannel(
		target, grpc::SslCredentials(tls), args)).release();
	start_attempt(source);
	*out = source;
	return SP_OK;
}

static sp_status report_failure(grpc::StatusCode status, sp_diagnostic *diag)
{
	switch (status) {
	case grpc::StatusCode::UNAUTHENTICATED:
		return sp_fail(diag, "Lattice stream failed: UNAUTHENTICATED "
			"(check both sandbox tokens)");
	case grpc::StatusCode::PERMISSION_DENIED:
		return sp_fail(
			diag, "Lattice stream failed: PERMISSION_DENIED");
	case grpc::StatusCode::DEADLINE_EXCEEDED:
		return sp_fail(
			diag, "Lattice stream failed: DEADLINE_EXCEEDED");
	case grpc::StatusCode::INVALID_ARGUMENT:
		return sp_fail(diag, "Lattice stream failed: INVALID_ARGUMENT");
	case grpc::StatusCode::RESOURCE_EXHAUSTED:
		return sp_fail(
			diag, "Lattice stream failed: RESOURCE_EXHAUSTED "
			"(check max_message_bytes)");
	case grpc::StatusCode::UNAVAILABLE:
		return sp_fail(diag, "Lattice stream failed: UNAVAILABLE");
	default:
		return sp_fail(diag, "Lattice stream failed (gRPC status %d)",
			static_cast<int>(status));
	}
}

static sp_status finish_poll(lattice_async_source *source, sp_diagnostic *diag)
{
	grpc::StatusCode status = source->finish_status.error_code();
	finish_attempt(source);
	if (source->failed || source->snapshot ||
		(status != grpc::StatusCode::OK &&
			status != grpc::StatusCode::UNAVAILABLE)) {
		source->phase = STREAM_END;
		return source->failed || status == grpc::StatusCode::OK
			? SP_END : report_failure(status, diag);
	}

	constexpr unsigned maximum_ms = 30000;
	if (source->received_response)
		source->retry_ms = 1000;
	unsigned half = source->retry_ms / 2;
	unsigned delay =
		half + rand_r(&source->jitter) % (source->retry_ms - half + 1);
	source->retry_at = gpr_time_add(gpr_now(GPR_CLOCK_MONOTONIC),
		gpr_time_from_millis(delay, GPR_TIMESPAN));
	source->retry_ms = source->retry_ms >= maximum_ms / 2
		? maximum_ms : source->retry_ms * 2;
	source->phase = RETRY_WAIT;
	return SP_IDLE;
}

static sp_status poll_completion(lattice_async_source *source,
	sp_diagnostic *diag)
{
	void *tag = nullptr;
	bool ok;
	/* The deadline only limits waiting. A ready read is decoded by
	 * gRPC on this thread before AsyncNext returns.
	 */
	auto status = source->queue.AsyncNext(&tag, &ok,
		gpr_inf_past(GPR_CLOCK_MONOTONIC));
	if (status == grpc::CompletionQueue::TIMEOUT)
		return SP_IDLE;
	if (status != grpc::CompletionQueue::GOT_EVENT || tag != source) {
		lattice_async_cancel(source);
		return sp_fail(
			diag, "could not poll Lattice stream completion");
	}
	if (source->phase == FINISH_PENDING) {
		if (!ok) {
			finish_attempt(source);
			source->phase = STREAM_END;
			return sp_fail(diag,
				"could not finish Lattice stream");
		}
		return finish_poll(source, diag);
	}
	if (!ok) {
		source->phase = FINISH_READY;
		return SP_IDLE;
	}
	if (source->phase == READ_PENDING) {
		source->received_response = true;
		if (source->response.has_entity_event() &&
			lattice_entity_event_valid(
				source->response.entity_event())) {
			source->phase = EVENT_READY;
			return SP_IDLE;
		}
	}
	source->phase = READ_READY;
	return SP_IDLE;
}

static sp_status publish_event(lattice_async_source *source,
	sp_event_writer *writer, sp_event_permit permit, sp_diagnostic *diag)
{
	if (!source->walk) {
		auto *message = source->response.release_entity_event();
		source->walk = lattice_field_walk_create(message, true, diag);
		if (!source->walk) {
			delete message;
			source->failed = true;
			source->rpc->TryCancel();
			source->phase = FINISH_READY;
			return SP_ERROR;
		}
		source->phase = WALK_READY;
	}
	sp_value *event = nullptr;
	sp_status next = SP_IDLE;
	for (unsigned step = 0; step < 16 && next == SP_IDLE; ++step)
		next = lattice_field_walk_next(source->walk, &event, diag);
	if (next == SP_OK) {
		sp_status status = sp_event_push(writer, permit, &event, 1);
		sp_value_release(event);
		if (status == SP_OK)
			return SP_OK;
		sp_fail(diag, "could not publish Lattice entity event");
	}
	if (next == SP_IDLE)
		return SP_IDLE;
	if (next == SP_END) {
		lattice_field_walk_destroy(source->walk);
		source->walk = nullptr;
		source->reader->Read(&source->response, source);
		source->phase = READ_PENDING;
		return SP_IDLE;
	}
	if (next == SP_ERROR) {
		if (diag)
			source->abort_error = *diag;
		sp_value *abort = nullptr;
		sp_diagnostic abort_diag = {};
		if (lattice_field_walk_abort(source->walk, &abort,
			    &abort_diag) == SP_OK) {
			sp_status pushed = sp_event_push(writer, permit, &abort, 1);
			sp_value_release(abort);
			if (pushed == SP_OK) {
				lattice_field_walk_destroy(source->walk);
				source->walk = nullptr;
				source->pending_abort_error = true;
				return SP_OK;
			}
		}
	}
	source->failed = true;
	source->rpc->TryCancel();
	source->phase = FINISH_READY;
	return SP_ERROR;
}

sp_status lattice_async_poll(lattice_async_source *source,
	sp_event_writer *writer, sp_diagnostic *diag)
{
#ifdef SP_LATTICE_TEST_EVENT_ENGINE
	step_fixture_engine();
#endif
	if (source->cancelled)
		return SP_END;
	if (source->pending_abort_error) {
		source->pending_abort_error = false;
		if (diag)
			*diag = source->abort_error;
		source->failed = true;
		source->rpc->TryCancel();
		source->phase = FINISH_READY;
		return SP_ERROR;
	}
	sp_event_permit permit;
	switch (source->phase) {
	case START_PENDING:
	case FINISH_PENDING:
		return poll_completion(source, diag);
	case READ_READY:
	case READ_PENDING:
	case EVENT_READY:
	case WALK_READY:
		/* Permits expire at the end of a poll. A read in flight or a
		 * staged response uses this source's single response slot.
		 */
		if (!sp_event_try_reserve(writer, &permit))
			return SP_IDLE;
		if (source->phase == READ_READY) {
			source->reader->Read(&source->response, source);
			source->phase = READ_PENDING;
		}
		if (source->phase == READ_PENDING) {
			sp_status status = poll_completion(source, diag);
			if (status != SP_IDLE || source->phase != EVENT_READY)
				return status;
		}
		return publish_event(source, writer, permit, diag);
	case FINISH_READY:
		queue_finish(source);
		return SP_IDLE;
	case RETRY_WAIT:
		if (gpr_time_cmp(gpr_now(GPR_CLOCK_MONOTONIC),
			    source->retry_at) >= 0)
			start_attempt(source);
		return SP_IDLE;
	case STREAM_END:
		return SP_END;
	}
	return sp_fail(diag, "unknown Lattice stream state");
}

void lattice_async_cancel(lattice_async_source *source)
{
	if (!source || source->cancelled)
		return;
	source->cancelled = true;
	if (source->rpc)
		source->rpc->TryCancel();
}

static bool drain_completion(grpc::CompletionQueue *queue, void **tag,
	bool *ok)
{
#ifdef SP_LATTICE_TEST_EVENT_ENGINE
	/* A blocking Next would prevent the fixture engine from completing
	 * the cancellation. Fail the fixture if pumping cannot finish it.
	 */
	gpr_timespec deadline = gpr_time_add(gpr_now(GPR_CLOCK_MONOTONIC),
		gpr_time_from_seconds(5, GPR_TIMESPAN));
	while (gpr_time_cmp(gpr_now(GPR_CLOCK_MONOTONIC), deadline) < 0) {
		step_fixture_engine();
		auto status = queue->AsyncNext(tag, ok,
			gpr_inf_past(GPR_CLOCK_MONOTONIC));
		if (status != grpc::CompletionQueue::TIMEOUT)
			return status == grpc::CompletionQueue::GOT_EVENT;
		usleep(1000);
	}
	fputs("Lattice fixture timed out draining completions\n", stderr);
	abort();
#else
	return queue->Next(tag, ok);
#endif
}

void lattice_async_destroy(lattice_async_source *source)
{
	if (!source)
		return;
	lattice_field_walk_destroy(source->walk);
	source->walk = nullptr;
	lattice_async_cancel(source);
	void *tag;
	bool ok;
	if (source->rpc) {
		/* Wait for the operation that still owns the response or
		 * status before asking for status or freeing the context.
		 */
		bool pending = source->phase == START_PENDING ||
			source->phase == READ_PENDING ||
			source->phase == FINISH_PENDING;
		bool drained = !pending ||
			drain_completion(&source->queue, &tag, &ok);
		if (drained && source->phase != FINISH_PENDING) {
			queue_finish(source);
			drain_completion(&source->queue, &tag, &ok);
		}
		finish_attempt(source);
	}
	delete source->stub;
	source->queue.Shutdown();
	while (drain_completion(&source->queue, &tag, &ok)) {
	}
	source->~lattice_async_source();
	release_sdk();
	sp_deallocate(source);
}
