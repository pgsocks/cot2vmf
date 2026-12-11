"""Synthetic transport and integration checks used by the Cucumber steps."""

from contextlib import contextmanager
import errno
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
from tempfile import TemporaryDirectory, TemporaryFile
import time

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "examples" / "synthetic.xml"
SYNTHETIC = ROOT / "examples" / "synthetic.flow.json"
SYNTHETIC_V3 = ROOT / "examples" / "synthetic-v3.flow.json"
TIMEOUT = 8
HOST = "127.0.0.1"


def output(node, port):
    return {"node": node, "output": port}


def card(id_, action, settings=None, **inputs):
    result = {"id": id_, "action": action}
    if settings:
        result["settings"] = settings
    if inputs:
        result["inputs"] = inputs
    return result


def flow_file(root, nodes, name="flow.json", *, native=False):
    target = root / name
    flow = ({"format": "stream-pipeline/3", "entry": {"name": "main", "nodes": nodes},
             "records": {}, "pipelines": {}} if native else
            {"format": "stream-pipeline/1", "nodes": nodes})
    target.write_text(json.dumps(flow))
    return target


def run(runner, *args):
    return subprocess.run([runner, *args], cwd=ROOT, check=True,
                          text=True, capture_output=True, timeout=TIMEOUT).stdout


def logged(out):
    return [json.loads(line) for line in out.splitlines()]


