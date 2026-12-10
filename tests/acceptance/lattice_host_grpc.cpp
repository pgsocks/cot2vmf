#include "anduril/entitymanager/v1/entity_manager_api.pub.grpc.pb.h"
#include <stream_pipeline/plugin.h>

#include <grpcpp/grpcpp.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

namespace em = anduril::entitymanager::v1;

const sp_value *sp_internal_value_retain(const sp_value *value);

struct host_client {
	std::unique_ptr<em::EntityManagerAPI::Stub> stub;
	std::string authorization;
	std::string sandbox_authorization;
};

extern "C" void *lattice_host_open(void)
{
	const char *address = std::getenv("SP_TEST_LATTICE_ADDRESS");
	const char *root_path = std::getenv("SP_TEST_LATTICE_ROOTS");
	const char *token = std::getenv("ENVIRONMENT_TOKEN");
	const char *sandbox = std::getenv("SANDBOXES_TOKEN");
	if (!address || !root_path || !token || !sandbox)
		return nullptr;
	std::ifstream roots(root_path, std::ios::binary);
	if (!roots)
		return nullptr;
	grpc::SslCredentialsOptions tls;
	tls.pem_root_certs.assign(std::istreambuf_iterator<char>(roots),
		std::istreambuf_iterator<char>());
	if (tls.pem_root_certs.empty())
		return nullptr;
	auto *client = new host_client;
	client->stub = em::EntityManagerAPI::NewStub(grpc::CreateChannel(
		address, grpc::SslCredentials(tls)));
	client->authorization = std::string("Bearer ") + token;
	client->sandbox_authorization = std::string("Bearer ") + sandbox;
	return client;
}

extern "C" bool lattice_host_ping(void *data)
{
	auto *client = static_cast<host_client *>(data);
	if (!client)
		return false;
	grpc::ClientContext context;
	context.AddMetadata("authorization", client->authorization);
	context.AddMetadata("anduril-sandbox-authorization",
		client->sandbox_authorization);
	context.set_deadline(std::chrono::system_clock::now() +
		std::chrono::seconds(2));
	em::GetEntityRequest request;
	request.set_entity_id("host-runtime-test");
	em::GetEntityResponse response;
	grpc::Status status = client->stub->GetEntity(&context, request, &response);
	return status.ok() && response.entity().entity_id() == "host-runtime-test";
}

extern "C" void lattice_host_close(void *data)
{
	delete static_cast<host_client *>(data);
}

extern "C" const sp_value *lattice_host_retain_event(const sp_value *value)
{
	return sp_internal_value_retain(value);
}
