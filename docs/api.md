# Flow format and plug-in API

A `stream-pipeline/1` document contains a `format` string and a `nodes` array.
Every node has a unique `id` and a registered `action`. Its optional
`settings` and `inputs` objects use the names in the action catalog. Bind an
input with either a typed literal or an output reference. The current
`stream-pipeline/2` format adds named records and pipelines. See the
[version 2 flow format](design.md#flow-format).

```json
{
  "format": "stream-pipeline/1",
  "nodes": [
    {
      "id": "read",
      "action": "file.read",
      "settings": {"path": "examples/synthetic.xml"}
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
octet. Unused high bits must be zero. A suffix of `[]` forms a typed array.
Additional types carry JSON, XML, ordered join tuples, and VMF card values.
An `any` input accepts any one concrete type. A card whose ports use `$type`
takes the concrete type from its `type` setting. Indexed inputs use
`item.0`, `item.1`, and so on, in contiguous ascending order.

A source's result creates an event. Connections can reference nodes in any
document order. The runner rejects invalid names, missing required bindings,
incompatible types, and dependency cycles before opening I/O. Settings and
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

## VMF cards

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
header exposes the same procedural interface to C++. An ABI v3 shared module
exports `sp_register_v3`. Register a statically linked module by passing its
`sp_register_fn_v3` entry point, such as `sp_json_register_v3`, to
`sp_runtime_register`. Both forms receive `sp_host_v3`. Check
`abi_version` before reading the table, then use
`add_type` to register types and `add_action` to register actions. The host
borrows immutable descriptors for the module's lifetime and discards the
entire registration if it fails. The loader also accepts an ABI v2 shared
module through `sp_register_v2` and its action-only `sp_host_v2` table.
When a module exports both entry points, the loader uses v3.
[C11 plug-in header](../include/stream_pipeline/plugin.h)

The runner lends inputs to `invoke` for the duration of the call. When
`sp_emit` succeeds, the runner retains a reference to the immutable value.
Release your own reference when you finish using it. Emit at most one value
per output and return `SP_ERROR` if an emission is rejected. The emit
callback and its context expire when `invoke` returns. `destroy` releases
action state after use or after a partial preparation or open failure.
Compiled flows keep modules loaded. Release separately retained plug-in
values before releasing the last runtime or flow handle that keeps their
module loaded. [C11 runtime header](../include/stream_pipeline/runtime.h)

## Writing action callbacks

Each callback runs synchronously on the caller's thread. Its execution time
directly affects when other producers and the host's event loop can run.

- Keep work and scratch space small and independent of the backlog. Prefer
  constant work for fixed-size operations and a single pass when processing
  requires visiting each byte or item. Reuse buffers and prepare reusable
  state, such as a compiled XPath expression, once at startup.
- Use nonblocking operations in `invoke`. A producer poll must never sleep,
  wait for new input, or drain the backlog. Do a small amount of work, save
  partial progress in action state, and return `SP_IDLE` if no complete event
  is ready. Emit one complete event on `SP_OK`, return `SP_END` when
  exhausted, or return `SP_ERROR` to report a source failure event. A
  non-source invocation returns `SP_OK` or `SP_ERROR`.
- Leave thread creation to the host. Action callbacks must never create
  threads, including through a dependency.
- Compute startup state in `prepare` using the settings JSON and available
  startup inputs. This phase performs no external I/O. Acquire resources in
  `open` after validation. For example, `file.read` stages the file at open,
  when storage can delay startup. A synchronous sink such as `file.write`
  can extend the time spent in `sp_flow_pump`. TAK initializes its resolver
  at open. A hostname reconnect can check or reload the local hosts file.
  [C11 runtime header](../include/stream_pipeline/runtime.h) · [Runtime details](design.md#runtime)

Treat a producer poll like a step of a cooperative coroutine. Saving progress
and returning gives the caller control over when to resume. As with a POSIX
signal handler, do the immediate work and defer the rest.
Action callbacks run in ordinary application context and can allocate memory
and call SDK functions. POSIX async-signal-safety rules govern actual signal
handlers. [Cooperative scheduling](https://docs.python.org/3/library/asyncio-task.html#task-object)
· [POSIX signal safety](https://man7.org/linux/man-pages/man7/signal-safety.7.html)
