#include "anduril/entitymanager/v1/entity_manager_api.pub.grpc.pb.h"

#include <grpcpp/grpcpp.h>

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

static bool send_event(
	grpc::ServerWriter<em::StreamEntityComponentsResponse> &writer,
	em::EventType type, const char *alias)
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
	return writer.Write(response);
}

class fixture_service final : public em::EntityManagerAPI::Service {
public:
	fixture_service(const char *mode, const char *directory)
		: mode_(mode), directory_(directory)
	{
	}

	grpc::Status StreamEntityComponents(grpc::ServerContext *context,
		const em::StreamEntityComponentsRequest *request,
		grpc::ServerWriter<em::StreamEntityComponentsResponse> *writer)
		override
	{
		const bool snapshot = mode_ == "snapshot" || mode_ == "empty" ||
			mode_ == "components";
		const auto remaining = context->deadline() -
			std::chrono::system_clock::now();
		const bool custom_components = mode_ == "components";
		const bool expected_components =
			request->components_to_include_size() ==
				(custom_components ? 3 : 1) &&
			request->components_to_include(0) == "aliases" &&
			(custom_components ?
				request->components_to_include(1) == "location" &&
				request->components_to_include(2) == "geo_shape" : true);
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
		if (mode_ == "empty")
			return grpc::Status::OK;
		if (mode_ == "snapshot")
			return send_event(*writer, em::EVENT_TYPE_PREEXISTING,
				"Training fixture") ? grpc::Status::OK :
				grpc::Status::CANCELLED;

		return live(context, writer);
	}

private:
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
