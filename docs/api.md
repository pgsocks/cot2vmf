# Flow format and plug-in API

A `stream-pipeline/1` document contains a `format` string and a `nodes` array.
Every node has a unique `id` and a registered `action`. Its optional
`settings` and `inputs` objects use the names in the action catalog. Bind an
input with either a typed literal or an output reference. The current
`stream-pipeline/3` format supports named records and pipelines, exact list
types, and a bounded event queue. See the [flow format](design.md#flow-format).

```json
{
  "format": "stream-pipeline/1",
  "nodes": [
    {
      "id": "read",
      "action": "file.read",
      "settings": {"path": "examples/synthetic.xml", "max_bytes": 4096}
    },
    {
      "id": "cot",
      "action": "tak.datagram",
      "inputs": {"data": {"node": "read", "output": "data"}}
    },
    {
      "id": "message",
      "action": "core.constant",
      "settings": {"type": "text"},
      "inputs": {"value": {"type": "text", "value": "synthetic"}}
    }
  ]
}
```

Primitive types are `bool`, `i64`, `u64`, `f64`, `text`, `octets`, and
`bits`. Octets are a hexadecimal string. Bits have a shape such as
`{"hex":"15","count":5}`. The first bit occupies the low bit of the first
octet. Unused high bits must be zero. A suffix such as `[3]` forms an exact
list. A `u64[3]` literal contains three unsigned integers, and a `u64[2][3]`
literal contains three lists of two unsigned integers. A list with the wrong
length cannot connect to an exact input. `[]` belongs to legacy formats.

Set `max_bytes` on `file.read` to the largest file it may publish. The
pipeline uses this bound when reserving storage and reports an error when
input exceeds the configured limit.
Additional types carry JSON, XML, ordered join tuples, and VMF card values.
An `any` input accepts any one concrete type. A card whose ports use `$type`
takes the concrete type from its `type` setting. Indexed inputs use
`item.0`, `item.1`, and so on, in contiguous ascending order.

External sources push events. Entry-graph producer cards can also push
child events. Each child has its own event ID and activates its downstream
cards. Those cards can use literals, startup values, and values in the same
event. A producer can include needed context among its outputs. Connections
can reference nodes in any document order. The runner rejects invalid names,
missing required bindings, incompatible types, and dependency cycles before
opening I/O. Settings and
startup values are available at validation. A missing runtime value resolves
as absence. The condition action only emits its selected output. Ordered
fallback chooses the first available input. Join preserves positions, with
absent inputs represented by null entries and present inputs by typed values.
A failed input prevents an ordinary dependent action from running. Other
branches can finish. A `run` reports failure at completion if an event
had an unhandled failure.

Use `catalog` to see the exact settings, ports, and flags for every action.
UDP cards use numeric IPv4 addresses and a port from 1 to 65535. Multicast
receive takes an IPv4 multicast group and port. Set the optional `interface`
to a local IPv4 address or a Linux interface name such as `eth0`. Omit the
setting or leave it blank for automatic selection. File sources emit a
single file's bytes. File sinks atomically replace their target for each
received value. Gateway TLS ingress takes the server address, port, client
UID, protocol, and a CA path. Optional settings include the server identity
and paired client certificate and key paths.

JSON selection uses RFC 6901 pointers. XML selection uses a configured XPath
expression and optional prefix-to-namespace map. An XPath empty node set or
missing JSON Pointer target produces absence.

**JSON Array Items** (`json.array-items`) accepts a JSON array from **Parse
JSON**, **Select JSON**, or any `json` output. It pushes each item on `value`
and its zero-based position on `index` in the same child event. An empty
array produces zero child events. A non-array produces an error. A nested
array remains a JSON value and can feed another **JSON Array Items** card.
For `[10, null, {"sample": 20}]`, a downstream JSON serializer receives
three events in that order. `null` is a JSON value.

## Lattice cards

**Stream Lattice Entities** publishes bounded `lattice.field_event` values
for the fields of each entity change. Set `snapshot` to read a finite stream
of existing entities. The source subscribes to `aliases` by default. Set
`components` to choose specific components or use `include_all_components`.
Set `max_message_bytes` to bound each received Protobuf response and event.

| Card | Output |
| --- | --- |
| **Lattice Field Path** | Events matching a configured Protobuf field path |
| **Lattice Field Event** | Event identifiers, field metadata, and the typed value or byte part |

Connect the source's `event` output to a path card, then connect that card
to the field event card. Related events carry message and parent IDs. Large
strings and bytes are emitted as parts with offsets and a total length.
The complete immutable Protobuf message is shared by related events. An
unknown Protobuf field produces an abort event and a diagnostic.
For floating-point fields, `real_bits` contains the original IEEE-754 bits.
The `real` output is present for finite values.

## VMF cards

VMF encoders require `max_encoded_bytes`, `max_json_bytes`, and
`max_working_bytes`. Decode cards require `max_working_bytes`, and cards
that produce JSON reports also require `max_json_bytes`. These settings
bound the encoded output, JSON output, and SDK working memory respectively.
Payload assembly and rebinding require `max_working_bytes`. Field batches
require `max_items` to bound the number of assignments they produce.

Set the VMF Layout card's `message_number` and `message_standard`, optional
`subtype`, and an ordered `elements` array. A field uses a `key`, a wire
`type` (unsigned by default), and `number_of_bits`. A field's type and width
are interpreted by the VMF schema compiler. Groups use nested arrays. For
example, these are layout settings for a synthetic test message.

```json
{
  "message_number": "K01.1",
  "message_standard": "MIL-STD-6017B",
  "elements": [
    {"key":"count","number_of_bits":3},
    {"key":"samples","repeat":{"count_from":"count","maximum":4,
      "body":{"key":"sample","number_of_bits":8}}},
    {"optional":[{"key":"label","type":"text","text_encoding":"ascii_8",
      "number_of_bits":24}]},
    {"repeat":{"count":2,"body":{"key":"flags","type":"bits",
      "number_of_bits":5}}}
  ]
}
```

Validation checks the layout independently of the envelope profile. Each
codec validates its selected profile when the layout is available. An
edition supported by D can feed a D-only flow.

Choose a card in **VMF Fields** with the matching native value type. Bind
the `value` input and configure the field's exact `key`. When the optional
`layout` input resolves at startup, validation checks the field key and
type and any occurrence or value known at startup. Set `occurrence` to the
zero-based indexes of the enclosing repeats, outermost first. A typed
field card also accepts the path on its `occurrence` input.
**Field Batch** cards take equally sized `values` and `occurrences` arrays
and produce `field[]`.

Use **VMF Group Presence** for explicit optional-group presence and
**VMF Recurrence Count** for indicator-driven repeat counts. Bind the
control's scope by putting a stable outer `key` on the Layout wrapper.
Its occurrence path contains the enclosing repeats. A recurrence count
omits the recurrence's own occurrence from the path. Fixed and
field-counted repeats get their count from the layout or count field.

**Assemble VMF payload** accepts a `layout`, the optional `fields` tuple
from **Join**, and optional `field_array` and `controls` arrays. The payload
is bound to that layout. Use **Rebind VMF Payload** to move its assignments
to another layout explicitly.

**Encode VMF C** and **Encode VMF D** accept the layout, payload, and an
optional typed **VMF Header**. Omitted precedence defaults to routine,
whose wire code is 7 in C and 0 in D. Select a semantic `precedence`
such as `priority`, or specify a valid `raw_precedence` for the receiving
profile. Header settings can also supply an originator, recipients and
information addressees. Each address is a numeric URN or a text name.
Acknowledgment request flags require the originator and its
`originator_dtg` in `[year, month, day, hour, minute, second]` order, with
a two-digit year. A `response` carries a compliance code and the
acknowledged time and is authored without a payload. The encoder's
`report` output lists unused entries when any are present. Set
`unused_fields` to `error` to reject them before emitting octets.

**Decode VMF** accepts a complete PDU as octets, a layout, and a profile of
C or D. Its JSON output describes one decoded message. **Inspect VMF
Envelope** reads the header in the explicit profile without needing a
layout. **Decode VMF PDU** takes an explicit profile and `layout[]` and
emits a native `vmf.pdu` for exactly one packet, including a header-only
packet. **Select VMF Field** returns a native value by zero-based
descriptor index, key, occurrence path, and expected type. An absent
field produces no value. **VMF JSON Report** exposes envelope routing
and per-message fields for inspection. The
[synthetic flow](../examples/synthetic.flow.json) shows a connected example.

## Registration ABI

`<stream_pipeline/plugin.h>` defines the C11 plug-in interface. The `.hpp`
header exposes the same procedural interface to C++. An ABI v5 shared module
exports `sp_register_v5`. Pass a statically linked module's entry point to
`sp_runtime_register_v5`. Both forms receive `sp_host_v5`. Check `abi_version`
before reading the table, then use `add_type` for value types, `add_action`
for synchronous actions, and `add_producer` for event producers. The host
borrows immutable descriptors for the module's lifetime and discards the
entire registration if it fails. The loader chooses the highest supported
entry point. Earlier modules can register, but flows reject their unplanned
actions. The deferred built-in XML and TAK actions remain available.
[C11 plug-in header](../include/stream_pipeline/plugin.h)

The runner lends inputs to `invoke` for the duration of the call. Copy data
that must outlive the call. When `sp_emit` succeeds, the runner owns a
reference to the immutable value. Release your own reference when you finish
using it. Emit at most one value
per output and return `SP_ERROR` if an emission is rejected. The emit
callback and its context expire when `invoke` returns. `destroy` releases
action state after use or after a partial preparation or open failure.
Compiled flows keep modules loaded. Backing destructor leases keep their
module loaded until the final backing reference is released.
[C11 runtime header](../include/stream_pipeline/runtime.h)

## Writing actions and producers

Each callback runs synchronously on the caller's thread. Its execution time
directly affects when other producers and the host's event loop can run.

- Keep work and scratch space small and independent of the backlog. Prefer
  constant work for fixed-size operations and a single pass when processing
  requires visiting each byte or item. Reuse buffers and prepare reusable
  state, such as a compiled XPath expression, once at startup.
- Use nonblocking operations in `invoke` where the underlying operation
  allows it. A synchronous action returns `SP_OK` or `SP_ERROR`.
- Leave thread creation to the host where possible. If an SDK requires
  threads, document their ownership, resource use, and shutdown, and use
  a bounded handoff to the pipeline.
- Compute startup state in `prepare` using the settings JSON and available
  startup inputs. This phase performs no external I/O. Acquire resources in
  `open` after validation. For example, `file.read` stages the file at open,
  when storage can delay startup. A synchronous sink such as `file.write`
  can extend the time spent in `sp_flow_pump`. TAK initializes its resolver
  at open. A hostname reconnect can check or reload the local hosts file.
  [C11 runtime header](../include/stream_pipeline/runtime.h) · [Runtime details](design.md#runtime)

### Bound each producer poll

- Register event types that describe the smallest useful unit of work and
  have a known storage bound where practical. A large input can produce
  several events when each event can be handled independently or carries
  enough context to reconcile it with the other parts. Choose event
  boundaries according to the input's meaning and downstream needs.
- When a card emits several forms of a related event, consider a tagged
  union of bounded structs. Include identifiers that let downstream cards
  associate events, and mark completion or failure where needed.
- Set a per-poll limit on bytes, input operations, and emitted events. Make
  that limit independent of the input backlog and configured event queue
  capacity. Even when the queue has room, return after one bounded record
  or a small batch of bounded steps. Read larger records in bounded
  chunks and keep a cursor or partial record for the next poll.
- Use nonblocking reads. When input would block or an operation is
  interrupted, yield or retry within the same fixed budget. Move one-time
  work into `prepare` or `open`, and account for any bounded startup I/O
  separately from poll work.
- Reuse a buffer with a known capacity. Reject an oversized record before
  buffering its body. Keep a bounded amount of partial input and release
  it when the activation completes or is cancelled. Share immutable input
  storage when producing subviews.
- For an SDK that exposes only a blocking or coarse operation, document
  the operation, which resource bound the SDK prevents, and how the
  adapter limits its impact. Consider a bounded handoff for SDK work that
  would otherwise stall the runner. Keep the SDK code loaded while its
  threads can run.
- Keep producer-owned heap allocations and other external resources within
  the producer's own lifecycle. They are outside the framework's pool
  estimate, so their size and allocation time can vary at runtime. Bound
  them when the input and SDK permit it, and document any exception.
- Consumers can process events individually or collect related events in
  their own storage. Account for heap use and release collected data when
  processing completes, fails, or is cancelled.

Use a fixed-length list when a card knows its output count at compile time.
For a count determined by input data, use a child producer and push one typed
event per item. Call `sp_event_try_reserve` before consuming or constructing
the next item. If it returns false, leave that item pending and return to the
runner. On success, send the complete output tuple with `sp_event_push`.
Each push requires a fresh permit. The runner returns unused permits after
the poll. Yield with `SP_IDLE` if nothing was published, or `SP_OK` after
publishing a batch when work remains. Return `SP_END` after the final
batch, which may be empty. `SP_ERROR` reports failure and discards the
current batch.

Declare persistent, scratch, and output memory bounds with
`add_action_memory`. Use `sp_memory_required` to include allocator overhead
in those bounds. Use `sp_allocate` and the related helpers for
framework-owned allocations. The run reserves its pool before opening I/O.
The pool estimate includes scheduler queues and call frames. Compile-time
graph metadata and SDK-owned heap allocations are outside this estimate.
An allocation that exhausts the pool returns `NULL`. ABI v5 cards can
register fixed allocation classes and allocate their slots with
`sp_allocate_class`. `require_class_allocations` prohibits general-pool
allocation throughout the action lifecycle. `require_class_outputs` is a
separate opt-in that requires published values to use the card's classes.
An SDK's own heap remains outside these classes.
Register a backing destructor with `add_backing_destructor` before a v5
action transfers an immutable object. The framework keeps its module loaded
until the backing's final reference has been released.
Use `add_type_memory` to register a custom type's size and alignment when
its layout lets the compiler calculate the event size. For example, a type
can store a fixed set of measurement fields and an exact `u64[4]` instead
of pointing to a result buffer of unknown size. SDKs and third-party
libraries own their heaps.

### Bundled producer limits and SDK exceptions

| Producer | Work on the runner thread per poll |
| --- | --- |
| `file.read` | Publish one snapshot staged at open. Synchronous file staging retries up to 32 interrupted reads at startup. |
| `udp.receive`, `multicast.receive` | Receive one datagram without waiting, using a 65,507-byte buffer. |
| `json.array-items` | Advance one cursor by up to 16 items. Each child contains a view of the existing document and a `u64` index. |
| `tak.server` | Reserve one slot, call Gateway's zero-wait receiver once, and publish at most one CoT XML message of up to 8 MiB. |
| `lattice.entity.stream` | Poll for at most one gRPC completion with zero wait and advance field traversal by up to 16 steps. |

- **TAK Gateway.** The receiver exposes a zero-wait poll for the session
  as a whole. Its c-ares resolver can drain ready DNS responses or refresh
  the local hosts file, and OpenSSL handles TLS processing inside the
  same call. The adapter can bound its receiver calls and emitted message
  size. The SDK controls how much resolver and TLS work each call does.
  A numeric `host` bypasses DNS. Set `server_name` when needed to match
  the server certificate. [TAK runtime details](design.md#runtime)
- **Lattice.** The runner polls gRPC with zero wait. A ready read completion
  decodes a whole response using the generated Protobuf parser in the same
  poll. The configured `max_message_bytes` bounds the received response
  size. Decoding and freeing the complete message can take longer for larger
  responses. Each source has one response slot and consumes it before
  starting the next read. Field events share the immutable decoded message.
  Closing a source cancels the stream and drains its completion queue, which
  can block. The private provider remains resident until process exit so
  that gRPC's own threads can finish safely after the Lattice plug-in unloads.
  SDK heap allocations and thread stacks are outside the pipeline pool
  estimate.

These limits apply to producer polls. A single event can still invoke
several downstream cards, and the runner dispatches descendants before
resuming the parent queue. [Runtime scheduling](design.md#runtime)

### Lattice transport benchmark

The production client receives responses in process. The benchmark compares
it against the earlier helper transport, which is built only as a test fixture.
The `track-udp` and `route-udp` workloads mix location and route updates with
UDP traffic and report the serialized Lattice response size. The `near-limit`
workload is a synthetic size stress test.

```sh
cmake --preset lattice-benchmark
cmake --build --preset lattice-benchmark
python3 tests/acceptance/lattice_benchmark.py --build-dir build/lattice-benchmark
```

The report includes three paired Release trials per workload and repeated
load and unload checks in one process. Switching transports requires a poll
p99 of at most 5 ms, a UDP p99 within 2 ms of the helper, no poll above
20 ms in two trials of a workload, and clean delivery and teardown.

### Experimental pipeline-driven gRPC EventEngine

This opt-in TLS fixture runs gRPC's POSIX polling and scheduled callbacks
on the same thread as the pipeline. It uses gRPC's TCP endpoint, TLS and
generated Protobuf stubs. It uses a numeric IPv4 loopback address and relies
on private interfaces from the pinned gRPC version. The production module
uses the SDK's default EventEngine.

```sh
cmake --preset lattice-benchmark
cmake --build --preset lattice-benchmark --target lattice_event_engine_experiment
python3 tests/acceptance/lattice_event_engine.py --build-dir build/lattice-benchmark
```

The experiment uses `strace` to compare SDK thread creation in the stock
transport, the pipeline-driven engine, and that engine with the legacy
gRPC timer driven by the caller. It also checks message delivery,
cancellation, reconnect, and plug-in unload. The legacy timer setting is
a private gRPC test hook. Generated Protobuf decoding and time spent
inside an SDK callback still depend on the amount of data processed.
