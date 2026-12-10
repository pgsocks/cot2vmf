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
Additional types carry JSON, XML, and VMF card values. Ordered pairs and
triples use `tuple<A,B>` and `tuple<A,B,C>`. Each element has its own
concrete type, which may itself be a tuple, an optional, a fixed-size list,
or a module-registered type. For example, `tuple<text,tuple<u64,bool>>`
carries a label and a nested pair.
An `any` input accepts any one concrete type. A card whose ports use `$type`
takes the concrete type from its `type` setting. Indexed inputs use
`item.0`, `item.1`, and so on, in contiguous ascending order.

External sources push events. Entry-graph producer cards can also push
child events. Each child has its own event ID and activates its downstream
cards. Those cards can use literals, startup values, and values in the same
event. A producer can include needed context among its outputs. Connections
can reference nodes in any document order. The runner rejects invalid names,
missing required bindings, incompatible types, and dependency cycles before
opening I/O. Settings and startup values are available at validation.

A `tuple.pack2` or `tuple.pack3` card requires a binding for every input.
The compiler infers its output type from those bindings. Connect its
`tuple` output to `tuple.unpack2` or `tuple.unpack3` to recover the
individual `first`, `second`, and (for triples) `third` values.

Use `optional<T>` for a value that can be missing in a successful event.
Literal forms are `{"some":42}` and `{"none":true}` for `optional<u64>`.
A plain `T` can bind to `optional<T>` as Some. Wire `optional.default` to
a value and a fallback of the member type to obtain a plain value.
In an entry graph, `optional.each` emits one child event for Some and zero
for None. A tuple can carry None in a slot declared as `optional<T>`.
The condition card returns Some on the selected output and None on the
other. Ordered fallback chooses the first available input.

**Some** (`optional.some`) wraps its input, including an input that is
already optional. **None** (`optional.none`) takes a member `type` setting
and supplies a typed None at startup. Use it as a binding when packing a
tuple that includes a missing reading. **Is Present** (`optional.is-present`)
tests the outer layer. Some(false), Some(0), and Some(None) are all present.

**Optional Map** (`optional.map`) and **Optional Flat Map**
(`optional.flat-map`) take a `value` input and a `pipeline` setting naming
a pipeline with one required parameter. Both return None on a None input
and call the pipeline on a present member in the current event. Map wraps
the result in Some. Flat Map requires an optional result and returns it
directly. Thus when the called pipeline returns None, Map produces
Some(None) and Flat Map produces None. A failure propagates through either
card. To pass None as the argument to a pipeline that takes an optional,
wire it through **Some** first. The outer Some requests the call and the
inner None is its argument.

**Each Array Item** (`array.each`) takes an exact `array` and emits a
`value` pair containing the zero-based index and item in each child event.
An empty array emits zero children. To visit a `u64[2][3]` matrix, unpack
each of the three row pairs, then wire the row to a second iterator. Each
row yields two child events in column order.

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
missing JSON Pointer target produces None.

**JSON Array Items** (`json.array-items`) accepts a JSON array from **Parse
JSON**, a resolved **Select JSON** result, or any `json` output. It pushes each
item on `value` and its zero-based position on `index` in the same child event. An empty
array produces zero child events. A non-array produces an error. A nested
array remains a JSON value and can feed another **JSON Array Items** card.
For `[10, null, {"sample": 20}]`, a downstream JSON serializer receives
three events in that order. `null` is a JSON value.

## Lattice cards

**Stream Lattice Entities** (`lattice.entity.stream`) publishes one
`lattice.message` on its `message` output for each accepted EntityEvent.
Set `snapshot` for a finite subscription. The default component selection
is `aliases`. Use `components` to choose components or
`include_all_components` to subscribe to all of them. The required
`max_message_bytes` bounds each wire response.

Connect the same `message` output to any number of typed accessors. Each
returns an optional `value` in the current event. Set `path` to a dotted
Protobuf field name relative to the input view. On a nested view, also set
`scope` to the path from EntityEvent to the input. Paths are checked against
the pinned descriptors during preparation. Cross each repeated field with
an iterator. Unselected fields, including unknown wire fields, produce no
events.

| Accessor | Protobuf field | Member type of `value` |
| --- | --- | --- |
| `lattice.get.bool` | Boolean | `bool` |
| `lattice.get.i64` | Signed integer | `i64` |
| `lattice.get.u64` | Unsigned integer | `u64` |
| `lattice.get.enum` | Enum | `i64` enum number |
| `lattice.get.f64` | Float or double | `f64` |
| `lattice.get.text` | String | `text` |
| `lattice.get.bytes` | Bytes | `octets` |
| `lattice.get.message` | Singular message | `lattice.message` |

