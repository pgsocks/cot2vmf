# Flow format and plug-in API

A `stream-pipeline/1` document contains a `format` string and a `nodes` array.
Every node has a unique `id` and a registered `action`. Its optional
`settings` and `inputs` objects use the names in the action catalog. Bind an
input with either a typed literal or an output reference.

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
A failed input prevents the dependent action from running. Other branches
can finish. A `run` with a card error reports failure after the run ends.

Use `catalog` to see the exact settings, ports, and flags for every action.
UDP cards use numeric IPv4 addresses and a port from 1 to 65535. Multicast
also takes a group and the local interface address. File sources emit a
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
    {"repeat":{"count_from":"count","maximum":4,
      "body":{"key":"sample","number_of_bits":8}}},
    {"optional":[{"key":"label","type":"text","text_encoding":"ascii_8",
      "number_of_bits":24}]},
    {"repeat":{"count":2,"body":{"key":"flags","type":"bits",
      "number_of_bits":5}}}
  ]
}
```

A VMF Field card gives the exact `key`, typed `value`, and any enclosing
zero-based repeat `occurrence` indexes, outermost first. Connect the field
cards to Join, then connect its `values` and the startup `layout` to VMF
Payload. Connect the payload and layout to Encode VMF C, Encode VMF D, or
both. Decode VMF accepts a complete PDU as octets, the startup layout, and
a profile of C or D. It produces JSON with the decoded message identity and
typed field values by occurrence. The [synthetic flow](../examples/synthetic.flow.json)
shows a connected example.

## Registration ABI

`<stream_pipeline/plugin.h>` defines version 1 and is usable from C11. The
`.hpp` header exposes the same procedural interface. A shared library exports
`sp_register_v1`. A statically linked module supplies a distinct function of
type `sp_register_fn`. The static JSON archive declares
`sp_json_register_v1` in `<stream_pipeline/json_plugin.h>`. Both forms
receive the same `sp_host_v1`. Check
`abi_version` before reading the table, then call `add_action` once per
descriptor. Any registration failure rejects the shared library's complete
registration. The host borrows descriptors until shutdown.

The preparation callback receives typed settings and available startup inputs.
The open callback acquires runtime resources. Inside the invocation callback
the runner lends inputs and copies output values synchronously through
`sp_emit`. Report an error if an output is rejected. Source invocations
return one complete event, idle, end, or error. A non-source callback
returns success or error. Destroy releases state, including after partial
open or preparation failures. See the header for ownership and lifetime
details.
