# Stream Pipeline

Stream Pipeline is a Linux proof of concept for authoring and running one typed,
event-driven flow. The loopback editor and command line use the same graph
validator and native action catalog. This branch starts at
[`cc9c8e1` of the native template][template].

## Build and run

Use CMake 3.24 or later, C11 and C++17 compilers, Git, Make, and Perl. CPM
builds the pinned native dependencies. The opt-in acceptance suite also
uses Ruby, Bundler, Python 3, `patch`, and the OpenSSL command line.

This branch pins a Gateway revision that is currently available only in a
local checkout. Set up the local presets before configuring. [Local Gateway presets](docs/testing.md#local-gateway-checkout)

From the Stream Pipeline repository root, run the build and unit tests, then
start the editor or run the synthetic flow.

```sh
cmake --preset local-default
cmake --build --preset local-default
ctest --preset local-default
build/local-default/src/stream-pipeline catalog
build/local-default/src/stream-pipeline validate examples/synthetic.flow.json
build/local-default/src/stream-pipeline run examples/synthetic.flow.json
build/local-default/src/stream-pipeline serve build/saved-flow.json --port 8061
```

Open `http://127.0.0.1:8061/`. Add actions from the palette, configure their
settings, and choose compatible outputs or literals for each input. Create a
VMF Layout card to set the identity and order fields, optional elements,
groups, and repeats. Import or export flow JSON from the toolbar. Save validates
the draft and writes the file supplied to `serve`. Start loads that saved file
as a snapshot. Recent outcomes display event IDs, card IDs, and diagnostics.
The editor is intended for a trusted operator on the local machine. Flows can
access files and network endpoints using the runner's permissions. Shared
modules execute native code in the runner process.

The synthetic file flow sends C and D UDP datagrams to loopback ports 42021
and 42022. Its K-series identity and values are test data. Run it from the
repository root so the relative fixture path resolves. File sources stop
after one record. Use `--events COUNT` to bound a headless network run or
Ctrl+C to stop it.

The static JSON module is enabled by default. To use the same cards from
the shared module, supply the module explicitly at process startup.

```sh
build/local-default/src/stream-pipeline --no-static-json \
    --module ./build/local-default/src/stream_json.so catalog
```

## Build profiles

Use local presets that inherit the shared `full`, `headless`, or
`library-only` profile and use the same Gateway override. All three install
the runtime and plug-in SDK. Headless adds the CLI, and full adds the loopback
editor to the CLI. To consume an installed SDK, use
`find_package(StreamPipeline CONFIG REQUIRED)` and link
`StreamPipeline::runtime`.

See the [flow format and plug-in API](docs/api.md),
[design rationale](docs/design.md), and [verification guide](docs/testing.md).

[template]: https://github.com/pgsocks/native-repo-template/commit/cc9c8e19501c91d392949cf2ae2207f8391c32b7
