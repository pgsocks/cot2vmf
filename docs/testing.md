# Linux verification

CMake 3.24, a C11 and C++17 toolchain, and Git are required. Install Ruby 3.3
and Bundler plus the locked gems for Cucumber. The acceptance scenarios also
use Python 3, `patch`, and the OpenSSL command line. Tests that use sockets
require access to loopback and IPv4 multicast.

## Local Gateway checkout

Use a local Gateway checkout at the pinned revision.
[Gateway dependency declaration](../cmake/dependencies/gateway/CMakeLists.txt)

Create or extend the ignored `CMakeUserPresets.json` at the repository root
with the following entries.
Replace the sample path with the absolute path to your Gateway checkout.

```json
{
  "version": 5,
  "configurePresets": [
    {
      "name": "local-gateway",
      "hidden": true,
      "cacheVariables": {
        "CPM_TakGateway_SOURCE": "/path/to/pinned/tak-gateway"
      }
    },
    {
      "name": "local-default",
      "inherits": ["local-gateway", "default"],
      "binaryDir": "${sourceDir}/build/local-default"
    },
    {
      "name": "local-acceptance",
      "inherits": ["local-gateway", "acceptance"],
      "binaryDir": "${sourceDir}/build/local-acceptance"
    }
  ],
  "buildPresets": [
    {"name": "local-default", "inherits": "default", "configurePreset": "local-default"},
    {"name": "local-acceptance", "inherits": "acceptance", "configurePreset": "local-acceptance"}
  ],
  "testPresets": [
    {"name": "local-default", "inherits": "default", "configurePreset": "local-default"},
    {"name": "local-acceptance", "inherits": "acceptance", "configurePreset": "local-acceptance"}
  ]
}
```

For another build profile, create a local configure preset that inherits
`local-gateway` and the desired shared preset, give it a separate build
directory, and add matching build and test presets in the same way.

## Run the suites

From the repository root, configure and build the acceptance profile, then
run the infrastructure and product suites separately.

```sh
bundle install
cmake --preset local-acceptance
cmake --build --preset local-acceptance
ctest --preset local-acceptance -L '^infrastructure$'
ctest --preset local-acceptance -L '^(unit|acceptance)$'
```

For build or runner changes, repeat configuration, build, and CTest with
local presets that inherit the other shared profiles. `default` enables the
unit suite, `acceptance-only`
enables Cucumber and runner infrastructure, `no-suites` enables neither
product suite, and `no-tests` disables CTest. An enabled suite without tests
fails. The last two presets have no registered tests.

The Ruby launcher starts the native Cucumber wire server on an ephemeral
loopback port and waits for readiness before starting Cucumber. It treats
empty scenario selections, failed steps, and undefined steps as errors.
The infrastructure suite checks empty unit discovery, launcher failure
propagation, concurrent isolation, and child-process cleanup.

For targeted runs, use CTest's `-L` and `-R` filters or pass a feature selector
to the launcher.

```sh
ctest --preset local-default -L unit -R '^(Events|Compiler)\.'
ruby tests/acceptance/run.rb \
    build/local-acceptance/tests/acceptance/acceptance_steps features/pipeline.feature
```

Set machine-specific compilers, caches, and dependency overrides in the same
ignored file. Offline builds can also point `CPM_vmf_SOURCE` at a checkout
of the pinned VMF revision and use cached FetchContent sources for transitive
packages. `SP_USE_SYSTEM_LIBXML2` requires an installed libxml2 2.14 or later.
`TG_USE_SYSTEM_OPENSSL` uses the installed OpenSSL for Gateway.

The Playwright spec starts its own loopback editor. It authors a flow from
UDP CoT ingress, checks validation, edits a VMF layout, imports and exports
JSON, starts and stops a saved snapshot, and reruns the saved file headlessly.
It decodes both received datagrams and compares their message identity and
field values.

```sh
export STREAM_PIPELINE="$PWD/build/local-acceptance/src/stream-pipeline"
cd tests/browser
npm ci
npx playwright install chromium
npm test
```

Acceptance uses synthetic CoT fixtures, loopback sockets, and a test-only
TLS server with a newly generated certificate. The file and UDP scenarios
decode both VMF variants, with explicit checks for missing optionals,
count-driven repeats, exact bit lengths, and independent events sharing a CoT
UID. The TLS scenarios exercise Gateway XML and Protobuf ingress, loopback
hostname resolution, coalesced events, and XML larger than a UDP datagram.
