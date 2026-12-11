Feature: Run a typed stream pipeline
  Scenario: Translate a synthetic file into independently decoded C and D datagrams
    Then the "file" pipeline check succeeds

  Scenario: Repeated CoT UIDs produce independently correlated UDP events
    Then the "udp" pipeline check succeeds

  Scenario: Match outcomes and tail-call named pipelines in a typed CoT to VMF project
    Then the "named-pipelines" pipeline check succeeds

  Scenario: Author a nested VMF layout or bind an equivalent schema literal
    Then the "vmf-layouts" pipeline check succeeds

  Scenario: Encode explicit VMF defaults and reject missing active fields
    Then the "vmf-message" pipeline check succeeds

  Scenario: Two VMF messages reuse a shared buffer sized for one packet
    Then the "vmf-shared-buffer" pipeline check succeeds

  Scenario: Resolve routine and explicit precedence on VMF C and D wire headers
    Then the "vmf-precedence" pipeline check succeeds

  Scenario: Encode a D-only recurrence and reject dormant assignments
    Then the "vmf-controls" pipeline check succeeds

  Scenario: Inspect VMF headers and select native fields in a multi-message PDU
    Then the "vmf-typed-decode" pipeline check succeeds

  Scenario: Join an IPv4 multicast group and deliver a single message
    Then the "multicast" pipeline check succeeds

  Scenario: Send an IPv4 multicast datagram through a selected local interface
    Then the "multicast-output" pipeline check succeeds

  Scenario: Ingest XML through the embedded Gateway TLS client
    Then the "tak-xml" pipeline check succeeds

  Scenario: Ingest Protobuf through the embedded Gateway TLS client
    Then the "tak-protobuf" pipeline check succeeds

  Scenario: Ingest CoT over TLS using a loopback hostname
    Then the "tak-named" pipeline check succeeds

  Scenario: Ingest coalesced TLS messages and an XML event larger than a UDP datagram
    Then the "tak-multiple" pipeline check succeeds

  Scenario: Discover the same types and run JSON through static and shared modules
    Then the "plugins" pipeline check succeeds

  Scenario: Discover XML and TAK cards through explicitly loaded modules
    Then the "transport-modules" pipeline check succeeds

  Scenario: Discover and validate VMF cards after loading the VMF module
    Then the "vmf-module" pipeline check succeeds

  Scenario: Expand nested JSON arrays under a bounded event queue
    Then the "json-child-events" pipeline check succeeds

  Scenario: Unpack a nested tuple and reject a disconnected member before running
    Then the "nested-tuples" pipeline check succeeds

  Scenario: Process present readings from an exact list in order, including zero
    Then the "optional-readings" pipeline check succeeds

  Scenario: Carry each queued number through a named chain of scalar transforms
    Then the "transform-lifetimes" pipeline check succeeds

  Scenario: Split a bill after applying a delivery fee and a discount
    Then the "arithmetic" pipeline check succeeds

  Scenario: Read a variable-size file and process JSON with a shared byte buffer
    Then the "buffered-json" pipeline check succeeds

  Scenario: A C11 host pumps events through a statically registered producer and shared JSON actions
    Then the "runtime" pipeline check succeeds

  Scenario: Subscribe to finite snapshots of simulated Lattice entities
    Then the "lattice-snapshot" pipeline check succeeds

  Scenario: Read sibling Lattice fields in one event and iterate selected messages in order
    Then the "lattice-components" pipeline check succeeds

  Scenario: Read map keys and carry each key through nested iteration of its scalar values
    Then the "lattice-power" pipeline check succeeds

  Scenario: Reconnect a live Lattice stream and receive entity changes alongside UDP
    Then the "lattice-live" pipeline check succeeds

  Scenario: Report Lattice authentication failure without exposing credentials
    Then the "lattice-auth" pipeline check succeeds

  Scenario: Copy a complete large Lattice field within the shared byte budget
    Then the "lattice-oversize" pipeline check succeeds

  Scenario: Read selected Lattice fields in an update containing unknown wire fields
    Then the "lattice-unknown" pipeline check succeeds

  Scenario: Distinguish messages from separate Lattice source cards
    Then the "lattice-dual" pipeline check succeeds

  Scenario: Repeatedly cancel and unload a Lattice source in one host process
    Then the "lattice-lifecycle" pipeline check succeeds
