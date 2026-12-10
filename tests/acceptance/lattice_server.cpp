#include "anduril/entitymanager/v1/entity_manager_api.pub.grpc.pb.h"
#include "lattice_benchmark.h"

#include <grpcpp/grpcpp.h>
#include <google/protobuf/unknown_field_set.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace em = anduril::entitymanager::v1;
using namespace std::chrono_literals;

static bool has_token(const grpc::ServerContext &context,
	const char *header, const char *value)
{
	auto matches = context.client_metadata().equal_range(header);
	if (matches.first == matches.second || matches.first->second != value)
		return false;
	return ++matches.first == matches.second;
}

static bool send_heartbeat(
	grpc::ServerWriter<em::StreamEntityComponentsResponse> &writer)
{
	em::StreamEntityComponentsResponse response;
	response.mutable_heartbeat();
	return writer.Write(response);
}

static em::StreamEntityComponentsResponse make_event(
	em::EventType type, const char *alias, bool position = false)
{
	em::StreamEntityComponentsResponse response;
	auto *event = response.mutable_entity_event();
	event->set_event_type(type);
	event->mutable_time()->set_seconds(1735689600);
	event->mutable_time()->set_nanos(250000000);
	auto *entity = event->mutable_entity();
	entity->set_entity_id("sim-demo-1");
	if (alias)
		entity->mutable_aliases()->set_name(alias);
	if (position) {
		entity->set_description("Additional component");
		auto *point = entity->mutable_location()->mutable_position();
		point->set_latitude_degrees(0);
		point->set_longitude_degrees(0);
		point->mutable_altitude_hae_meters()->set_value(0);
		auto *line = entity->mutable_geo_shape()->mutable_line();
		line->add_positions()->set_latitude_degrees(12.5);
		line->add_positions()->set_latitude_degrees(24.5);
	}
	return response;
}

static bool send_event(
	grpc::ServerWriter<em::StreamEntityComponentsResponse> &writer,
	em::EventType type, const char *alias, bool position = false)
{
	return writer.Write(make_event(type, alias, position));
}

static void set_position(em::Position *point, size_t index)
{
	point->set_latitude_degrees(35.0 + index * 0.0001);
	point->set_longitude_degrees(-100.0 + index * 0.0001);
	point->mutable_altitude_hae_meters()->set_value(200.0);
}

class fixture_service final : public em::EntityManagerAPI::Service {
public:
	fixture_service(const char *mode, const char *directory)
		: mode_(mode), directory_(directory)
	{
	}

	grpc::Status GetEntity(grpc::ServerContext *context,
		const em::GetEntityRequest *request,
		em::GetEntityResponse *response) override
	{
		if (!has_token(*context, "authorization",
				"Bearer fixture-environment-token") ||
			!has_token(*context, "anduril-sandbox-authorization",
				"Bearer fixture-sandbox-token"))
			return {grpc::StatusCode::UNAUTHENTICATED,
				"invalid fixture credentials"};
		response->mutable_entity()->set_entity_id(request->entity_id());
		return grpc::Status::OK;
	}

