# Design

## Card editor research

Power Automate separates the flow canvas from the configuration pane for the
selected action. Its parameter picker exposes outputs from other actions and
uses the parameter type to filter available dynamic content. The editor uses
an inspector with a type-filtered picker for connections and literals. It
gets native action forms and types from the catalog. Operators can rename a
card for the value it extracts or computes while preserving its ID and
connections.
[Microsoft cloud flows designer][designer] · [Microsoft dynamic content picker][picker]

qpwgraph displays PipeWire nodes with named ports and links that operators can
inspect and change. PipeWire models a link as a relationship between ports.
The editor shows dependencies between named outputs and inputs. A selected
input also names its upstream card and output when the graph extends beyond
the viewport. [qpwgraph manual][qpwgraph] · [PipeWire object design][pipewire]

Power Automate child flows declare inputs and can respond with outputs. In
Stream Pipeline, a named pipeline's signature supplies the ports for its call
card and exposes its result to downstream cards. Parameters and pattern
bindings appear alongside card outputs when editing a clause.
[Microsoft child flows][child-flows]

Power Automate exposes successful, skipped, and failed predecessors in run
history and run-after settings. Stream Pipeline uses value, absence, and
failure as input outcomes. It applies a single propagation rule to ordinary
actions and uses pattern clauses for explicit recovery.
[Microsoft error handling][run-after]

## Module registration research

GStreamer invokes a plug-in initializer that registers its elements. Static
plug-ins can supply the same registration callback as dynamically loaded
plug-ins. Its pad templates describe input and output capabilities up front.
The prototype similarly registers a group of immutable action descriptors
through one entry point. Each descriptor declares named inputs, named
outputs, typed settings, and per-instance callbacks. The runner can build
the catalog and validate a whole graph before creating external resources.
[GStreamer plug-in initialization][gst-plugin] ·
[GStreamer static registration][gst-static] · [GStreamer pad templates][gst-pads]

SQLite loadable extensions use one entry point and can also be linked
statically, with distinct static entry point names. An extension registers
functions through a host API and provides callback state with a destructor.
The JSON plug-in uses one registration implementation with different link
symbols for the two build forms. It registers parse, select, and serialize
as independent actions. The runner supplies a versioned C function table
for registering actions and types. Shared modules load through explicit
startup arguments or the runtime API. The loader prefers `sp_register_v3`
and recognizes `sp_register_v2` for ABI v2 modules.
[Native module API][plugin-api] · [SQLite loadable extensions][sqlite-extension] ·
[SQLite application-defined functions][sqlite-function]

LV2 exposes an indexed list of descriptors in one shared library and separates
descriptor lifetime from the instantiate, connect-port, run, and cleanup
callbacks. A runner action likewise owns a state instance per card.
[LV2 core ABI][lv2]

GStreamer uses refcounted objects and shared read access, and SQLite exposes
values through opaque handles. The C ABI lends immutable `sp_value` handles
to a callback and retains its emitted values. Fan-out and nested calls can
share a value. A module can emit an opaque typed object whose destructor
runs when the last reference is released. Compiled flows keep modules
loaded. Hosts release separately retained plug-in values before releasing
the last runtime or flow handle that keeps their module loaded.
Primitives, exact-length bit sequences, and arrays also have native accessors.
JSON remains the saved format, a settings representation during preparation,
and a data format at explicit JSON actions.
[GStreamer reference counting][gst-refcount] · [SQLite value object][sqlite-value]

## Streams, comprehensions, and child events

Consider a stream of optional readings. A sensor reports zero, misses a
reading, then reports seven. To process each reported value, the next
stage should see zero and seven in order. Java streams, Haskell lists,
Python comprehensions, and the entry graph express that same rule.

| Model | Keep each present reading | How the next stage gets a value |
| --- | --- | --- |
| Java | `readings.flatMap(Optional::stream)` | Each `Optional` supplies a stream of zero or one element. `flatMap` flattens those streams. |
| Haskell | `catMaybes readings` | The comprehension `[x \| Just x <- readings]` binds the value inside each `Just` and skips each `Nothing`. |
| Python | `[x for x in readings if x is not None]` | The guard skips `None` and keeps valid readings such as `0`. |
| Stream Pipeline | Wire an `optional<T>` output to **Each Present Value** (`optional.each`). | `Some(x)` starts one child event carrying `x` on the card's `value` output. `None` starts zero children. |

