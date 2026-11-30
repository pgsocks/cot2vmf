# Linux verification

CMake 3.24, a C11 and C++17 toolchain, and Git are required. Install Ruby 3.3
and Bundler plus the locked gems for Cucumber. The acceptance scenarios also
use Python 3, `patch`, and the OpenSSL command line. Tests that use sockets
require access to loopback and IPv4 multicast.

```sh
bundle install
cmake --preset acceptance
cmake --build --preset acceptance
ctest --preset acceptance -L '^infrastructure$'
ctest --preset acceptance -L '^(unit|acceptance)$'
```

For build or runner changes repeat configuration, build, and CTest with the
other shared presets. `default` enables the unit suite, `acceptance-only`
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
ctest --preset default -L unit -R '^(Events|Compiler)\.'
ruby tests/acceptance/run.rb \
    build/acceptance/tests/acceptance/acceptance_steps features/pipeline.feature
```

Use the ignored `CMakeUserPresets.json` for machine-specific compilers, caches,
or dependency overrides. Inherit a shared preset, give your override a
separate binary directory, and define matching build and test presets. Offline
builds can point `CPM_TakGateway_SOURCE` and `CPM_vmf_SOURCE` at checkouts of the
pinned revisions and use cached FetchContent sources for transitive packages.
`SP_USE_SYSTEM_LIBXML2` accepts an installed libxml2 2.12 or later.
`TG_USE_SYSTEM_OPENSSL` selects the Gateway's installed OpenSSL option.

The Playwright spec starts its own loopback editor. It authors a flow from
UDP CoT ingress, checks validation, edits a VMF layout, imports and exports
JSON, starts and stops a saved snapshot, and reruns the saved file headlessly.
It decodes both received datagrams and compares their message identity and
field values.

```sh
export STREAM_PIPELINE="$PWD/build/acceptance/src/stream-pipeline"
cd tests/browser
npm ci
npx playwright install chromium
npm test
```

Acceptance uses synthetic CoT fixtures, loopback sockets, and a test-only
TLS server with a newly generated certificate. The file and UDP scenarios
decode both VMF variants, with explicit checks for missing optionals,
count-driven repeats, exact bit lengths, and independent events sharing a CoT
UID. The TLS scenarios exercise Gateway XML and Protobuf ingress.