@contextmanager
def running(runner, *args, env=None, stdout=subprocess.PIPE):
    with subprocess.Popen([runner, *args], cwd=ROOT, env=env,
                          text=True, stdout=stdout,
                          stderr=subprocess.PIPE) as proc:
        try:
            yield proc
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.communicate(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()


def active(runner, *args, options=()):
    return running(runner, *options, "run", *args)


def complete(proc):
    out, err = proc.communicate(timeout=TIMEOUT)
    if proc.returncode:
        raise AssertionError(f"runner exited {proc.returncode}: {err}\n{out}")
    return logged(out)


def complete_file(proc, output):
    _, err = proc.communicate(timeout=TIMEOUT)
    output.seek(0)
    text = output.read()
    if proc.returncode:
        raise AssertionError(f"runner exited {proc.returncode}: {err}\n{text}")
    return logged(text)


def bound_udp(host=HOST):
    conn = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    conn.settimeout(TIMEOUT)
    conn.bind((host, 0))
    return conn


def wait_udp(proc, host, port):
    deadline = time.monotonic() + TIMEOUT
    while proc.poll() is None and time.monotonic() < deadline:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            try:
                probe.bind((host, port))
            except OSError as error:
                if error.errno == errno.EADDRINUSE:
                    return
                raise
        time.sleep(0.01)
    out, err = proc.communicate(timeout=1)
    raise AssertionError(f"no UDP listener on {host}:{port}\n{err}\n{out}")


def udp_send(conn, data, port):
    conn.sendto(data, (HOST, port))


def decoded(runner, root, layout, profile, bytes_):
    modules = module_options(runner, "vmf")
    encoded = root / f"vmf-{profile}.bin"
    report = root / f"decoded-{profile}.json"
    encoded.write_bytes(bytes_)
    path = flow_file(root, [
        layout, card("read", "file.read", {"path": str(encoded), "max_bytes": encoded.stat().st_size}),
        card("decode", "vmf.decode", {"profile": profile, "max_json_bytes": 4096, "max_working_bytes": 2097152},
             layout=output(layout["id"], "layout"), data=output("read", "data")),
        card("serialize", "json.serialize", value=output("decode", "value")),
        card("octets", "core.cast", {"type": "octets"}, value=output("serialize", "text")),
        card("report", "file.write", {"path": str(report)}, data=output("octets", "value")),
    ], f"decoder-{profile}.json")
    run(runner, *modules, "run", path)
    return json.loads(report.read_text())


def verify_pdu(runner, root, layout, profile, packet, code=17, note=None):
    values = decoded(runner, root, layout, profile, packet)
    assert values["identity"] == {"area": 1, "number": 1, "umf": 2,
                                  "version": 8 if profile == "C" else 7}, values
    actual = {(f["key"], tuple(f["occurrence"])): f["value"]
              for f in values["fields"]}
    expected = {("code", ()): code, ("count", ()): 2,
                ("sample", (0,)): 13, ("sample", (1,)): 21,
                ("mask", ()): {"hex": "15", "count": 5}, ("tag", ()): "abba"}
    if note:
        expected[("note", ())] = note
    assert expected == actual, actual


def set_output_ports(nodes, sink_c, sink_d):
    for node in nodes:
        if node["id"] in ("send-c", "send-d"):
            socket_ = sink_c if node["id"] == "send-c" else sink_d
            node["settings"]["port"] = socket_.getsockname()[1]


def module_options(runner, *modules):
    directory = Path(runner).parent
    return tuple(arg for module in modules
                 for arg in ("--module", directory / f"stream_{module}.so"))


def translate(runner, root, udp=False):
    modules = module_options(runner, "xml", "tak", "vmf")
    with bound_udp() as sink_c, bound_udp() as sink_d, bound_udp() as sender:
        nodes = json.loads(SYNTHETIC.read_text())["nodes"]
        set_output_ports(nodes, sink_c, sink_d)
        layout = next(n for n in nodes if n["id"] == "layout")
        if udp:
            with bound_udp() as reservation:
                port = reservation.getsockname()[1]
            nodes[0] = card("source", "udp.receive", {"address": HOST, "port": port})
            path = flow_file(root, nodes)
            with active(runner, path, "--events", "2", options=modules) as proc:
                wait_udp(proc, HOST, port)
                first = FIXTURE.read_bytes()
                udp_send(sender, first, port)
                udp_send(sender, first.replace(b'code="17"', b'code="33"')
                         .replace(b'count="2"', b'count="2" note="XYZ"'), port)
                events = complete(proc)
            expected = [(17, None), (33, "XYZ")]
        else:
            path = flow_file(root, nodes)
            events = logged(run(runner, *modules, "run", path))
            expected = [(17, None)]
        for id_, (code, note) in enumerate(expected, 1):
            assert any(row["event"] == id_ and row["node"] == "join" and
                       row["status"] == "ok" for row in events), events
            for profile, sink in [("C", sink_c), ("D", sink_d)]:
                verify_pdu(runner, root, layout, profile, sink.recv(65507), code, note)


def named_pipelines(runner, root):
    modules = module_options(runner, "xml", "tak", "vmf")
    project = json.loads(SYNTHETIC_V3.read_text())
    nodes = project["entry"]["nodes"]
    layout = next(node for node in nodes if node["id"] == "layout")

    with bound_udp() as sink_c, bound_udp() as sink_d, bound_udp() as sender:
        with bound_udp() as reservation:
            port = reservation.getsockname()[1]
        nodes[0] = card("source", "udp.receive", {"address": HOST, "port": port})
        set_output_ports(nodes, sink_c, sink_d)
        path = root / "named-pipelines.json"
        path.write_text(json.dumps(project))
        run(runner, *modules, "validate", path)
        with active(runner, path, "--events", "3", options=modules) as proc:
            wait_udp(proc, HOST, port)
            first = FIXTURE.read_bytes()
            udp_send(sender, first, port)
            udp_send(sender, first.replace(b' code="17"', b""), port)
            udp_send(sender, first.replace(b'code="17"', b'code="invalid"')
                     .replace(b'count="2"', b'count="2" note="XYZ"'), port)
            events = complete(proc)

        assert any(row["event"] == 3 and row.get("pipeline") == "extract_sample" and
                   row["node"] == "code-cast" and row["status"] == "error" and
                   row.get("diagnostic") for row in events), events
        expected = [(17, None), (23, None), (31, "XYZ")]
        for event, (code, note) in enumerate(expected, 1):
            assert any(row["event"] == event and row.get("pipeline") == "main" and
                       row["node"] == "payload" and
                       row["status"] == "ok" for row in events), events
            for profile, sink in [("C", sink_c), ("D", sink_d)]:
                verify_pdu(runner, root, layout, profile, sink.recv(65507), code, note)

    bad = root / "nondecreasing-pipeline.json"
    recursive = project["pipelines"]["last_sample"]["clauses"][1]
    recursive["tailcall"]["inputs"]["items"] = {"var": "items"}
    bad.write_text(json.dumps(project))
    try:
        run(runner, *modules, "validate", bad)
    except subprocess.CalledProcessError as failure:
        assert "must pass the matched tail" in failure.stderr, failure.stderr
    else:
        raise AssertionError("accepted a recursive call with an unchanged array")


def vmf_layouts(runner, root):
    modules = module_options(runner, "vmf")
    elements = [{"optional": [
        {"repeat": {"count": 2, "body": [
            {"key": "present", "type": "bool"},
            {"key": "reading", "type": "twos_complement", "number_of_bits": 7},
        ]}},
    ]}]
    message = {"message_number": "K01.1", "subtype": 0, "elements": elements}
    standard = "MIL-STD-6017B"
    layout = card("layout", "vmf.layout", {**message, "message_standard": standard})
    literal = card("layout", "core.constant", {"type": "layout"}, value={
        "type": "layout",
        "value": {"format": "vmf-schema/1", "message_standard": standard,
                  "messages": [message]},
    })
    fields = [
        ("present", 0, "bool", True),
        ("reading", 0, "i64", -12),
        ("present", 1, "bool", False),
        ("reading", 1, "i64", 31),
    ]
    assignments = [
        card(f"field-{i}", f"vmf.field.{type_}", {"key": key, "occurrence": [index]},
             value={"type": type_, "value": value})
        for i, (key, index, type_, value) in enumerate(fields)
    ]
    join = card("join", "array.make", {"type": "optional<field>"}, **{
        f"item.{i}": output(field["id"], "field")
        for i, field in enumerate(assignments)
    })
    for profile, version in [("C", 8), ("D", 7)]:
        packets = []
        for kind, producer, port in [("authored", layout, "layout"),
                                     ("literal", literal, "value")]:
            target = root / f"{kind}-{profile}.bin"
            layout_ref = output("layout", port)
            flow = flow_file(root, [
                card("read", "file.read", {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}),
                producer, *assignments, join,
                card("assemble", "vmf.payload", {"max_working_bytes": 65536}, layout=layout_ref, fields=output("join", "array")),
                card("encode", f"vmf.encode-{profile.lower()}", {"max_encoded_bytes": 1024, "max_working_bytes": 2097152}, layout=layout_ref,
                     payload=output("assemble", "payload")),
                card("write", "file.write", {"path": str(target)}, data=output("encode", "data")),
            ])
            run(runner, *modules, "run", flow)
            packets.append(target.read_bytes())
        assert packets[0] == packets[1], profile
        report = decoded(runner, root, layout, profile, packets[0])
        assert report["identity"] == {"area": 1, "number": 1, "umf": 2,
                                      "version": version, "subtype": 0}, report
        assert report["fields"] == [
            {"key": key, "occurrence": [index], "type": type_, "value": value}
            for key, index, type_, value in fields
        ], report

    other = card("other", "vmf.layout",
                 {**layout["settings"], "message_number": "K01.2"})
    target = root / "rebound.bin"
    encoder = card("encode", "vmf.encode-c", {"max_encoded_bytes": 1024, "max_working_bytes": 2097152}, layout=output("other", "layout"),
                   payload=output("assemble", "payload"))
    nodes = [
        card("read", "file.read", {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}), layout, other,
        *assignments, join,
        card("assemble", "vmf.payload", {"max_working_bytes": 65536}, layout=output("layout", "layout"),
             fields=output("join", "array")),
        encoder,
        card("write", "file.write", {"path": str(target)}, data=output("encode", "data")),
    ]
    result = subprocess.run([runner, *modules, "run", flow_file(root, nodes)],
                            cwd=ROOT, text=True, capture_output=True, timeout=TIMEOUT)
    assert "explicit layout rebinding" in result.stdout and not target.exists(), result

    nodes.append(card("rebind", "vmf.rebind", {"max_working_bytes": 65536}, layout=output("other", "layout"),
                      payload=output("assemble", "payload")))
    encoder["inputs"]["payload"] = output("rebind", "payload")
    run(runner, *modules, "run", flow_file(root, nodes))
    report = decoded(runner, root, other, "C", target.read_bytes())
    assert report["identity"]["number"] == 2, report


def vmf_message(runner, root):
    modules = module_options(runner, "vmf")

    def literal(type_, value):
        return {"type": type_, "value": value}

    def exercise(elements, mappings, fields, profiles, constants=(), suffix=None):
        settings = {"message_number": "K01.1",
                    "message_standard": "MIL-STD-6017B", "elements": elements}
        message = card("message", "vmf.message",
                       {**settings, "max_working_bytes": 65536})
        message["subcards"] = mappings
        layout = card("schema", "vmf.layout", settings)
        for profile in profiles:
            packet = root / f"message-{profile}.bin"
            flow = flow_file(root, [
                card("read", "file.read",
                     {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}),
                *constants, message,
                card("encode", f"vmf.encode-{profile.lower()}",
                     {"max_encoded_bytes": 1024, "max_working_bytes": 2097152},
                     payload=output("message", "payload")),
                card("write", "file.write", {"path": str(packet)},
                     data=output("encode", "data")),
            ], native=True)
            run(runner, *modules, "validate", flow)
            events = logged(run(runner, *modules, "run", flow))
            assert any(row["node"] == "message" and row["status"] == "ok"
                       for row in events), events
            wire = packet.read_bytes()
            if suffix:
                assert wire.endswith(suffix), wire.hex()
            report = decoded(runner, root, layout, profile, wire)
            assert report["fields"] == fields, report
        return flow

    constants = exercise(
        [{"key": "code", "number_of_bits": 5},
         {"key": "value", "number_of_bits": 13}],
        [card(key, "vmf.field.u64", {"key": key},
              value=output(f"constant-{key}", "value"))
         for key in ("code", "value")],
        [{"key": key, "occurrence": [], "type": "u64", "value": value}
         for key, value in (("code", 0), ("value", 4660))],
        ("C", "D"),
        [card(f"constant-{key}", "core.constant", {"type": "u64"},
              value=literal("u64", value))
         for key, value in (("code", 0), ("value", 4660))],
        bytes.fromhex("804602"),
    )
    project = json.loads(constants.read_text())
    message = next(node for node in project["entry"]["nodes"]
                   if node["id"] == "message")
    message["subcards"][0].pop("inputs")
    packet = root / "message-D.bin"
    packet.unlink()
    constants.write_text(json.dumps(project))
    missing = subprocess.run([runner, *modules, "run", constants],
                             cwd=ROOT, text=True, capture_output=True,
                             timeout=TIMEOUT)
    assert (missing.returncode and "length_required at code" in missing.stdout
            and not packet.exists()), missing

    nested = exercise(
        [{"key": "details", "optional": [
            {"key": "samples", "recurrence": {"maximum": 3, "body":
                {"key": "reading", "number_of_bits": 6}}},
        ]}],
        [
            card("presence", "vmf.group-presence", {"key": "details"},
                 value=literal("bool", True)),
            card("count", "vmf.repeat-count", {"key": "samples"},
                 value=literal("u64", 3)),
            card("batch", "vmf.fields.u64", {"key": "reading", "max_items": 2},
                 values=literal("u64[2]", [7, 25]),
                 occurrences=literal("u64[1][2]", [[0], [1]])),
            card("third", "vmf.field.u64", {"key": "reading", "occurrence": [2]},
                 value=literal("u64", 33)),
        ],
        [{"key": "reading", "occurrence": [index], "type": "u64", "value": value}
         for index, value in enumerate((7, 25, 33))],
        ("D",),
    )
    limited = json.loads(nested.read_text())
    limited["entry"]["nodes"][1]["settings"]["max_working_bytes"] = 1
    nested.write_text(json.dumps(limited))
    failed = subprocess.run([runner, *modules, "run", nested],
                            cwd=ROOT, text=True, capture_output=True,
                            timeout=TIMEOUT)
    assert failed.returncode and "VMF" in (failed.stdout + failed.stderr), failed


def vmf_shared_buffer(runner, root):
    modules = module_options(runner, "vmf")
    readings = [3, 7]
    settings = {"message_number": "K01.1", "message_standard": "MIL-STD-6017B",
                "elements": [{"key": "sample", "number_of_bits": 5}]}
    message = card("message", "vmf.message", {**settings, "max_working_bytes": 65536})
    message["subcards"] = [card("sample", "vmf.field.u64", {"key": "sample"},
                                value=output("item", "second"))]
    with bound_udp() as sink:
        path = flow_file(root, [
            card("trigger", "file.read", {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}),
            card("items", "array.each", array={"type": "u64[2]", "value": readings}),
            card("item", "tuple.unpack2", tuple=output("items", "value")), message,
            card("encode", "vmf.encode-c", {"max_working_bytes": 2097152},
                 payload=output("message", "payload")),
            card("send", "udp.send", {"address": HOST, "port": sink.getsockname()[1]},
                 data=output("encode", "data")),
        ], native=True)
        project = json.loads(path.read_text())

        def send(budget):
            project["buffer_pool_bytes"] = budget
            path.write_text(json.dumps(project))
            rows = logged(run(runner, *modules, "run", path))
            assert sum(row["node"] == "send" and row["status"] == "ok" for row in rows) == 2, rows
            return [sink.recv(1024) for _ in readings]

        packets = send(1024)
        assert len(packets[0]) == len(packets[1])
        assert send(len(packets[0])) == packets
        schema = card("layout", "vmf.layout", settings)
        for packet, reading in zip(packets, readings):
            fields = decoded(runner, root, schema, "C", packet)["fields"]
            assert fields == [{"key": "sample", "occurrence": [], "type": "u64", "value": reading}]


def vmf_controls(runner, root):
    modules = module_options(runner, "vmf")

    def literal(type_, value):
        return {"type": type_, "value": value}

    layout = card("layout", "vmf.layout", {
        "message_number": "K01.1", "message_standard": "MIL-STD-6017D",
        "elements": [
            {"key": "samples", "recurrence": {"maximum": 4,
                "body": {"key": "reading", "number_of_bits": 6}}},
            {"key": "details", "optional": [
                {"key": "note", "number_of_bits": 8},
                {"key": "extras", "recurrence": {"maximum": 4,
                    "body": {"key": "extra", "number_of_bits": 8}}},
            ]},
        ],
    })
    ref = output("layout", "layout")
    packet = root / "packet.bin"
    encoder = card("encode", "vmf.encode-d", {"max_encoded_bytes": 1024, "max_working_bytes": 2097152}, layout=ref,
                   payload=output("payload", "payload"),
                   header=output("header", "header"))
    nodes = [
        card("read", "file.read", {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}), layout,
        card("batch", "vmf.fields.u64", {"key": "reading", "max_items": 3},
             values=literal("u64[]", [7, 25]),
             occurrences=literal("u64[][]", [[0], [1]])),
        card("count", "vmf.repeat-count", {"key": "samples"},
             value=literal("u64", 2)),
        card("presence", "vmf.group-presence", {"key": "details"},
             value=literal("bool", False)),
        card("controls", "array.make", {"type": "optional<vmf.control>"}, **{
            "item.0": output("count", "control"),
            "item.1": output("presence", "control"),
        }),
        card("payload", "vmf.payload", {"max_working_bytes": 65536}, layout=ref,
             field_array=output("batch", "fields"),
             controls=output("controls", "array")),
        card("header", "vmf.header", {"precedence": "priority",
                                      "originator": 472, "recipients": [473]}),
        encoder,
        card("save", "file.write", {"path": str(packet)},
             data=output("encode", "data")),
    ]
    path = flow_file(root, nodes)
    run(runner, *modules, "validate", path)
    run(runner, *modules, "run", path)
    actual = decoded(runner, root, layout, "D", packet.read_bytes())
    assert actual["fields"] == [
        {"key": "reading", "occurrence": [i], "type": "u64", "value": value}
        for i, value in enumerate((7, 25))
    ], actual

    batch = next(node for node in nodes if node["id"] == "batch")
    batch["settings"]["max_items"] = 1
    limited = subprocess.run([runner, *modules, "run", flow_file(root, nodes)],
                             cwd=ROOT, text=True, capture_output=True,
                             timeout=TIMEOUT)
    assert limited.returncode and "max_items" in limited.stdout, limited
    batch["settings"]["max_items"] = 3

    empty = flow_file(root, [
        card("read", "file.read", {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}),
        card("empty", "vmf.fields.u64", {"key": "reading", "max_items": 0},
             values=literal("u64[]", []), occurrences=literal("u64[][]", [])),
    ])
    assert any(row["node"] == "empty" and row["status"] == "ok"
               for row in logged(run(runner, *modules, "run", empty)))

    for setting in ("max_encoded_bytes", "max_working_bytes"):
        saved = encoder["settings"][setting]
        encoder["settings"][setting] = 1
        limited = subprocess.run([runner, *modules, "run", flow_file(root, nodes)],
                                 cwd=ROOT, text=True, capture_output=True,
                                 timeout=TIMEOUT)
        assert limited.returncode and "limit" in (limited.stdout + limited.stderr), limited
        encoder["settings"][setting] = saved

    packet.unlink()
    batch["inputs"]["values"]["value"].append(33)
    batch["inputs"]["occurrences"]["value"].append([2])
    failure = subprocess.run([runner, *modules, "run", flow_file(root, nodes)],
                             cwd=ROOT, text=True, capture_output=True, timeout=TIMEOUT)
    assert (failure.returncode and "unused VMF field" in failure.stdout
            and not packet.exists()), failure
    batch["inputs"]["values"]["value"].pop()
    batch["inputs"]["occurrences"]["value"].pop()

    controls = next(node for node in nodes if node["id"] == "controls")
    controls["inputs"]["item.2"] = output("extra-count", "control")
    nodes.append(card("extra-count", "vmf.repeat-count", {"key": "extras"},
                      value=literal("u64", 1)))
    failure = subprocess.run([runner, *modules, "run", flow_file(root, nodes)],
                             cwd=ROOT, text=True, capture_output=True, timeout=TIMEOUT)
    assert (failure.returncode and "unused VMF control" in failure.stdout
            and not packet.exists()), failure
    nodes.pop()
    del controls["inputs"]["item.2"]

    # A literal is checked at compile time when its field has a startup layout.
    nodes.append(card("bad", "vmf.field.u64", {"key": "note"},
                      layout=ref, value=literal("u64", 256)))
    failure = subprocess.run([runner, *modules, "validate", flow_file(root, nodes)],
                             cwd=ROOT, text=True, capture_output=True,
                             timeout=TIMEOUT)
    assert failure.returncode and "VMF field note" in failure.stderr, failure

    # A typed card can be checked even when its source will emit at runtime.
    nodes.pop()
    nodes.append(card("bad-type", "vmf.field.octets", {"key": "note"},
                      layout=ref, value=output("read", "data")))
    failure = subprocess.run([runner, *modules, "validate", flow_file(root, nodes)],
                             cwd=ROOT, text=True, capture_output=True,
                             timeout=TIMEOUT)
    assert (failure.returncode and
            "VMF field note expects u64" in failure.stderr), failure


def vmf_header_flow(root, settings):
    nodes = json.loads(SYNTHETIC.read_text())["nodes"]
    targets = {}
    for node in nodes:
        if node["id"] in ("send-c", "send-d"):
            profile = node["id"][-1].upper()
            targets[profile] = root / f"header-{profile}.bin"
            node["action"] = "file.write"
            node["settings"] = {"path": str(targets[profile])}
        if settings and node["action"] in ("vmf.encode-c", "vmf.encode-d"):
            node["inputs"]["header"] = output("header", "header")
    if settings:
        nodes.append(card("header", "vmf.header", settings))
    return flow_file(root, nodes), targets


def vmf_precedence(runner, root):
    modules = module_options(runner, "xml", "tak", "vmf")
    for chosen, expected in [
        (None, {"C": 7, "D": 0}),
        ({"precedence": "priority"}, {"C": 6, "D": 1}),
        ({"raw_precedence": 4}, {"C": 4, "D": 4}),
    ]:
        flow, targets = vmf_header_flow(root, chosen)
        run(runner, *modules, "run", flow)

        # Independent Table I offsets for these compact, single-body headers.
        # No addresses, no file name, and no subtype. HeaderSize, MessageSize,
        # the message standard, and identification are present.
        for profile, (version, position) in {"C": (2, 73), "D": (3, 78)}.items():
            packet = targets[profile].read_bytes()
            assert packet[0] & 0xf == version, packet.hex()
            bits = int.from_bytes(packet, "little")
            assert (bits >> position) & 7 == expected[profile], (
                profile, chosen, packet.hex())
            targets[profile].unlink()

    settings = {"originator": 473, "machine_ack": True}
    with_dtg = {**settings, "originator_dtg": [26, 7, 16, 15, 24, 51]}
    flow, targets = vmf_header_flow(root, with_dtg)
    run(runner, *modules, "run", flow)
    for profile, position in {"C": 105, "D": 110}.items():
        packet = targets[profile].read_bytes()
        bits = int.from_bytes(packet, "little")
        # The originator URN group adds 26 bits. The DTG group follows
        # precedence, classification and the omitted markings.
        assert (bits >> position) & 1, packet.hex()
        position += 1
        for width, expected in zip((7, 4, 5, 5, 6, 6),
                                   with_dtg["originator_dtg"]):
            assert (bits >> position) & ((1 << width) - 1) == expected
            position += width
        # Omitted DTG extension and perishability, then request flag and bits.
        assert (bits >> position) & 0b111111 == 0b001100, packet.hex()
        targets[profile].unlink()

    flow, targets = vmf_header_flow(root, settings)
    result = subprocess.run([runner, *modules, "validate", flow], cwd=ROOT,
                            text=True, capture_output=True, timeout=TIMEOUT)
    assert result.returncode and "VMF" in result.stderr, result

    modules = module_options(runner, "vmf")
    for profile in ("C", "D"):
        response = targets[profile]
        report = root / "response.json"
        layout = card("layout", "vmf.layout", {
            "message_number": "K01.1", "message_standard": "MIL-STD-6017B",
            "elements": [],
        })
        flow = flow_file(root, [
            card("read", "file.read", {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}),
            layout,
            card("header", "vmf.header", {"originator": 472,
                 "recipients": [473], "response": {"code": 1,
                     "acknowledged": [26, 7, 16, 3, 4, 5]}}),
            card("encode", f"vmf.encode-{profile.lower()}", {"max_encoded_bytes": 1024, "max_working_bytes": 2097152},
                 layout=output("layout", "layout"), header=output("header", "header")),
            card("write", "file.write", {"path": str(response)}, data=output("encode", "data")),
        ])
        run(runner, *modules, "run", flow)
        flow = flow_file(root, [
            card("read", "file.read", {"path": str(response), "max_bytes": response.stat().st_size}),
            card("inspect", "vmf.inspect-envelope", {"profile": profile, "max_working_bytes": 2097152},
                 data=output("read", "data")),
            card("report", "vmf.report", {"max_json_bytes": 4096}, pdu=output("inspect", "pdu")),
            card("json", "json.serialize", value=output("report", "value")),
            card("octets", "core.cast", {"type": "octets"}, value=output("json", "text")),
            card("write", "file.write", {"path": str(report)}, data=output("octets", "value")),
        ])
        run(runner, *modules, "run", flow)
        actual = json.loads(report.read_text())
        assert actual["header_octets"] == response.stat().st_size, actual
        assert actual["originator"] == 472 and actual["recipients"] == [473], actual
        assert actual["messages"][0]["has_body"] is False, actual
        assert actual["messages"][0]["receipt_compliance"] == 1, actual

    # Names and response text live inside the pointer-free startup header.
    response = root / "named-response.bin"
    report = root / "named-response.json"
    layout = card("layout", "vmf.layout", {"message_number": "K01.1",
                  "message_standard": "MIL-STD-6017B", "elements": []})
    flow = flow_file(root, [
        card("read", "file.read", {"path": str(FIXTURE), "max_bytes": FIXTURE.stat().st_size}),
        layout, card("header", "vmf.header", {"originator": "ALPHA",
            "recipients": ["BRAVO"], "information_addressees": ["CHARLIE"],
            "response": {"code": 1, "acknowledged": [26, 7, 16, 3, 4, 5],
                         "amplification": "ACK"}}),
        card("encode", "vmf.encode-c", {"max_encoded_bytes": 1024,
             "max_working_bytes": 2097152},
             layout=output("layout", "layout"), header=output("header", "header")),
        card("write", "file.write", {"path": str(response)}, data=output("encode", "data")),
    ])
    run(runner, *modules, "run", flow)
    flow = flow_file(root, [
        card("read", "file.read", {"path": str(response), "max_bytes": response.stat().st_size}),
        card("inspect", "vmf.inspect-envelope", {"profile": "C", "max_working_bytes": 2097152},
             data=output("read", "data")),
        card("report", "vmf.report", {"max_json_bytes": 4096}, pdu=output("inspect", "pdu")),
        card("json", "json.serialize", value=output("report", "value")),
        card("octets", "core.cast", {"type": "octets"}, value=output("json", "text")),
        card("save", "file.write", {"path": str(report)}, data=output("octets", "value")),
    ])
    run(runner, *modules, "run", flow)
    actual = json.loads(report.read_text())
    assert actual["originator"] == "ALPHA" and actual["recipients"] == ["BRAVO"], actual
    assert actual["information_addressees"] == ["CHARLIE"], actual


def vmf_typed_decode(runner, root):
    modules = module_options(runner, "vmf")
    packet = root / "typed-packet.bin"
    value = root / "typed-value.txt"
    report = root / "typed-report.json"
    data = output("read", "data")
    read = card("read", "file.read", {"path": str(packet), "max_bytes": 25})
    # Independent minimal C envelope, two one-octet K01 bodies.
    original = bytes.fromhex("022d004a1801f1ff01008003206108c4ff0700000e005a77")
    packet.write_bytes(original)
    layouts = [
        {"format": "vmf-schema/1", "standard_version": 0, "messages": [
            {"message_number": f"K01.{number}",
             "elements": [{"key": "reading", "number_of_bits": 8}]}]}
        for number in (1, 2)
    ]
    decode = card("decode", "vmf.decode-pdu", {"profile": "C", "max_working_bytes": 2097152},
                  data=data, layouts={"type": "layout[]", "value": layouts})
    nodes = [read, decode,
        card("select", "vmf.select-field",
             {"descriptor": 1, "key": "reading", "type": "u64"},
             pdu=output("decode", "pdu")),
        card("selected", "optional.default", value=output("select", "value"),
             fallback={"type": "u64", "value": 0}),
        card("value-text", "core.cast", {"type": "text"}, value=output("selected", "value")),
        card("value-octets", "core.cast", {"type": "octets"},
             value=output("value-text", "value")),
        card("save-value", "file.write", {"path": str(value)},
             data=output("value-octets", "value")),
    ]

    def report_nodes(source):
        return [
            card("report", "vmf.report", {"max_json_bytes": 4096}, pdu=output(source, "pdu")),
            card("serialize-report", "json.serialize", value=output("report", "value")),
            card("report-octets", "core.cast", {"type": "octets"},
                 value=output("serialize-report", "text")),
            card("save-report", "file.write", {"path": str(report)},
                 data=output("report-octets", "value")),
        ]

    path = flow_file(root, nodes + report_nodes("decode"))
    run(runner, *modules, "run", path)
    assert value.read_text() == "119"
    decoded = json.loads(report.read_text())
    assert decoded["profile"] == "C"
    assert [item["identity"]["number"] for item in decoded["messages"]] == [1, 2]
    assert [item["fields"][0]["value"] for item in decoded["messages"]] == [90, 119]

    # The same one-octet fields interpreted as text must respect the
    # selector's explicitly configured output bound.
    text_layouts = [
        {"format": "vmf-schema/1", "standard_version": 0, "messages": [
            {"message_number": f"K01.{number}",
             "elements": [{"key": "reading", "type": "text",
                           "text_encoding": "ascii_8", "number_of_bits": 8}]}]}
        for number in (1, 2)
    ]
    bounded = [read,
        card("decode", "vmf.decode-pdu", {"profile": "C", "max_working_bytes": 2097152},
             data=data, layouts={"type": "layout[]", "value": text_layouts}),
        card("select", "vmf.select-field", {"descriptor": 1, "key": "reading",
             "type": "text", "max_output_bytes": 0}, pdu=output("decode", "pdu")),
    ]
    limited = subprocess.run([runner, *modules, "run", flow_file(root, bounded)],
                             cwd=ROOT, text=True, capture_output=True, timeout=TIMEOUT)
    assert limited.returncode and "max_output_bytes" in limited.stdout, limited

    packet.write_bytes(original + b"\x00")
    path = flow_file(root, nodes + report_nodes("decode"))
    failure = subprocess.run([runner, *modules, "run", path], cwd=ROOT, text=True,
                             capture_output=True, timeout=TIMEOUT)
    assert f"VMF PDU has trailing input at byte {len(original)}" in failure.stdout, failure

    packet.write_bytes(bytes.fromhex("ef00000015000000"))
    inspect = card("inspect", "vmf.inspect-envelope", {"profile": "D", "max_working_bytes": 2097152}, data=data)
    run(runner, *modules, "run", flow_file(root, [read, inspect] + report_nodes("inspect")))
    decoded = json.loads(report.read_text())
    assert decoded["profile"] == "D" and decoded["wire_version"] == 15
    assert decoded["header_octets"] == 8 and decoded["messages"] == []


def multicast(runner, root):
    group = "239.255.76.81"
    payload = FIXTURE.read_bytes()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF,
                          socket.inet_aton(HOST))
        sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
        for interface in (HOST, "lo"):
            with bound_udp() as reservation:
                port = reservation.getsockname()[1]
            destination = root / f"multicast-{interface}.xml"
            path = flow_file(root, [
                card("multicast", "multicast.receive", {"group": group, "port": port,
                     "interface": interface}),
                card("save", "file.write", {"path": str(destination)},
                     data=output("multicast", "data")),
            ])
            with active(runner, path, "--events", "1") as proc:
                wait_udp(proc, group, port)
                # Binding precedes the membership request, so send until delivered.
                for _ in range(100):
                    sender.sendto(payload, (group, port))
                    if proc.poll() is not None:
                        break
                    time.sleep(.02)
                complete(proc)
            assert destination.read_bytes() == payload, interface


