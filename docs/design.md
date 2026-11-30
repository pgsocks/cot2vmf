# Design

## Card editor research

Power Automate separates the flow canvas from the configuration pane for the
selected action. Its parameter picker exposes outputs from other actions and
uses the parameter type to filter available dynamic content. Stream Pipeline
uses the same interaction model for choosing a connection or typed literal
in the inspector. The server catalog supplies both the forms and the type
rules, so static and shared actions appear through the same workflow.
[Microsoft cloud flows designer][designer] · [Microsoft dynamic content picker][picker]

qpwgraph displays PipeWire nodes with named ports and links that operators can
inspect and change. PipeWire represents a link as a relationship between ports.
The editor places cards in dependency order and draws connections between their
specific ports. A selected input also names its upstream output, which remains
readable when the graph scrolls. The inspector's picker changes the connection.
[qpwgraph manual][qpwgraph] · [PipeWire graph scheduling][pipewire]

Power Automate exposes successful, skipped, and failed predecessors in run
history and run-after settings. The prototype records these distinctions as
value, absence, and error. An error blocks dependents. Unaffected branches can
complete, and optional inputs can consume an absent value. These rules are
part of the saved flow format and have no per-card run-after policy.
[Microsoft error handling][run-after]

## Module registration research

GStreamer invokes a plug-in initializer that registers its elements. Static
plug-ins can supply the same registration callback as dynamically loaded
plug-ins. Its pad templates describe input and output capabilities up front.
The prototype similarly registers a group of immutable action descriptors
through one entry point. Each descriptor declares named inputs, named
outputs, typed settings, and per-instance callbacks. The runner can therefore
build the catalog and validate a whole graph before creating external
resources. [GStreamer plug-in initialization][gst-plugin] ·
[GStreamer static registration][gst-static] · [GStreamer pad templates][gst-pads]

SQLite loadable extensions use one entry point and can also be linked
statically, with distinct static entry point names. An extension registers
functions through a host API and provides callback state with a destructor.
The JSON plug-in uses one registration implementation with different link
symbols for the two build forms. It registers parse, select, and serialize
as independent actions. The runner supplies registration through a
versioned C function table and keeps descriptors alive until all card states
are destroyed. [SQLite loadable extensions][sqlite-extension] ·
[SQLite application-defined functions][sqlite-function]

LV2 exposes an indexed list of descriptors in one shared library and separates
descriptor lifetime from the instantiate, connect-port, run, and cleanup
callbacks. A runner action likewise owns a state instance per card. The
pipeline works on complete messages. The host lends input spans during a
callback and copies each output immediately, so ownership stays local to
the allocator that created it. [LV2 core ABI][lv2]

## Runtime

Validation resolves names, types, indexed input slots, and topology. It runs
pure startup callbacks for constants and layouts and prepares card state,
including compiled XPath expressions and VMF schemas. The open phase acquires
I/O after successful validation. Source cards are polled in round-robin order.
Each complete result receives a monotonically increasing internal ID within
the run. The scheduler traverses the DAG once per event. All predecessors
therefore settle before a card runs. The event starts with other sources
absent and event-local intermediate results are discarded before the next
poll. Startup values are retained across events.

JSON-backed spans keep primitive, array, and structured values inspectable at
the ABI boundary. The runner saves exact integers and exact bit counts. This
adds copying and parsing cost for a single-event prototype. The browser
preserves large integer tokens on import and export.

TAK server ingress embeds Gateway revision `534e225` as a client of the
configured TAK server. Gateway owns TLS session framing and CoT
normalization. All CoT consumers use its CoT pin, `a216ae3`. Gateway sends
complete XML documents through an ephemeral UDP handoff bound to loopback.
The handoff uses standard UDP datagram size limits. The runner's UDP and file
adapters use complete records. TCP, named pipe cards, and nested loop graphs
are outside this prototype.

XML source text is parsed without network access, external resources, or DTDs.
The pinned libxml2 uses a per-parser deny-all resource loader. Builds with
older system libxml2 use a process-wide deny-all entity loader.
The XPath action compiles one configured expression at startup and returns
the string value of the result or an absent value for an empty node set.
[libxml2 parser API][libxml]

The VMF Layout card translates ordered card settings to one profile-independent
schema document. VMF compiles and validates it for C and D. Assembly verifies
field keys, typed values, and occurrence paths. The independent encoders use
the same assembly and resolve edition-specific wire identities with the VMF
authoring API. Its decoder walks the native field and repeat events to recover
the complete typed values.

[designer]: https://learn.microsoft.com/power-automate/flows-designer
[picker]: https://learn.microsoft.com/en-us/troubleshoot/power-platform/power-automate/flow-creation/dynamic-content-picker-missing-dynamic-content-from-previous-steps
[qpwgraph]: https://github.com/rncbc/qpwgraph/blob/main/docs/qpwgraph-user_manual.md
[pipewire]: https://docs.pipewire.org/page_scheduling.html
[run-after]: https://learn.microsoft.com/en-us/power-automate/guidance/coding-guidelines/error-handling
[gst-plugin]: https://gstreamer.freedesktop.org/documentation/plugin-development/basics/boiler.html
[gst-static]: https://gstreamer.freedesktop.org/documentation/application-development/appendix/compiling.html
[gst-pads]: https://gstreamer.freedesktop.org/documentation/plugin-development/basics/pads.html
[sqlite-extension]: https://www.sqlite.org/loadext.html
[sqlite-function]: https://sqlite.org/appfunc.html
[lv2]: https://lv2plug.in/c/html/group__lv2core.html
[libxml]: https://gnome.pages.gitlab.gnome.org/libxml2/html/parser_8h.html