An absent field with explicit presence, an inactive oneof member, or a
missing enclosing message yields None. Implicit-presence scalars yield
Some of their Protobuf default, including zero, false, and the empty
string. A selected NaN or infinity reports a diagnostic because pipeline
`f64` values are finite. Access a wrapper's `value` field to obtain the
wrapped scalar.

For example, these v3 entry nodes deliver the event type and display name
to one invocation of Pack Tuple. The tuple still exists when the name is
absent.

```json
[
  {"id":"updates","action":"lattice.entity.stream",
   "settings":{"snapshot":true,"max_message_bytes":65536}},
  {"id":"kind","action":"lattice.get.enum","settings":{"path":"event_type"},
   "inputs":{"message":{"node":"updates","output":"message"}}},
  {"id":"name","action":"lattice.get.text","settings":{"path":"entity.aliases.name"},
   "inputs":{"message":{"node":"updates","output":"message"}}},
  {"id":"summary","action":"tuple.pack2",
   "inputs":{"first":{"node":"kind","output":"value"},
             "second":{"node":"name","output":"value"}}}
]
```

**Lattice Each Item** (`lattice.each-item`) takes a `message` and a path
ending at a repeated field or map. Its `item` output carries a view in a
new child event for each element. For example, add these nodes to the
entry above to read both fields of each alternate ID together.

```json
[
  {"id":"ids","action":"lattice.each-item",
   "settings":{"path":"entity.aliases.alternate_ids"},
   "inputs":{"message":{"node":"updates","output":"message"}}},
  {"id":"id","action":"lattice.get.text",
   "settings":{"scope":"entity.aliases.alternate_ids","path":"id"},
   "inputs":{"message":{"node":"ids","output":"item"}}},
  {"id":"scheme","action":"lattice.get.enum",
   "settings":{"scope":"entity.aliases.alternate_ids","path":"type"},
   "inputs":{"message":{"node":"ids","output":"item"}}},
  {"id":"alternate","action":"tuple.pack2",
   "inputs":{"first":{"node":"id","output":"value"},
             "second":{"node":"scheme","output":"value"}}}
]
```

A repeated scalar uses the field's path as its getter's `scope` and
`.` as its `path`. A map entry exposes `key` and `value` under the map's
scope. Connect an item to another iterator to visit a nested collection.
Repeated fields preserve wire order. Map order is unspecified. An empty
collection or absent enclosing message produces zero children.

To pass a parent value to each child, wire it to the `context` input of
`lattice.each-item-with-context`. Its `tuple` output holds the item view
first and that context second. Use `tuple.unpack2` in the child event.

Replace saved `lattice.field.path` and `lattice.field.info` chains and
their source's `event` wire with the `message` wire and a typed accessor.
A configured text or bytes accessor copies the whole selected field in one
callback. In v3 the live byte values share `buffer_pool_bytes`. Configure
an explicit finite `max_bytes` on each text or bytes accessor in v1 and v2.
A copy that exceeds capacity reports an error and emits no partial value.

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

**Assemble VMF payload** accepts a `layout` and up to three arrays. Connect
`fields` to a **Build array** card with element type `optional<field>`.
For `controls`, use element type `optional<vmf.control>`. Assembly skips
None entries. A batch of plain fields can feed `field_array`. The payload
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
`report` output lists unused entries and is an empty JSON array when every
entry was used. Set
`unused_fields` to `error` to reject them before emitting octets.

**Decode VMF** accepts a complete PDU as octets, a layout, and a profile of
C or D. Its JSON output describes one decoded message. **Inspect VMF
Envelope** reads the header in the explicit profile without needing a
layout. **Decode VMF PDU** takes an explicit profile and `layout[]` and
emits a native `vmf.pdu` for exactly one packet, including a header-only
packet. **Select VMF Field** returns a native value by zero-based
descriptor index, key, occurrence path, and expected type. An absent
field produces None. **VMF JSON Report** exposes envelope routing
and per-message fields for inspection. The
[synthetic flow](../examples/synthetic.flow.json) shows a connected example.

## Registration ABI

