#include <gtest/gtest.h>
#include <cucumber-cpp/autodetect.hpp>

#include <errno.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

THEN("^the \"([a-z-]+)\" pipeline check succeeds$")
{
	REGEX_PARAM(std::string, scenario);
	pid_t child = fork();
	ASSERT_GE(child, 0);
	if (!child) {
		execl(PYTHON, PYTHON, PROBE, scenario.c_str(), RUNNER,
			JSON_MODULE, COT_ENCODE, RUNTIME_CONSUMER,
			LATTICE_EVENTS_MODULE, LATTICE_SERVER,
			LATTICE_LIFECYCLE,
			static_cast<const char *>(nullptr));
		_exit(127);
	}
	int result;
	pid_t waited;
	do {
		waited = waitpid(child, &result, 0);
	} while (waited < 0 && errno == EINTR);
	ASSERT_EQ(child, waited);
	ASSERT_TRUE(WIFEXITED(result));
	EXPECT_EQ(0, WEXITSTATUS(result));
}
