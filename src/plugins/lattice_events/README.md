# Lattice entity stream plug-in

This plug-in adds the `lattice.entity.stream` source action to Stream
Pipeline. It subscribes to the Lattice Entity Manager API over TLS and emits
one `json` value for each valid entity event. The event is the protobuf
`EntityEvent` converted to protobuf JSON, for example:

```json
{
  "eventType": "EVENT_TYPE_UPDATE",
  "time": "2025-01-01T00:00:00.250Z",
  "entity": {
    "entityId": "entity-123",
    "aliases": {"name": "Example"}
  }
}
```

The plug-in is a shared module paired with the `stream-lattice-subscriber`
helper. The module keeps source polling nonblocking; the helper owns the gRPC
subscription and passes framed JSON events back to the module. Keep the `.so`
and helper in the same directory. The module finds the helper relative to its
own path.

## Quick start

### 1. Build the plug-in

From the repository root, configure and build a headless project profile. Use
the local preset described in [`docs/testing.md`](../../../docs/testing.md) if
your checkout needs a local Gateway dependency.

```sh
cmake --preset headless
cmake --build --preset headless
```

The build produces both files below in `build/headless/src/`:

```text
stream_lattice_events.so
stream-lattice-subscriber
```

Use the matching build directory when substituting a local preset. Do not
copy the shared module without its companion subscriber.

### 2. Obtain and configure credentials

These credentials are issued by Lattice/Anduril or by your organization's
Lattice administrator; they cannot be created by this repository or plug-in.
This repository has no sandbox-provisioning or token-issuance command, and
this quick start does not assume that the sandbox page has a token-creation
menu. Ask the administrator who manages your Lattice environment for the
sandbox hostname, the environment's Lattice Auth Token, and the sandbox
authorization token. If you do not have access to a Lattice developer or
sandbox portal, you will need that access or an administrator-provided
credential before this source can connect.

The subscriber reads these variables from its inherited environment:

- `LATTICE_ENDPOINT`: the sandbox hostname only; no `https://` scheme or
  port. The plug-in connects to port 443.
- `ENVIRONMENT_TOKEN`: the raw Lattice Auth Token. Do not prepend `Bearer `.
- `SANDBOXES_TOKEN`: the raw sandbox authorization token. Do not prepend
  `Bearer `.

For example, put the values in a local `.env` file (never commit it):

```dotenv
LATTICE_ENDPOINT="sandbox.example.com"
ENVIRONMENT_TOKEN="<raw-lattice-auth-token>"
SANDBOXES_TOKEN="<raw-sandboxes-token>"
```

Then export them before validating or running a flow:

```sh
set -a
source .env
set +a
```

You can also export the variables directly instead of using `.env`. Replace
the example hostname and token values with credentials for the target
sandbox. Keep these values out of source control and logs. Configuration is
checked when the source opens, and diagnostics do not print token values.

### 3. Check that the action is registered

The CLI loads shared modules before the command. The path below must point to
the `.so` beside `stream-lattice-subscriber`.

```sh
build/headless/src/stream-pipeline \
    --module build/headless/src/stream_lattice_events.so catalog
```

The catalog should contain an action named `lattice.entity.stream` with an
`event` output of type `json`. Its optional settings are `snapshot`, a JSON
array named `components`, and the boolean `include_all_components`.

### 4. Create and run a flow

This minimal flow subscribes to a finite snapshot, serializes each event, and
writes it to `lattice-event.json`:

```json
{
  "format": "stream-pipeline/1",
  "nodes": [
    {
      "id": "lattice",
      "action": "lattice.entity.stream",
      "settings": {"snapshot": true}
    },
    {
      "id": "serialize",
      "action": "json.serialize",
      "inputs": {
        "value": {"node": "lattice", "output": "event"}
      }
    },
    {
      "id": "bytes",
      "action": "core.cast",
      "settings": {"type": "octets"},
      "inputs": {
        "value": {"node": "serialize", "output": "text"}
      }
    },
    {
      "id": "save",
      "action": "file.write",
      "settings": {"path": "lattice-event.json"},
      "inputs": {
        "data": {"node": "bytes", "output": "value"}
      }
    }
  ]
}
```

Save it as `lattice.flow.json`, then validate and run it from the repository
root:

```sh
build/headless/src/stream-pipeline \
    --module build/headless/src/stream_lattice_events.so \
    validate lattice.flow.json
build/headless/src/stream-pipeline \
    --module build/headless/src/stream_lattice_events.so \
    run lattice.flow.json
```

A snapshot requests pre-existing entities, uses a bounded API deadline, and
ends after the server completes the stream. An empty snapshot is valid and
produces no downstream event. The `snapshot` setting must be a JSON
boolean; omit it, or set it to `false`, for a live stream:

```json
{"id": "lattice", "action": "lattice.entity.stream",
 "settings": {"snapshot": false}}
```

By default, the subscriber requests only `aliases`. Request additional
lower-snake-case Lattice components with `components`; for example, this
requests map-friendly entity data:

```json
{
  "id": "lattice",
  "action": "lattice.entity.stream",
  "settings": {
    "components": ["aliases", "location", "geo_shape", "geo_details"]
  }
}
```

Set `include_all_components` to `true` to request every component. Do not set
it together with `components`; the Lattice API rejects both options together.
Requesting only the components a flow uses keeps events smaller and avoids
exposing unrelated entity data.

A live stream stays open until it is stopped. The subscriber reconnects after
temporary `UNAVAILABLE` disconnects, with exponential backoff capped at 30
seconds, and the runner reaps it when the flow stops. Use `Ctrl-C` or bound a
run with the CLI's `--events COUNT` option.

## Runtime behavior

- The requested Entity Manager components are included in each event;
  `aliases` is the default. Heartbeats and incomplete or unknown entity events
  are not emitted.
- Each emitted value has type `json`; connect `event` to JSON actions such as
  `json.select` or `json.serialize`.
- Snapshot streams finish normally. Live streams retry `UNAVAILABLE`; other
  gRPC failures become a source error.
- The endpoint is validated as a hostname and is always contacted with TLS on
  port 443.
- Event and diagnostic payloads are bounded by the Stream Pipeline value
  limits. An event larger than the limit fails the source.

The plug-in is Linux-only, like Stream Pipeline. It is intended for a trusted
runner: the helper inherits the runner environment and uses the configured
network credentials to access the sandbox.

## Testing

The unit suite covers settings validation, frame parsing, size limits, and
subscriber cleanup. The acceptance suite uses a local TLS fixture rather than
real Lattice credentials and exercises snapshots, live reconnects, and
credential-safe error reporting:

```sh
cmake --preset acceptance
cmake --build --preset acceptance
ctest --preset acceptance -L acceptance
```

See [`docs/testing.md`](../../../docs/testing.md) for dependency setup and the
full project test matrix.