def multicast_output(runner, root):
    group = "239.255.76.82"
    payload = b"multicast output"
    message = root / "message.bin"
    message.write_bytes(payload)
    source = card("read", "file.read", {"path": str(message), "max_bytes": len(payload)})

    def flow(address, port, interface):
        return flow_file(root, [
            source,
            card("send", "udp.send", {"address": address, "port": port,
                 "interface": interface}, data=output("read", "data")),
        ])

    with bound_udp(group) as listener:
        listener.settimeout(TIMEOUT)
        listener.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                            socket.inet_aton(group) + socket.inet_aton(HOST))
        port = listener.getsockname()[1]
        run(runner, "run", flow(group, port, HOST))
        data, (source_address, _) = listener.recvfrom(1024)
        assert data == payload and source_address == HOST, (data, source_address)

        for address, interface, diagnostic in (
            (group, "lo", "invalid IPv4 multicast output interface"),
            (group, "192.0.2.1", "UDP multicast output interface"),
            (HOST, HOST, "interface requires an IPv4 multicast destination"),
        ):
            result = subprocess.run([runner, "run", flow(address, port, interface)],
                                    cwd=ROOT, text=True, capture_output=True,
                                    timeout=TIMEOUT)
            assert result.returncode and diagnostic in result.stderr, result