In Java, `Optional.stream()` bridges an optional value to a stream.
`Optional.flatMap(f)` chains a function returning another optional, and
`Optional.ifPresent(f)` runs a consumer for its side effect. Haskell
uses `maybeToList` to turn a single `Maybe` into a list, and `m >>= f`
to call a `Maybe`-returning function on the value inside a `Just`.
To keep processing the current reading with a fallback, Java has
`orElse`, Haskell has `fromMaybe`, and a pipeline can use
`optional.default` within the same event.
[Java Optional][java-optional] · [Haskell Data.Maybe][haskell-maybe] ·
[Pipeline API](api.md)

The same idea extends to one input yielding many values. Given groups of
readings, Java's `groups.flatMap(List::stream)` visits the readings in
each list. Haskell and Python express that nesting with a second
generator, as in Python's `[x for group in groups for x in group]`.
Java traverses a stream when a terminal operation needs results.
Haskell lists are lazy. A Python list comprehension builds the result list,
while a generator expression yields successive values as requested.
[Java streams][java-stream] · [Haskell list comprehensions][haskell-lists] ·
[Python comprehensions][python-comprehensions] · [Python generator expressions][python-generators]

In the entry graph, `json.array-items` expands an array by pushing one
child event per element. Wiring two such cards in sequence traverses
nested arrays. An inner comprehension can refer to its outer loop
variable. A pipeline producer supplies any per-parent context its
children need on its output ports. Each child gets its own event ID,
and every push requires a queue reservation. The compiler uses the
configured queue capacity to reserve storage even when the total number
of readings is unknown.
[Pipeline runtime](#runtime)

## Named pipelines

Haskell function definitions use multiple equations selected by patterns on
their arguments. A Stream Pipeline definition similarly declares its input
and result types, then evaluates the first matching clause. Each clause can
bind names from its arguments and use them in a card graph. Named records
carry related values together and support typed projection by field name.
Maranget's work on pattern checking motivates reporting uncovered cases and
clauses made unreachable by earlier ones. The prototype applies these checks
to its fixed pattern forms. During an event, a call evaluates the cards needed
by the selected clause's return value or tail-call arguments. The existing
`core.condition` and `core.fallback` cards also work inside a clause. Their
ports express value routing and ordered choice among available inputs.
[Haskell 2010 declarations][haskell-declarations] ·
[Warnings for pattern matching][maranget]

A clause ends with a result binding or a tail call. Tail calls stay within
a recursive group, and every call within that group uses the tail position.
Each member declares a required list parameter that decreases, such as
`u64[N]`. The initial call determines `N` from a concrete argument. A
`cons` pattern binds a tail of length `N - 1`, which the tail call passes
directly into the callee's corresponding parameter. An `empty` pattern
establishes a length of zero. The group uses the same list element type
and result signature. Version 3 requires statically bounded argument shapes
throughout a recursive group. Use a named record to carry a fixed set of
values in a recursive accumulator.
This borrows a termination argument from structural recursion and uses
Scheme's tail-position rule to reuse the current execution frame. Each
iteration takes a view into the same sequence and keeps its parent event ID.
[Lean structural recursion][lean] · [Scheme proper tail recursion][scheme]

Haskell orders I/O with the `IO` monad, and McBride and Paterson describe
an applicative interface for combining computations whose structure is fixed
by the caller. Here the entry graph determines the effectful actions and
their data dependencies. Named pipelines compute on the values delivered to
them. An action is eligible for a clause when its descriptor has at least
one output, has no open callback, and is a non-source. The entry graph orders
effects, and the runtime relies on eligible plug-ins to honor the pure
callback contract. That contract applies at the module boundary. Haskell
tracks effects in function signatures through its type system.
[Haskell 2010 I/O][haskell-io] · [Applicative programming with effects][applicative]

## Flow format

`stream-pipeline/3` uses `entry: {name, nodes}` for the active graph,
`records` for named field schemas, and `pipelines` for named definitions.
Both maps are required and may be empty. The optional top-level
`event_queue_capacity` is a positive integer and defaults to `1`.
Each definition has an `inputs` map of parameter names to types and a
`result` with a type. A result declared with `optional: true` can return
absence explicitly using `"return": {"absent": true}`. Each ordered clause
has `nodes`, exactly one of `return` or `tailcall`, and optional `patterns`.
Define a call card with `{id, call, inputs}` and bind to its `value` output.
An optional `label` sets a card's display name. Legacy `stream-pipeline/1`
files keep their top-level `nodes`. Version 2 uses the same project envelope
with legacy `T[]` types. Both can still be imported and run.

Entry, pipeline, parameter, field, alias, and record names follow
`[A-Za-z_][A-Za-z0-9_-]*`. Record names can use up to 20 characters and
the other declaration names can use up to 63. Card IDs and display labels
follow the same rules as in version 1.

Bindings use `{type, value}` for a literal, `{node, output}` for a card
output, or `{var}` inside a clause for a parameter or pattern alias.
Construct named records in the graph with `record.make`. Set its `type`
to a name such as `record<sample>` and bind each named field input. A schema
field with `optional: true` may be absent. Record schemas can use other
named records in acyclic definitions. The `record.get` card uses the same
`type` plus a `field` setting, takes a `record` input, and emits the field
on `value`. A record pattern
can bind fields directly using `{"tag":"record","fields":{"field":"alias"}}`.

Parameters use `mode: "required"` by default. Required inputs support wildcard,
boolean `true` and `false`, array `empty` and `cons`, and `record`
patterns according to their type. Use `head` and `tail` aliases on `cons`
to name its parts. An input with `mode: "optional"` admits `present` or
`absent`. An input with `mode: "outcome"` also admits `failed`. Use
`bind` on `present` or `failed` to name the value or diagnostic. A
pattern omitted for a parameter acts as a wildcard.

The following excerpt takes the last number in an array, using the initial
accumulator when the array is empty. A call card can combine the result with
other typed outputs. [Synthetic demo](../examples/synthetic-v3.flow.json)

```json
{
  "inputs": {"items": {"type": "u64[N]"}, "current": {"type": "u64"}},
  "result": {"type": "u64"},
  "decreases": "items",
  "clauses": [
    {
      "patterns": {"items": {"tag": "empty"}},
      "nodes": [],
      "return": {"var": "current"}
    },
    {
      "patterns": {"items": {"tag": "cons", "head": "first", "tail": "rest"}},
      "nodes": [],
      "tailcall": {
        "pipeline": "last_sample",
        "inputs": {"items": {"var": "rest"}, "current": {"var": "first"}}
      }
    }
  ]
}
```

## Runtime

Validation resolves names, types, exact list lengths, indexed input slots,
patterns, and dependencies across the entry graph and every clause. For
version 3 the compiler checks the storage bounds for framework-owned values
and action state. The flow reserves its memory pool during compilation and
uses it to prepare card state and run pure startup callbacks. The open phase
acquires I/O. Starting from the editor runs a snapshot of the saved project.

A root event is a complete message pushed by a source, such as a file, a
UDP datagram, or a complete TAK message. The runner polls sources in
round-robin order between batches. Each push consumes a reservation from
the shared queue. The runner gives each dispatched event a monotonically
increasing ID. Two messages with the same CoT UID have distinct event IDs.
Other sources start absent for that event. Each graph runs in dependency
order, so a tuple is packed after all its member inputs settle.

An entry-graph producer can expand a parent into child events. The runner
drains descendants before resuming the parent's queue. Each child runs in
its own event domain and can use startup values and literals. Connections
cannot cross from a parent or sibling event into a child domain. Named
pipelines run synchronously within the event that called them. The runner
holds only reserved pending events, active continuations, and the values
needed to dispatch them. Array length changes the total number of events
without changing the queue reservation.

An optional binding accepts absence. A failed input blocks ordinary
dependents while an independent branch can still complete. A call can
inspect failed inputs through an outcome parameter and recover by selecting an
explicit `failed` clause that produces a present result. The original
diagnostic remains in the event history. A failure that reaches an affected
graph output or sink without recovery leaves the event failed.

TAK server ingress embeds the pinned Gateway receiver as a client of the
configured TAK server. Gateway owns TLS authentication, session framing and
CoT normalization. All CoT consumers use its CoT pin, `a216ae3`. Each source
poll takes at most one complete XML document directly from the receiver and
emits it as a pipeline value. Gateway retains any unread TLS bytes for
subsequent polls. Events are subject to Gateway's message size limit.
Transport cards cover files, UDP, IPv4 multicast, and the embedded TAK
client for this prototype.
[Gateway dependency declaration](../cmake/dependencies/gateway/CMakeLists.txt)

At open, Gateway loads resolver configuration and primes the hosts cache
for each named endpoint. Reconnects reuse that channel and resolve the
hostname again. c-ares can check the local hosts file and reload it if the
cache is stale or unavailable. Literal IP endpoints use a saved socket
address. Numeric ports skip service-name lookup. The source advances
Gateway with a zero-wait poll.
[c-ares channel setup](https://c-ares.org/docs/ares_init_options.html) ·
[c-ares hosts lookup](https://c-ares.org/docs/ares_gethostbyname_file.html)

XML source text is parsed without network access, external resources, or DTDs.
Every build uses a per-parser deny-all resource loader. System libxml2 builds
require version 2.14 or later. The XPath action compiles one configured
expression at startup and returns Some with the string value of the result,
or None for an empty node set.
[libxml2 parser API][libxml]

The VMF Layout card translates ordered card settings to one profile-independent
schema document. VMF compiles and validates it for C and D. Assembly verifies
field keys, typed values, and occurrence paths. The independent encoders use
the same assembly and resolve edition-specific wire identities with the VMF
authoring API. Its decoder walks the native field and repeat events to recover
the complete typed values.

## Synthetic example

Import `examples/synthetic-v3.flow.json` in the editor and inspect the
`extract_sample` pipeline for field-specific XPath cards. The entry passes
the result as one typed sample record to `build_payload`. That pipeline
counts the sample array, calls `last_sample` for the second wire occurrence,
and collects the optional field assignments in a fixed-size array. The entry
encodes the returned payload for C and D and sends the datagrams to
loopback ports 42021 and 42022.

The named-pipelines acceptance scenario reloads the same project with a UDP
source and ephemeral receiver ports. Three input messages share a CoT UID.
The first has code 17. The second omits the code and receives the configured
default of 23. The third supplies note `XYZ` and a malformed code that the
failed clause replaces with 31. The check decodes both datagrams
per event and compares their message identities, repeated samples, optional
note, five bits, and octet tag.

[designer]: https://learn.microsoft.com/power-automate/flows-designer
[picker]: https://learn.microsoft.com/en-us/troubleshoot/power-platform/power-automate/flow-creation/dynamic-content-picker-missing-dynamic-content-from-previous-steps
[qpwgraph]: https://github.com/rncbc/qpwgraph/blob/main/docs/qpwgraph-user_manual.md#ports
[pipewire]: https://docs.pipewire.org/page_objects_design.html
[child-flows]: https://learn.microsoft.com/en-us/power-automate/create-child-flows
[run-after]: https://learn.microsoft.com/en-us/power-automate/guidance/coding-guidelines/error-handling
[gst-plugin]: https://gstreamer.freedesktop.org/documentation/plugin-development/basics/boiler.html
[gst-static]: https://gstreamer.freedesktop.org/documentation/application-development/appendix/compiling.html
[gst-pads]: https://gstreamer.freedesktop.org/documentation/plugin-development/basics/pads.html
[gst-refcount]: https://gstreamer.freedesktop.org/documentation/additional/design/MT-refcounting.html
[sqlite-extension]: https://www.sqlite.org/loadext.html
[sqlite-function]: https://sqlite.org/appfunc.html
[sqlite-value]: https://www.sqlite.org/c3ref/value.html
[lv2]: https://lv2plug.in/c/html/group__lv2core.html
[plugin-api]: ../include/stream_pipeline/plugin.h
[java-optional]: https://docs.oracle.com/en/java/javase/21/docs/api/java.base/java/util/Optional.html#stream()
[java-stream]: https://docs.oracle.com/en/java/javase/21/docs/api/java.base/java/util/stream/Stream.html
[haskell-maybe]: https://www.haskell.org/onlinereport/haskell2010/haskellch21.html
[haskell-lists]: https://www.haskell.org/onlinereport/haskell2010/haskellch3.html#x8-420003.11
[python-comprehensions]: https://docs.python.org/3/reference/expressions.html#comprehensions
[python-generators]: https://docs.python.org/3/reference/expressions.html#generator-expressions
[haskell-declarations]: https://www.haskell.org/onlinereport/haskell2010/haskellch4.html
[haskell-io]: https://www.haskell.org/onlinereport/haskell2010/haskellch7.html
[maranget]: https://www.cambridge.org/core/journals/journal-of-functional-programming/article/warnings-for-pattern-matching/3165B75113781E2431E3856972940347
[lean]: https://lean-lang.org/doc/reference/latest/Definitions/Recursive-Definitions/
[scheme]: https://people.csail.mit.edu/jaffer/r5rs/Proper-tail-recursion.html
[applicative]: https://www.staff.city.ac.uk/~ross/papers/Applicative.html
[libxml]: https://gnome.pages.gitlab.gnome.org/libxml2/html/parser_8h.html