`<stream_pipeline/plugin.h>` defines the C11 plug-in interface. The `.hpp`
header exposes the same procedural interface to C++. An ABI v5 shared module
exports `sp_register_v5`. Pass a statically linked module's entry point to
`sp_runtime_register_v5`. Both forms receive `sp_host_v5`. Check `abi_version`
before reading the table. Use `add_type` for value types, `add_action` for
synchronous actions, and `add_producer` for event producers. The host
borrows immutable descriptors for the module's lifetime and discards the
entire registration if it fails. The loader chooses the highest supported
entry point. Earlier modules can register, but flows reject their unplanned
actions. The deferred built-in XML and TAK actions remain available.
[C11 plug-in header](../include/stream_pipeline/plugin.h)

The runner lends inputs to `invoke` for the duration of the call. Copy data
that must outlive the call. When `sp_emit` succeeds, the runner owns a
reference to the immutable value. Release your own reference when you finish
using it. A successful action emits every required output exactly
once. Return `SP_ERROR` if an emission is rejected. The emit
callback and its context expire when `invoke` returns. `destroy` releases
action state after use or after a partial preparation or open failure.
Compiled flows keep modules loaded. Backing destructor leases keep their
module loaded until the final backing reference is released.
[C11 runtime header](../include/stream_pipeline/runtime.h)

## Writing actions and producers

A plug-in can declare concrete structural ports such as
`tuple<u64,optional<text>>`, or share type parameters across ports. For
example, an input `tuple<$A,$B>` can supply output types `$A` and `$B`.
Each parameter must be inferable from an input binding. At compile time the
framework resolves the signatures for that card, including nested members.
Packing retains immutable members and unpacking can forward them. The pool
plan accounts for the wrapper and the member storage that must stay live.
In a memory planner, use `sp_plan_fresh_output` for a new wrapper and
`sp_plan_forward_member` for each borrowed member that the wrapper retains.
For example, `sp_plan_forward_member(0, "1", 1, "")` declares that the
second member of output zero retains the whole of input one. Paths use
zero-based member positions, with `"10"` identifying the first child of the
second member. Use `*` for any list element. For example, Each Array Item
declares output member `1` can come from input path `*`, so the planner
uses the largest possible element bound. Include every possible source
when forwarding a member.

Construct a tuple with `sp_make_tuple_class` or an optional with
`sp_make_optional_class`. Read members with `sp_get_item`. An output
marked `SP_OPTIONAL` publishes `optional<T>` for its declared type `T`.
Omit that output to publish None.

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

For example, a JSON file might contain paths made up of 3D points. A
plugin can publish a point as an exact `f64[3]` and process any number
of points through a fixed queue. A downstream card that needs to know
which path a point came from can receive a
`tuple<u64,u64,f64[3]>` containing the path ID, point index, and point.
The producer chooses and supplies this context. Consumers that count
empty paths or finish work at the end of each path also need a boundary
event or equivalent length information. A consumer that collects an
entire path must budget storage for all the points it retains.

Choose the input strategy separately. `json.array-items` can cheaply
forward views, keeping the parsed document live during traversal. An
incremental reader can instead bound its input buffer and parser state,
retaining only enough input to resume and finish the current item.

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
| `lattice.entity.stream` | Reserve queue space, poll at most one gRPC completion with zero wait, and publish at most one root view. |
| `lattice.each-item`, `lattice.each-item-with-context` | Reserve one queue slot and publish at most one item before advancing the cursor. |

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
  size. The SDK decodes the full response, including unselected components.
  Decode and destruction time can grow with response size. Text and bytes
  accessors also spend time proportional to the selected field's length
  in one callback. Protobuf reflection can materialize entries on the SDK
  heap when a selected map is first accessed.
- **Lattice reservations.** The pipeline reserves fixed classes for source
  state, backing handles, views, prepared accessors and iterator cursors.
  Holding a view, including a nested item in a tuple, keeps the decoded
  update alive. Each source resumes reading when its last view is released.
  With the same flow and queue capacity, a longer list uses the same
  pipeline reservation. The decoded response, gRPC buffers and SDK thread
  stacks use memory outside the reported pipeline pool. Closing a source
  cancels the stream and drains its completion queue, which can block. The
  private provider stays resident until process exit for gRPC's threads.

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
load and unload checks in one process. Each trial reports the compiled
pipeline reservation in bytes alongside process memory samples. The samples
include SDK memory and other resident allocations. Switching transports
requires a poll p99 of at most 5 ms, a UDP p99 within 2 ms of the helper,
no poll above 20 ms in two trials of a workload, and clean delivery and
teardown.