def varint(number):
    result = bytearray()
    while number >= 128:
        result.append((number & 127) | 128)
        number >>= 7
    result.append(number)
    return bytes(result)


def tak(runner, root, encoder, protobuf, named=False, multiple=False):
    cert = root / "fixture.pem"
    key = root / "fixture.key"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048",
                    "-noenc", "-days", "1", "-subj", "/CN=127.0.0.1",
                    "-addext", "subjectAltName=IP:127.0.0.1", "-keyout", key,
                    "-out", cert], check=True, capture_output=True, timeout=TIMEOUT)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    dest = root / "extracted.txt"
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind((HOST, 0))
        sock.listen()
        sock.settimeout(TIMEOUT)
        settings = {
            "host": "synthetic-tak.localhost" if named else HOST,
            "port": sock.getsockname()[1],
            "uid": "synthetic-reader",
            "ca_file": str(cert),
            "protocol": "protobuf-only" if protobuf else "xml-only",
        }
        if named:
            settings["server_name"] = HOST
        xpath = "/event/detail/blob" if multiple else "/event/@uid"
        path = flow_file(root, [
            card("source", "tak.server", settings),
            card("xpath", "xml.xpath", {"expression": xpath},
                 xml=output("source", "xml")),
            card("selected", "optional.default", value=output("xpath", "text"),
                 fallback={"type": "text", "value": ""}),
            card("octets", "core.cast", {"type": "octets"},
                 value=output("selected", "value")),
            card("write", "file.write", {"path": str(dest)},
                 data=output("octets", "value")),
        ])
        message = FIXTURE.read_bytes()
        if protobuf:
            payload = subprocess.run([encoder], input=message, capture_output=True,
                                     check=True, timeout=TIMEOUT).stdout
            message = b"\xbf" + varint(len(payload)) + payload
        expected = b"synthetic-stream-1"
        count = 1
        if multiple:
            def with_blob(value):
                return message.replace(b"</detail>", b"<blob>" + value +
                                       b"</blob></detail>")

            expected = b"x" * 70000
            messages = (with_blob(b"first") + with_blob(b"second"),
                        with_blob(expected))
            count = 3
        else:
            messages = (message,)
        with active(runner, path, "--events", str(count),
                    options=module_options(runner, "xml", "tak")) as proc:
            try:
                client, _ = sock.accept()
            except TimeoutError:
                complete(proc)
                raise
            with client, context.wrap_socket(client, server_side=True) as tls:
                for data in messages:
                    tls.sendall(data)
                events = complete(proc)
    assert [row["event"] for row in events if row.get("node") == "write" and
            row["status"] == "ok"] == list(range(1, count + 1)), events
    assert dest.read_bytes() == expected