	grpc::Status StreamEntityComponents(grpc::ServerContext *context,
		const em::StreamEntityComponentsRequest *request,
		grpc::ServerWriter<em::StreamEntityComponentsResponse> *writer)
		override
	{
		const lattice_benchmark_case *benchmark =
			lattice_benchmark_find(mode_.c_str());
		const bool oversize = mode_ == "oversize";
		const bool power = mode_ == "power";
		const bool snapshot = mode_ == "snapshot" || mode_ == "empty" ||
		                      mode_ == "components" ||
		                      mode_ == "unknown" || oversize || power ||
		                      (benchmark && benchmark->snapshot);
		const auto remaining = context->deadline() -
			std::chrono::system_clock::now();
		const bool custom_components = mode_ == "components";
		const size_t positions = benchmark ? benchmark->positions : 0;
		const bool want_location = custom_components || positions;
		const bool want_shape = custom_components || positions > 1;
		const bool expected_components =
			request->components_to_include_size() ==
				1 + want_location + want_shape + power &&
			request->components_to_include(0) == "aliases" &&
			(!power || request->components_to_include(1) ==
				"power_state") &&
			(!want_location ||
				request->components_to_include(1) == "location") &&
			(!want_shape ||
				request->components_to_include(2) == "geo_shape");
		if (request->preexisting_only() != snapshot ||
			!expected_components || request->include_all_components() ||
			request->has_filter() ||
			request->heartbeat_period_millis() != 5000 ||
			(snapshot ? remaining < 30s || remaining > 65s :
				remaining < 24h))
			return {grpc::StatusCode::INVALID_ARGUMENT,
				"unexpected stream request"};

		if (!has_token(*context, "anduril-sandbox-authorization",
			"Bearer fixture-sandbox-token"))
			return {grpc::StatusCode::PERMISSION_DENIED,
				"missing or incorrect sandbox metadata"};
		if (mode_ == "auth" && has_token(*context, "authorization",
						"Bearer fixture-expired-token"))
			return {grpc::StatusCode::UNAUTHENTICATED,
				"rejected fixture-expired-token"};
		if (!has_token(*context, "authorization",
			"Bearer fixture-environment-token"))
			return {grpc::StatusCode::PERMISSION_DENIED,
				"missing or incorrect environment metadata"};

		if (mode_ == "auth")
			return {grpc::StatusCode::INTERNAL,
				"accepted expired token"};
		if (!send_heartbeat(*writer))
			return grpc::Status::CANCELLED;
		if (benchmark)
			return run_benchmark(*benchmark, context, *writer);
		if (mode_ == "empty")
			return grpc::Status::OK;
		if (mode_ == "unknown") {
			auto response = make_event(em::EVENT_TYPE_PREEXISTING,
				"Training fixture");
			auto *entity = response.mutable_entity_event()
			                       ->mutable_entity();
			entity->GetReflection()
			        ->MutableUnknownFields(entity)
			        ->AddVarint(999, 1);
			return writer->Write(response) ? grpc::Status::OK :
				grpc::Status::CANCELLED;
		}
		if (oversize) {
			const std::string alias(SP_VALUE_MAX_BYTES + 1u, 'A');
			std::ofstream(directory_ / "oversize").put('\n');
			writer->WriteLast(make_event(em::EVENT_TYPE_PREEXISTING,
				alias.c_str()), grpc::WriteOptions());
			return grpc::Status::OK;
		}
		if (snapshot) {
			auto response = make_event(em::EVENT_TYPE_PREEXISTING,
				"Training fixture", custom_components);
			if (power) {
				auto *event = response.mutable_entity_event();
				auto *entity = event->mutable_entity();
				auto *component = entity->mutable_power_state();
				auto *states =
					component->mutable_source_id_to_state();
				(*states)["primary"].add_messages("");
				(*states)["primary"].add_messages("charging");
				(*states)["reserve"].set_power_status(
					em::POWER_STATUS_UNKNOWN);
			}
			writer->WriteLast(response, grpc::WriteOptions());
			std::ofstream(directory_ / "snapshot-size")
				<< response.ByteSizeLong();
			return grpc::Status::OK;
		}

		return live(context, writer);
	}

private:
	grpc::Status run_benchmark(const lattice_benchmark_case &workload,
		grpc::ServerContext *context,
		grpc::ServerWriter<em::StreamEntityComponentsResponse> &writer)
	{
		const unsigned attempt = ++attempts_;
		const bool reconnect = mode_ == "reconnect";
		const bool lifecycle = mode_ == "lifecycle";
		const unsigned limit = lifecycle ? 8u : reconnect ? 2u : 1u;
		if (attempt > limit)
			return {grpc::StatusCode::INTERNAL,
				"unexpected benchmark retry"};
		const std::string suffix = lifecycle
			? "-" + std::to_string(attempt) : "";
		std::ofstream(directory_ / ("ready" + suffix))
			<< attempt << '\n';
		if (lifecycle && attempt == 8) {
			auto response = make_event(em::EVENT_TYPE_UPDATE,
				"fixture");
			if (!writer.Write(response))
				return grpc::Status::CANCELLED;
			auto *aliases = response.mutable_entity_event()
				->mutable_entity()->mutable_aliases();
			for (int i = 0; i < 2048; ++i)
				aliases->add_alternate_ids()->set_id(
					std::to_string(i));
			if (!writer.Write(response))
				return grpc::Status::CANCELLED;
		}
		const size_t group = workload.messages / (reconnect ? 2u : 1u);
		const size_t offset = group * (attempt - 1);
		em::StreamEntityComponentsResponse response;
		auto *event = response.mutable_entity_event();
		event->set_event_type(workload.snapshot
				? em::EVENT_TYPE_PREEXISTING
				: em::EVENT_TYPE_UPDATE);
		event->mutable_time()->set_seconds(1735689600);
		event->mutable_time()->set_nanos(250000000);
		auto *entity = event->mutable_entity();
		if (workload.alias_bytes) {
			std::string alias = "Training fixture";
			alias.resize(workload.alias_bytes, 'A');
			entity->mutable_aliases()->set_name(alias);
		}
		if (workload.positions > 1) {
			auto *line = entity->mutable_geo_shape()->mutable_line();
			for (size_t i = 0; i < workload.positions; ++i)
				set_position(line->add_positions(), i);
		}
		const auto start = std::chrono::steady_clock::now() + 10ms;
		const auto period = workload.positions > 1 ? 8ms : 2ms;
		for (size_t i = 0; i < group; ++i) {
			entity->set_entity_id(
				"bench-" + std::to_string(offset + i));
			if (workload.positions) {
				set_position(entity->mutable_location()
						     ->mutable_position(), i);
				if (!i)
					std::ofstream(directory_ / "response-size")
						<< response.ByteSizeLong() << '\n';
				std::this_thread::sleep_until(start + i * period);
			}
			if (!writer.Write(response))
				return grpc::Status::CANCELLED;
		}
		if (workload.snapshot) {
			std::ofstream(directory_ / "sent") << workload.messages;
			return grpc::Status::OK;
		}
		if (reconnect && attempt == 1)
			return {grpc::StatusCode::UNAVAILABLE,
				"benchmark reconnect"};
		while (!context->IsCancelled())
			std::this_thread::sleep_for(5ms);
		std::ofstream(directory_ / ("cancelled" + suffix)).put('\n');
		return grpc::Status::CANCELLED;
	}

