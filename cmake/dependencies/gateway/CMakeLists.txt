# Gateway supplies the sole CoT pin.
CPMAddPackage(NAME TakGateway GITHUB_REPOSITORY pgsocks/tak-gateway
	GIT_TAG e4d68a9a7aac35d418dfc3b43b3e75ac461b02ef
	EXCLUDE_FROM_ALL YES OPTIONS "BUILD_TESTING OFF" "TG_BUILD_TOOLS OFF")
