# Gateway supplies the sole CoT pin and the shared yyjson / CivetWeb targets.
CPMAddPackage(NAME TakGateway GITHUB_REPOSITORY pgsocks/tak-gateway
	GIT_TAG 534e225587a3e91289303160e2c209bd68da03b3
	EXCLUDE_FROM_ALL YES OPTIONS "BUILD_TESTING OFF")