def plugins(runner, root, module):
    linked = json.loads(run(runner, "catalog"))
    types = json.loads(run(runner, "types"))
    options = ["--no-static-json", "--module", module]
    assert linked == json.loads(run(runner, *options, "catalog"))
    assert types == json.loads(run(runner, *options, "types"))
    assert "json" in {type_["name"] for type_ in types}
    for suffix, args in [("linked", []), ("shared", options)]:
        source = root / "source.json"
        source.write_text('{"a/b":[0,18446744073709551615]}')
        target = root / (suffix + ".json")
        path = flow_file(root, [
            card("read", "file.read", {"path": str(source), "max_bytes": source.stat().st_size}),
            card("text", "core.cast", {"type": "text"}, value=output("read", "data")),
            card("parse", "json.parse", text=output("text", "value")),
            card("select", "json.select", {"pointer": "/a~1b/1"},
                 value=output("parse", "value")),
            card("selected", "optional.default", value=output("select", "value"),
                 fallback={"type": "json", "value": None}),
            card("serialize", "json.serialize", value=output("selected", "value")),
            card("octets", "core.cast", {"type": "octets"},
                 value=output("serialize", "text")),
            card("save", "file.write", {"path": str(target)}, data=output("octets", "value")),
        ])
        run(runner, *args, "run", path)
        assert target.read_text() == "18446744073709551615"


def transport_catalog(runner):
    xml_cards = {"xml.parse", "xml.xpath", "cot.validate", "cot.normalize"}
    tak_cards = {"tak.server", "tak.datagram"}
    modules = module_options(runner, "xml", "tak")

    def catalog(*options):
        return {item["name"] for item in json.loads(run(runner, *options, "catalog"))}

    lean = catalog()
    assert lean.isdisjoint(xml_cards | tak_cards), lean
    assert "xml" not in {item["name"] for item in json.loads(run(runner, "types"))}
    assert catalog(*modules[:2]) == lean | xml_cards
    assert catalog(*modules) == lean | xml_cards | tak_cards


def vmf_module(runner, root):
    def actions(*options):
        return {item["name"] for item in json.loads(run(runner, *options, "catalog"))}

    def types(*options):
        return {item["name"] for item in json.loads(run(runner, *options, "types"))}

    vmf_types = {"layout", "field", "payload", "vmf.control"}
    assert not any(action.startswith("vmf.") for action in actions())
    assert types().isdisjoint(vmf_types)
    flow = flow_file(root, [
        card("source", "file.read", {"path": str(FIXTURE),
             "max_bytes": FIXTURE.stat().st_size}),
        card("layout", "vmf.layout", {"message_number": "K01.1",
             "message_standard": "MIL-STD-6017B", "elements": []}),
    ])
    missing = subprocess.run([runner, "validate", flow], cwd=ROOT,
                             text=True, capture_output=True, timeout=TIMEOUT)
    assert missing.returncode and "unknown action vmf.layout" in missing.stderr, missing

    options = module_options(runner, "vmf")
    assert {"vmf.layout", "vmf.encode-c", "vmf.encode-d"} <= actions(*options)
    assert vmf_types <= types(*options)
    run(runner, *options, "validate", flow)


def nested_tuples(runner, root):
    source = root / "source"
    source.write_bytes(b"nested tuple")
    target = root / "result"
    # Deliberately declare a consumer before its generic producer.
    unpack = card("outer", "tuple.unpack3", tuple=output("triple", "tuple"))
    pair = card("pair", "tuple.pack2", first=output("read", "data"),
                second={"type": "optional<text>", "value": {"none": True}})
    nodes = [
        card("read", "file.read", {"path": str(source), "max_bytes": 16}),
        unpack, pair,
        card("triple", "tuple.pack3", first={"type": "bool", "value": True},
             second=output("pair", "tuple"), third={"type": "i64", "value": -3}),
        card("inner", "tuple.unpack2", tuple=output("outer", "second")),
        card("save", "file.write", {"path": str(target)}, data=output("inner", "first")),
    ]
    path = flow_file(root, nodes, native=True)
    run(runner, "run", path)
    assert target.read_bytes() == source.read_bytes()
    del pair["inputs"]["second"]
    invalid = subprocess.run([runner, "validate", flow_file(root, nodes, native=True)],
                             cwd=ROOT, text=True, capture_output=True, timeout=TIMEOUT)
    assert invalid.returncode and "pair.second: required binding" in invalid.stderr, invalid


def optional_readings(runner, root):
    source = root / "trigger"
    source.touch()
    path = root / "flow.json"
    with bound_udp() as sink:
        nodes = [
            card("read", "file.read", {"path": str(source), "max_bytes": 1}),
            card("none", "optional.none", {"type": "u64"}),
            card("zero", "optional.some", value={"type": "u64", "value": 0}),
            card("readings", "array.make", {"type": "optional<u64>"}, **{
                "item.0": output("zero", "value"), "item.1": output("none", "value"),
                "item.2": {"type": "optional<u64>", "value": {"some": 7}}}),
            card("items", "array.each", array=output("readings", "array")),
            card("item", "tuple.unpack2", tuple=output("items", "value")),
            card("map", "optional.map", {"pipeline": "show"}, value=output("item", "second")),
            card("present", "optional.each", value=output("map", "value")),
            card("bytes", "core.cast", {"type": "octets"}, value=output("present", "value")),
            card("send", "udp.send", {"address": HOST, "port": sink.getsockname()[1]},
                 data=output("bytes", "value")),
        ]
        show = {"inputs": {"n": {"type": "u64"}}, "result": {"type": "text"},
                "clauses": [{"nodes": [card("format", "core.cast", {"type": "text"},
                                            value={"var": "n"})],
                             "return": output("format", "value")}]}
        path.write_text(json.dumps({"format": "stream-pipeline/3", "event_queue_capacity": 1,
                                    "entry": {"name": "main", "nodes": nodes},
                                    "records": {}, "pipelines": {"show": show}}))
        events = logged(run(runner, "run", path))
        assert sum(row["node"] == "send" and row["status"] == "ok" for row in events) == 2
        assert [sink.recv(16), sink.recv(16)] == [b"0", b"7"]


def transform_lifetimes(runner, root):
    source = root / "numbers"
    source.write_text("[13,24,35]")
    target = root / "result"
    nodes = [
        card("read", "file.read", {"path": str(source), "max_bytes": 32}),
        card("text", "core.cast", {"type": "text"}, value=output("read", "data")),
        card("parse", "json.parse", text=output("text", "value")),
        card("items", "json.array-items", value=output("parse", "value")),
        card("number", "json.scalar", {"type": "u64"}, value=output("items", "value")),
        {"id": "first", "call": "convert", "inputs": {"n": output("number", "value")}},
        {"id": "second", "call": "convert", "inputs": {"n": output("number", "value")}},
        card("both", "array.make", {"type": "u64"}, **{
            "item.0": output("first", "value"), "item.1": output("second", "value")}),
        card("picked", "array.index", {"type": "u64"}, array=output("both", "array"),
             index={"type": "u64", "value": 0}),
        card("selected", "optional.default", value=output("picked", "value"),
             fallback={"type": "u64", "value": 0}),
        card("result", "core.cast", {"type": "text"}, value=output("selected", "value")),
        card("bytes", "core.cast", {"type": "octets"}, value=output("result", "value")),
        card("save", "file.write", {"path": str(target)}, data=output("bytes", "value")),
    ]
    transforms = []
    value = {"var": "n"}
    for i in range(8):
        name = f"step-{i}"
        transforms.append(card(name, "core.cast", {"type": ("i64", "u64")[i % 2]}, value=value))
        value = output(name, "value")
    flow = flow_file(root, nodes, native=True)
    project = json.loads(flow.read_text())
    project["event_queue_capacity"] = 4
    project["pipelines"] = {"convert": {
        "inputs": {"n": {"type": "u64"}}, "result": {"type": "u64"},
        "clauses": [{"nodes": transforms, "return": value}],
    }}
    flow.write_text(json.dumps(project))
    rows = logged(run(runner, "run", flow))
    assert sum(row["node"] == "save" and row["status"] == "ok" for row in rows) == 3, rows
    assert not [row for row in rows if row["status"] == "error"], rows
    assert target.read_bytes() == b"35"