	grpc::Status live(grpc::ServerContext *context,
		grpc::ServerWriter<em::StreamEntityComponentsResponse> *writer)
	{
		const auto attempt = ++attempts_;
		if (attempt == 1) {
			std::ofstream(directory_ / "quiet").put('\n');
			while (!context->IsCancelled() &&
				!std::filesystem::exists(directory_ / "resume"))
				std::this_thread::sleep_for(10ms);
			if (!send_event(*writer, em::EVENT_TYPE_PREEXISTING,
				"Training fixture"))
				return grpc::Status::CANCELLED;
			return {grpc::StatusCode::UNAVAILABLE,
				"temporary fixture disconnect"};
		}
		if (attempt == 2)
			return send_event(*writer, em::EVENT_TYPE_PREEXISTING,
				"Training fixture") ? grpc::Status::OK :
				grpc::Status::CANCELLED;
		if (attempt != 3)
			return {grpc::StatusCode::INTERNAL, "unexpected retry"};
		if (!writer->Write(em::StreamEntityComponentsResponse()) ||
			!send_event(*writer, em::EVENT_TYPE_UPDATE,
				"Updated fixture") ||
			!send_event(*writer, em::EVENT_TYPE_DELETED, nullptr))
			return grpc::Status::CANCELLED;
		while (!context->IsCancelled())
			std::this_thread::sleep_for(10ms);
		std::ofstream(directory_ / "cancelled").put('\n');
		return grpc::Status::CANCELLED;
	}

	std::string mode_;
	std::filesystem::path directory_;
	std::atomic<unsigned> attempts_{0};
};

static std::string read_pem(const char *path)
{
	std::ifstream input(path);
	return {std::istreambuf_iterator<char>(input), {}};
}

int main(int argc, char **argv)
{
	if (argc != 5)
		return 2;
	fixture_service service(argv[1], argv[2]);
	grpc::SslServerCredentialsOptions tls;
	tls.pem_key_cert_pairs.emplace_back(grpc::SslServerCredentialsOptions::
		PemKeyCertPair{read_pem(argv[3]), read_pem(argv[4])});
	grpc::ServerBuilder builder;
	int port = 0;
	builder.AddListeningPort("127.0.0.1:0", grpc::SslServerCredentials(tls),
		&port);
	builder.RegisterService(&service);
	auto server = builder.BuildAndStart();
	if (!server || !port)
		return 1;
	std::ofstream(std::filesystem::path(argv[2]) / "port") << port << '\n';
	server->Wait();
	return 0;
}