def arithmetic(runner, root):
    source = root / "unit-price"
    source.write_text("125")
    target = root / "per-person"
    cents = {"type": "u64"}
    nodes = [
        card("read", "file.read", {"path": str(source), "max_bytes": 20}),
        card("text", "core.cast", {"type": "text"}, value=output("read", "data")),
        card("price", "core.cast", cents, value=output("text", "value")),
        {"id": "split", "call": "split-bill", "inputs": {"price": output("price", "value")}},
        card("result", "core.cast", {"type": "text"}, value=output("split", "value")),
        card("bytes", "core.cast", {"type": "octets"}, value=output("result", "value")),
        card("save", "file.write", {"path": str(target)}, data=output("bytes", "value")),
    ]
    calculation = [
        card("subtotal", "core.multiply", cents, left={"var": "price"},
             right={**cents, "value": 3}),
        card("delivery", "core.add", cents, left=output("subtotal", "value"),
             right={**cents, "value": 50}),
        card("discount", "core.subtract", cents, left=output("delivery", "value"),
             right={**cents, "value": 25}),
        card("share", "core.divide", cents, left=output("discount", "value"),
             right={**cents, "value": 2}),
    ]
    split = {"inputs": {"price": cents}, "result": cents,
             "clauses": [{"nodes": calculation, "return": output("share", "value")}]}
    path = root / "flow.json"
    path.write_text(json.dumps({"format": "stream-pipeline/3",
                                "entry": {"name": "main", "nodes": nodes},
                                "records": {}, "pipelines": {"split-bill": split}}))
    run(runner, "--no-static-json", "run", path)
    assert target.read_text() == "200"


def buffered_json(runner, root):
    source = root / "input.json"
    target = root / "result"
    nodes = [
        card("read", "file.read", {"path": str(source)}),
        card("text", "core.cast", {"type": "text"}, value=output("read", "data")),
        card("parse", "json.parse", text=output("text", "value")),
        card("select", "json.select", {"pointer": "/note"}, value=output("parse", "value")),
        card("selected", "optional.default", value=output("select", "value"),
             fallback={"type": "json", "value": ""}),
        card("extract", "json.scalar", {"type": "text"}, value=output("selected", "value")),
        card("bytes", "core.cast", {"type": "octets"}, value=output("extract", "value")),
        card("write", "file.write", {"path": str(target)}, data=output("bytes", "value")),
    ]
    path = flow_file(root, nodes, native=True)
    project = json.loads(path.read_text())
    for value in ["", "A" * 65525 + "🌍\0Z"]:
        source.write_text(json.dumps({"note": value}, ensure_ascii=False))
        project["buffer_pool_bytes"] = source.stat().st_size
        path.write_text(json.dumps(project))
        rows = logged(run(runner, "run", path))
        assert {row["event"] for row in rows} == {1}, rows
        assert sum(row["node"] == "write" and row["status"] == "ok" for row in rows) == 1
        assert target.read_bytes() == value.encode()

    def rejects(data, budget):
        source.write_bytes(data)
        project["buffer_pool_bytes"] = budget
        path.write_text(json.dumps(project))
        target.write_bytes(b"previous")
        result = subprocess.run([runner, "run", path], cwd=ROOT, text=True,
                                capture_output=True, timeout=TIMEOUT)
        assert result.returncode and target.read_bytes() == b"previous", result
        return logged(result.stdout)

    assert any(row["node"] == "read" and row["status"] == "error"
               for row in rejects(b"x" * 65, 64))
    assert any(row["node"] == "text" and row["status"] == "error"
               for row in rejects(b"malformed\xf0", 128))

    # Joining the original input and extracted text keeps both live.
    # Their sum exceeds the budget although each value fits on its own.
    project["entry"]["nodes"] = nodes + [card("both", "tuple.pack2",
        first=output("read", "data"), second=output("extract", "value"))]
    payload = b'{"note":"abcdefgh"}'
    assert any(row["node"] == "extract" and row["status"] == "error"
               for row in rejects(payload, len(payload)))

    # Views of JSON array items still publish separate logical events, and
    # each child releases its serialized output before processing the next.
    values = ["abc\0" + str(i) for i in range(128)]
    source.write_text(json.dumps(values))
    project["buffer_pool_bytes"] = source.stat().st_size
    project["entry"]["nodes"] = nodes[:3] + [
        card("items", "json.array-items", value=output("parse", "value")),
        card("serialize", "json.serialize", value=output("items", "value")),
        card("bytes", "core.cast", {"type": "octets"}, value=output("serialize", "text")),
        nodes[-1],
    ]
    path.write_text(json.dumps(project))
    rows = logged(run(runner, "run", path))
    assert sum(row["node"] == "write" and row["status"] == "ok" for row in rows) == len(values)
    assert json.loads(target.read_bytes()) == values[-1]

    # A named octets parameter carries no byte bound in its signature.
    # Both its cast and the JSON parser consuming its result must plan.
    source.write_text('{"note":"from a named call"}')
    project["pipelines"] = {"as_text": {
        "inputs": {"data": {"type": "octets"}}, "result": {"type": "text"},
        "clauses": [{"nodes": [card("convert", "core.cast", {"type": "text"},
                                     value={"var": "data"})],
                     "return": output("convert", "value")}],
    }}
    project["entry"]["nodes"] = [
        nodes[0],
        card("choose", "core.fallback", {"type": "octets"}, **{"item.0": output("read", "data")}),
        card("chosen", "optional.default", value=output("choose", "value"),
             fallback={"type": "octets", "value": ""}),
        {"id": "text", "call": "as_text", "inputs": {"data": output("chosen", "value")}},
        *nodes[2:],
    ]
    path.write_text(json.dumps(project))
    run(runner, "run", path)
    assert target.read_text() == "from a named call"


def json_child_events(runner, root):
    source = root / "nested.json"
    source.write_text('[ [10, null], [], [{"sample": 20}] ]')
    path = root / "expand.json"
    with bound_udp() as items, bound_udp() as document:
        def sink(id_, socket_, input_):
            return card(id_, "udp.send", {"address": HOST, "port": socket_.getsockname()[1]},
                        data=input_)

        cards = [
            card("read", "file.read", {"path": str(source), "max_bytes": source.stat().st_size}),
            card("text", "core.cast", {"type": "text"}, value=output("read", "data")),
            card("parse", "json.parse", text=output("text", "value")),
            card("outer", "json.array-items", value=output("parse", "value")),
            card("inner", "json.array-items", value=output("outer", "value")),
            card("serialize", "json.serialize", value=output("inner", "value")),
            card("octets", "core.cast", {"type": "octets"}, value=output("serialize", "text")),
            sink("item", items, output("octets", "value")),
            sink("document", document, output("read", "data")),
        ]
        for capacity in (1, 3):
            path.write_text(json.dumps({
                "format": "stream-pipeline/3", "event_queue_capacity": capacity,
                "entry": {"name": "main", "nodes": cards}, "records": {}, "pipelines": {},
            }))
            rows = logged(run(runner, "run", path))
            assert [row["event"] for row in rows if row["node"] == "item" and
                    row["status"] == "ok"] == [3, 4, 7], rows
            assert [row["event"] for row in rows if row["node"] == "document" and
                    row["status"] == "ok"] == [1], rows
            assert [json.loads(items.recv(256)) for _ in range(3)] == [10, None, {"sample": 20}]
            assert document.recv(256) == source.read_bytes()

        rows = logged(run(runner, "run", path, "--events", "3"))
        assert [row["event"] for row in rows if row["node"] == "item" and
                row["status"] == "ok"] == [3], rows


def wait_fixture_file(path, proc):
    deadline = time.monotonic() + TIMEOUT
    while proc.poll() is None and time.monotonic() < deadline:
        try:
            contents = path.read_text()
            if contents:
                return contents
        except FileNotFoundError:
            pass
        time.sleep(0.01)
    detail = proc.communicate(timeout=1) if proc.poll() is not None else ()
    raise AssertionError(f"fixture did not create {path}: {detail}")


@contextmanager
def lattice_server(server, root, mode):
    state = root / mode
    state.mkdir()
    cert = state / "fixture.pem"
    key = state / "fixture.key"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048",
                    "-noenc", "-days", "1", "-subj", f"/CN={HOST}",
                    "-addext", f"subjectAltName=IP:{HOST}", "-keyout", key,
                    "-out", cert], check=True, capture_output=True, timeout=TIMEOUT)
    with running(server, mode, state, key, cert) as proc:
        port = int(wait_fixture_file(state / "port", proc))
        environment = {
            **os.environ,
            "LATTICE_ENDPOINT": "localhost",
            "ENVIRONMENT_TOKEN": ("fixture-expired-token" if mode == "auth"
                                  else "fixture-environment-token"),
            "SANDBOXES_TOKEN": "fixture-sandbox-token",
            "SP_TEST_LATTICE_ADDRESS": f"{HOST}:{port}",
            "SP_TEST_LATTICE_ROOTS": str(cert),
            "no_grpc_proxy": HOST,
        }
        yield state, environment, proc


def lattice_get(id_, type_, path, message=None, scope=None):
    settings = {"path": path}
    if scope:
        settings["scope"] = scope
    return card(id_, "lattice.get." + type_, settings,
                message=message or output("lattice", "message"))


def lattice_source(id_, settings, *components):
    source = card(id_, "lattice.entity.stream", settings)
    source["subcards"] = [
        {"id": "component-" + component, "action": "lattice.get.message",
         "settings": {"path": "entity." + component}}
        for component in components
    ]
    return source


def lattice_default(id_, binding, type_, fallback):
    return card(id_, "optional.default", value=binding, fallback={"type": type_, "value": fallback})


def lattice_save_text(prefix, binding, target):
    return [
        card(prefix + "-bytes", "core.cast", {"type": "octets"}, value=binding),
        card(prefix + "-save", "file.write", {"path": str(target)}, data=output(prefix + "-bytes", "value")),
    ]


def lattice_name_nodes(target):
    return [
        lattice_get("name", "text", "entity.aliases.name"),
        lattice_default("name-value", output("name", "value"), "text", "missing"),
        *lattice_save_text("name", output("name-value", "value"), target),
    ]


def lattice_snapshot(runner, root, module, server):
    for mode in ("snapshot", "empty"):
        name = root / f"{mode}-name"
        nodes = [lattice_source("lattice", {"snapshot": True,
                                "max_message_bytes": 65536}, "aliases")]
        nodes += lattice_name_nodes(name)
        path = flow_file(root, nodes, native=True)
        with lattice_server(server, root, mode) as (_state, environment, _fixture):
            with running(runner, "--module", module, "run", path, env=environment) as proc:
                rows = complete(proc)
            if mode == "snapshot":
                for version in (1, 2):
                    legacy = json.loads(flow_file(root, nodes, native=version == 2).read_text())
                    legacy["format"] = f"stream-pipeline/{version}"
                    path.write_text(json.dumps(legacy))
                    proc = subprocess.run([runner, "--module", module, "validate", path], cwd=ROOT,
                                          text=True, capture_output=True, timeout=TIMEOUT)
                    assert proc.returncode == 1 and "max_bytes" in proc.stderr, proc
                    cards = legacy["nodes"] if version == 1 else legacy["entry"]["nodes"]
                    getter = next(node for node in cards if node["id"] == "name")
                    for limit in (1, len("Training fixture")):
                        getter["settings"]["max_bytes"] = limit
                        path.write_text(json.dumps(legacy))
                        proc = subprocess.run([runner, "--module", module, "run", path], cwd=ROOT,
                                              env=environment, text=True, capture_output=True, timeout=TIMEOUT)
                        if limit == 1:
                            assert proc.returncode == 1 and any(
                                row["node"] == "name" and row["status"] == "error" for row in logged(proc.stdout)), proc
                        else:
                            assert proc.returncode == 0 and name.read_text() == "Training fixture", proc
        source_rows = [row for row in rows if row["node"] == "lattice"]
        if mode == "empty":
            assert not source_rows and not name.exists(), rows
        else:
            assert len(source_rows) == 1 and source_rows[0]["status"] == "ok", rows
            assert {row["event"] for row in rows if row["status"] == "ok"} == {source_rows[0]["event"]}, rows
            assert name.read_text() == "Training fixture"

    path = flow_file(root, [lattice_source("lattice", {
        "snapshot": True, "max_message_bytes": 16}, "aliases")], native=True)
    bounded_root = root / "bounded-message"
    bounded_root.mkdir()
    with lattice_server(server, bounded_root, "snapshot") as (state, environment, fixture):
        proc = subprocess.run([runner, "--module", module, "run", path], cwd=ROOT,
                              env=environment, capture_output=True, text=True, timeout=TIMEOUT)
        assert int(wait_fixture_file(state / "snapshot-size", fixture)) > 16
    rows = logged(proc.stdout)
    assert proc.returncode == 1 and len(rows) == 1, (proc, rows)
    assert rows[0]["node"] == "lattice" and rows[0]["status"] == "error", rows
    diagnostic = rows[0]["diagnostic"]
    assert "RESOURCE_EXHAUSTED" in diagnostic or "gRPC status 1" in diagnostic, rows
    if "RESOURCE_EXHAUSTED" in diagnostic:
        assert "max_message_bytes" in diagnostic, rows


def lattice_components(runner, root, module, server):
    fields = {
        "entity-id": ("entity.entity_id", "text", "sim-demo-1"),
        "kind": ("event_type", "enum", "4"),
        "seconds": ("time.seconds", "i64", "1735689600"),
        "nanos": ("time.nanos", "i64", "250000000"),
        "name": ("entity.aliases.name", "text", "Training fixture"),
        "description": ("entity.description", "text", "Additional component"),
        "latitude": ("entity.location.position.latitude_degrees", "f64", 0.0),
        "longitude": ("entity.location.position.longitude_degrees", "f64", 0.0),
        "altitude": ("entity.location.position.altitude_hae_meters.value", "f64", 0.0),
    }
    subscriptions = [
        {"id": name, "action": "lattice.get." + kind,
         "settings": {"path": path}}
        for name, (path, kind, _) in fields.items()
    ]
    subscriptions += [
        {"id": name, "action": "lattice.get." + kind,
         "settings": {"path": path}}
        for name, kind, path in (
            ("inactive", "message", "entity.geo_shape.point"),
            ("absent", "f64", "entity.geo_shape.point.position.latitude_degrees"))
    ]
    lattice = card("lattice", "lattice.entity.stream",
                   {"snapshot": True, "max_message_bytes": 65536})
    lattice["subcards"] = subscriptions
    nodes = [lattice]
    for name, (_, kind, _) in fields.items():
        type_ = "i64" if kind == "enum" else kind
        fallback = "missing" if type_ == "text" else -1
        nodes.append(lattice_default(name + "-value", output("lattice", name),
                                     type_, fallback))
        binding = output(name + "-value", "value")
        if kind != "text":
            nodes.append(card(name + "-text", "core.cast", {"type": "text"}, value=binding))
            binding = output(name + "-text", "value")
        nodes += lattice_save_text(name, binding, root / name)
    for name, _, _ in (("inactive", "message", "entity.geo_shape.point"),
                       ("absent", "f64", "entity.geo_shape.point.position.latitude_degrees")):
        nodes += [
            card(name + "-present", "optional.is-present", value=output("lattice", name)),
            card(name + "-text", "core.cast", {"type": "text"}, value=output(name + "-present", "value")),
            *lattice_save_text(name, output(name + "-text", "value"), root / name),
        ]
    nodes.append(card("both", "tuple.pack2", first=output("seconds", "value"), second=output("name", "value")))
    with lattice_server(server, root, "components") as (_state, env, _fixture):
        path = flow_file(root, nodes, native=True)
        with running(runner, "--module", module, "run", path, env=env) as proc:
            rows = complete(proc)
        assert [row["event"] for row in rows if row["node"] == "both"] == [1], rows
        assert {row["event"] for row in rows if row["status"] == "ok"} == {1}, rows
        for name, (_, _, expected) in fields.items():
            contents = (root / name).read_text()
            actual = float(contents) if isinstance(expected, float) else contents
            assert actual == expected, name

        assert (root / "inactive").read_text() == (root / "absent").read_text() == "false"
        positions = "entity.geo_shape.line.positions"
        with bound_udp() as sink:
            nodes += [
                card("items", "lattice.each-item", {"path": positions}, message=output("lattice", "message")),
                lattice_get("point", "f64", "latitude_degrees", output("items", "item"), positions),
                lattice_default("degrees", output("point", "value"), "f64", -1),
                card("geo-text", "core.cast", {"type": "text"}, value=output("degrees", "value")),
                card("geo-bytes", "core.cast", {"type": "octets"}, value=output("geo-text", "value")),
                card("geo-send", "udp.send", {"address": HOST, "port": sink.getsockname()[1]},
                     data=output("geo-bytes", "value")),
            ]
            path = flow_file(root, nodes, native=True)
            with running(runner, "--module", module, "run", path, env=env) as proc:
                rows = complete(proc)
            assert [row["event"] for row in rows if row["node"] == "geo-send"] == [2, 3], rows
            assert [sink.recv(256), sink.recv(256)] == [b"12.5", b"24.5"]


def lattice_power(runner, root, module, server):
    map_path = "entity.power_state.source_id_to_state"
    messages = "value.messages"
    entries = output("entries", "item")
    with bound_udp() as keys, bound_udp() as contexts, bound_udp() as values:
        nodes = [
            lattice_source("lattice", {"snapshot": True,
                                        "max_message_bytes": 65536},
                           "aliases", "power_state"),
            card("entries", "lattice.each-item", {"path": map_path}, message=output("lattice", "message")),
            lattice_get("key", "text", "key", entries, map_path),
            lattice_default("key-text", output("key", "value"), "text", "missing"),
            card("messages", "lattice.each-item-with-context", {"path": messages, "scope": map_path},
                 message=entries, context=output("key-text", "value")),
            card("pair", "tuple.unpack2", tuple=output("messages", "tuple")),
            lattice_get("value", "text", ".", output("pair", "first"), map_path + "." + messages),
            lattice_default("value-text", output("value", "value"), "text", "missing"),
        ]
        for name, binding, sock in (("key", output("key-text", "value"), keys),
                                    ("context", output("pair", "second"), contexts),
                                    ("value", output("value-text", "value"), values)):
            nodes += [
                card(name + "-bytes", "core.cast", {"type": "octets"}, value=binding),
                card(name + "-send", "udp.send", {"address": HOST, "port": sock.getsockname()[1]},
                     data=output(name + "-bytes", "value")),
            ]
        path = flow_file(root, nodes, native=True)
        with lattice_server(server, root, "power") as (_state, env, _fixture):
            with running(runner, "--module", module, "run", path, env=env) as proc:
                rows = complete(proc)
        key_events = [row["event"] for row in rows if row["node"] == "key-send"]
        value_events = [row["event"] for row in rows if row["node"] == "value-send"]
        context_events = [row["event"] for row in rows if row["node"] == "context-send"]
        assert len(key_events) == len(value_events) == 2, rows
        assert set(key_events).isdisjoint(value_events) and context_events == value_events, rows
        assert {keys.recv(256), keys.recv(256)} == {b"primary", b"reserve"}
        assert [contexts.recv(256), contexts.recv(256)] == [b"primary", b"primary"]
        assert [values.recv(256), values.recv(256)] == [b"", b"charging"]


def lattice_live(runner, root, module, server, expected_helpers):
    dest = root / "unrelated-message"
    with bound_udp() as sink, bound_udp() as sender, TemporaryFile(mode="w+") as output_file:
        with bound_udp() as reservation:
            port = reservation.getsockname()[1]
        nodes = [
            lattice_source("lattice", {"max_message_bytes": 65536},
                           "aliases"),
            lattice_get("event-type", "enum", "event_type"),
            lattice_default("event-number", output("event-type", "value"), "i64", -1),
            card("event-text", "core.cast", {"type": "text"}, value=output("event-number", "value")),
            card("event-octets", "core.cast", {"type": "octets"}, value=output("event-text", "value")),
            card("send", "udp.send", {"address": HOST, "port": sink.getsockname()[1]},
                 data=output("event-octets", "value")),
            card("unrelated", "udp.receive", {"address": HOST, "port": port}),
            card("save", "file.write", {"path": str(dest)}, data=output("unrelated", "data")),
        ]
        path = flow_file(root, nodes, native=True)
        with lattice_server(server, root, "live") as (state, environment, fixture):
            with running(runner, "--module", module, "run", path, env=environment,
                         stdout=output_file) as proc:
                wait_fixture_file(state / "quiet", fixture)
                children = Path(f"/proc/{proc.pid}/task/{proc.pid}/children").read_text().split()
                assert len(children) == expected_helpers, children
                wait_udp(proc, HOST, port)
                udp_send(sender, b"ready while Lattice is quiet", port)
                assert wait_fixture_file(dest, proc) == "ready while Lattice is quiet"
                (state / "resume").touch()
                payloads = [sink.recv(65507) for _ in range(4)]
                proc.terminate()
                rows = complete_file(proc, output_file)
            wait_fixture_file(state / "cancelled", fixture)
            for child in children:
                assert not Path(f"/proc/{child}").exists(), "subscriber was not reaped"
    assert payloads == [b"4", b"4", b"2", b"3"], payloads
    assert any(row["node"] == "unrelated" and row["status"] == "ok" for row in rows), rows
    assert not [row for row in rows if row["status"] == "error"], rows


def lattice_auth(runner, root, module, server):
    path = flow_file(root, [lattice_source("lattice", {
        "max_message_bytes": 65536}, "aliases")], native=True)
    with lattice_server(server, root, "auth") as (_state, environment, _fixture):
        proc = subprocess.run([runner, "--module", module, "run", path], cwd=ROOT,
                              env=environment, capture_output=True, text=True, timeout=TIMEOUT)
    rows = logged(proc.stdout)
    assert proc.returncode == 1 and len(rows) == 1, proc
    row = rows[0]
    assert row["node"] == "lattice" and row["status"] == "error", row
    assert "UNAUTHENTICATED" in row["diagnostic"], row
    assert environment["ENVIRONMENT_TOKEN"] not in proc.stdout + proc.stderr, proc
    assert environment["SANDBOXES_TOKEN"] not in proc.stdout + proc.stderr, proc


def lattice_oversize(runner, root, module, server):
    target = root / "alias"
    size = 8 * 1024 * 1024 + 1
    nodes = [lattice_source("lattice", {"snapshot": True,
                            "max_message_bytes": 2 * size}, "aliases")]
    nodes += lattice_name_nodes(target)
    path = flow_file(root, nodes, native=True)
    project = json.loads(path.read_text())
    with lattice_server(server, root, "oversize") as (_state, env, _fixture):
        for budget in (size - 1, size):
            project["buffer_pool_bytes"] = budget
            path.write_text(json.dumps(project))
            proc = subprocess.run([runner, "--module", module, "run", path], cwd=ROOT, env=env,
                                  capture_output=True, text=True, timeout=TIMEOUT)
            rows = logged(proc.stdout)
            if budget < size:
                assert proc.returncode == 1 and not target.exists(), (proc, rows)
                assert any(row["node"] == "name" and row["status"] == "error" for row in rows), rows
            else:
                assert proc.returncode == 0 and target.read_bytes() == b"A" * size, (proc, rows)
                assert [row["event"] for row in rows if row["node"] == "name-save"] == [1], rows


def lattice_unknown(runner, root, module, server):
    name = root / "name"
    nodes = [lattice_source("lattice", {"snapshot": True,
                                "max_message_bytes": 65536}, "aliases")]
    path = flow_file(root, nodes + lattice_name_nodes(name), native=True)
    with lattice_server(server, root, "unknown") as (_state, env, _fixture):
        with running(runner, "--module", module, "run", path, env=env) as proc:
            rows = complete(proc)
    assert {row["event"] for row in rows} == {1}, rows
    assert name.read_text() == "Training fixture"


def lattice_dual(runner, root, module, server):
    nodes = [lattice_source(name, {"snapshot": True,
                                    "max_message_bytes": 65536}, "aliases")
             for name in ("first", "second")]
    path = flow_file(root, nodes, native=True)
    with lattice_server(server, root, "snapshot") as (_state, env, _fixture):
        with running(runner, "--module", module, "run", path, env=env) as proc:
            rows = complete(proc)
    assert sorted(row["event"] for row in rows) == [1, 2], rows
    assert sorted(row["node"] for row in rows) == ["first", "second"], rows


def lattice_lifecycle(executable, root, module, server):
    with lattice_server(server, root, "lifecycle") as (state, environment, _fixture):
        command = [executable, module, state]
        if "_async_" in Path(module).name:
            command.append(Path(module).parent / "libstream_lattice_provider_fixture.so")
        subprocess.run(command, cwd=ROOT, env=environment,
                       check=True, timeout=TIMEOUT)


def run_scenario(scenario, runner, module, encoder, consumer, lattice_events_module,
                 server, expected_helpers, lifecycle):
    with TemporaryDirectory(prefix="stream-acceptance-") as temp:
        root = Path(temp)
        cases = {
            "file": lambda: translate(runner, root),
            "udp": lambda: translate(runner, root, udp=True),
            "named-pipelines": lambda: named_pipelines(runner, root),
            "vmf-layouts": lambda: vmf_layouts(runner, root),
            "vmf-message": lambda: vmf_message(runner, root),
            "vmf-shared-buffer": lambda: vmf_shared_buffer(runner, root),
            "vmf-controls": lambda: vmf_controls(runner, root),
            "vmf-typed-decode": lambda: vmf_typed_decode(runner, root),
            "vmf-precedence": lambda: vmf_precedence(runner, root),
            "multicast": lambda: multicast(runner, root),
            "multicast-output": lambda: multicast_output(runner, root),
            "tak-xml": lambda: tak(runner, root, encoder, protobuf=False),
            "tak-protobuf": lambda: tak(runner, root, encoder, protobuf=True),
            "tak-named": lambda: tak(runner, root, encoder, protobuf=False, named=True),
            "tak-multiple": lambda: tak(runner, root, encoder, protobuf=False, multiple=True),
            "plugins": lambda: plugins(runner, root, module),
            "transport-modules": lambda: transport_catalog(runner),
            "vmf-module": lambda: vmf_module(runner, root),
            "json-child-events": lambda: json_child_events(runner, root),
            "nested-tuples": lambda: nested_tuples(runner, root),
            "optional-readings": lambda: optional_readings(runner, root),
            "transform-lifetimes": lambda: transform_lifetimes(runner, root),
            "arithmetic": lambda: arithmetic(runner, root),
            "buffered-json": lambda: buffered_json(runner, root),
            "runtime": lambda: run(consumer, module),
            "lattice-snapshot": lambda: lattice_snapshot(runner, root, lattice_events_module, server),
            "lattice-components": lambda: lattice_components(runner, root, lattice_events_module, server),
            "lattice-power": lambda: lattice_power(runner, root, lattice_events_module, server),
            "lattice-live": lambda: lattice_live(runner, root, lattice_events_module,
                                                 server, expected_helpers),
            "lattice-auth": lambda: lattice_auth(runner, root, lattice_events_module, server),
            "lattice-oversize": lambda: lattice_oversize(runner, root, lattice_events_module, server),
            "lattice-unknown": lambda: lattice_unknown(runner, root, lattice_events_module, server),
            "lattice-dual": lambda: lattice_dual(runner, root, lattice_events_module, server),
            "lattice-lifecycle": lambda: lattice_lifecycle(lifecycle, root, lattice_events_module, server),
        }
        cases[scenario]()


def main():
    scenario, runner, module, encoder, consumer, lattice_events_module, server, *fixtures = sys.argv[1:]
    lifecycle = fixtures[0] if fixtures else None
    async_module = fixtures[1] if len(fixtures) > 1 else None
    expected_helpers = int("_async_" not in Path(lattice_events_module).name)
    run_scenario(scenario, runner, module, encoder, consumer, lattice_events_module,
                 server, expected_helpers, lifecycle)
    if async_module and scenario.startswith("lattice-"):
        run_scenario(scenario, runner, module, encoder, consumer, async_module,
                     server, 0, lifecycle)


if __name__ == "__main__":
    main()
