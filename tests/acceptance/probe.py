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
from tempfile import TemporaryDirectory
import time

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "examples" / "synthetic.xml"
SYNTHETIC = ROOT / "examples" / "synthetic.flow.json"
SYNTHETIC_V2 = ROOT / "examples" / "synthetic-v2.flow.json"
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


def flow_file(root, nodes, name="flow.json"):
    target = root / name
    target.write_text(json.dumps({"format": "stream-pipeline/1", "nodes": nodes}))
    return target


def run(runner, *args):
    return subprocess.run([runner, *args], cwd=ROOT, check=True,
                          text=True, capture_output=True, timeout=TIMEOUT).stdout


def logged(out):
    return [json.loads(line) for line in out.splitlines()]


@contextmanager
def running(runner, *args, env=None):
    with subprocess.Popen([runner, *args], cwd=ROOT, env=env,
                          text=True, stdout=subprocess.PIPE,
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


def active(runner, *args):
    return running(runner, "run", *args)


def complete(proc):
    out, err = proc.communicate(timeout=TIMEOUT)
    if proc.returncode:
        raise AssertionError(f"runner exited {proc.returncode}: {err}\n{out}")
    return logged(out)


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
    encoded = root / f"vmf-{profile}.bin"
    report = root / f"decoded-{profile}.json"
    encoded.write_bytes(bytes_)
    path = flow_file(root, [
        layout, card("read", "file.read", {"path": str(encoded)}),
        card("decode", "vmf.decode", {"profile": profile},
             layout=output(layout["id"], "layout"), data=output("read", "data")),
        card("serialize", "json.serialize", value=output("decode", "value")),
        card("octets", "core.cast", {"type": "octets"}, value=output("serialize", "text")),
        card("report", "file.write", {"path": str(report)}, data=output("octets", "value")),
    ], f"decoder-{profile}.json")
    run(runner, "run", path)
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


def translate(runner, root, udp=False):
    with bound_udp() as sink_c, bound_udp() as sink_d, bound_udp() as sender:
        nodes = json.loads(SYNTHETIC.read_text())["nodes"]
        set_output_ports(nodes, sink_c, sink_d)
        layout = next(n for n in nodes if n["id"] == "layout")
        if udp:
            with bound_udp() as reservation:
                port = reservation.getsockname()[1]
            nodes[0] = card("source", "udp.receive", {"address": HOST, "port": port})
            path = flow_file(root, nodes)
            with active(runner, path, "--events", "2") as proc:
                wait_udp(proc, HOST, port)
                first = FIXTURE.read_bytes()
                udp_send(sender, first, port)
                udp_send(sender, first.replace(b'code="17"', b'code="33"')
                         .replace(b'count="2"', b'count="2" note="XYZ"'), port)
                events = complete(proc)
            expected = [(17, None), (33, "XYZ")]
        else:
            path = flow_file(root, nodes)
            events = logged(run(runner, "run", path))
            expected = [(17, None)]
        for id_, (code, note) in enumerate(expected, 1):
            assert any(row["event"] == id_ and row["node"] == "join" and
                       row["status"] == "ok" for row in events), events
            for profile, sink in [("C", sink_c), ("D", sink_d)]:
                verify_pdu(runner, root, layout, profile, sink.recv(65507), code, note)


def named_pipelines(runner, root):
    project = json.loads(SYNTHETIC_V2.read_text())
    nodes = project["entry"]["nodes"]
    layout = next(node for node in nodes if node["id"] == "layout")

    with bound_udp() as sink_c, bound_udp() as sink_d, bound_udp() as sender:
        with bound_udp() as reservation:
            port = reservation.getsockname()[1]
        nodes[0] = card("source", "udp.receive", {"address": HOST, "port": port})
        set_output_ports(nodes, sink_c, sink_d)
        path = root / "named-pipelines.json"
        path.write_text(json.dumps(project))
        run(runner, "validate", path)
        with active(runner, path, "--events", "3") as proc:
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
        run(runner, "validate", bad)
    except subprocess.CalledProcessError as failure:
        assert "must pass the matched tail" in failure.stderr, failure.stderr
    else:
        raise AssertionError("accepted a recursive call with an unchanged array")


def vmf_layouts(runner, root):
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
    join = card("join", "core.join", **{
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
                card("read", "file.read", {"path": str(FIXTURE)}),
                producer, *assignments, join,
                card("assemble", "vmf.payload", layout=layout_ref, fields=output("join", "values")),
                card("encode", f"vmf.encode-{profile.lower()}", layout=layout_ref,
                     payload=output("assemble", "payload")),
                card("write", "file.write", {"path": str(target)}, data=output("encode", "data")),
            ])
            run(runner, "run", flow)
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
    encoder = card("encode", "vmf.encode-c", layout=output("other", "layout"),
                   payload=output("assemble", "payload"))
    nodes = [
        card("read", "file.read", {"path": str(FIXTURE)}), layout, other,
        *assignments, join,
        card("assemble", "vmf.payload", layout=output("layout", "layout"),
             fields=output("join", "values")),
        encoder,
        card("write", "file.write", {"path": str(target)}, data=output("encode", "data")),
    ]
    result = subprocess.run([runner, "run", flow_file(root, nodes)], cwd=ROOT,
                            text=True, capture_output=True, timeout=TIMEOUT)
    assert "explicit layout rebinding" in result.stdout and not target.exists(), result

    nodes.append(card("rebind", "vmf.rebind", layout=output("other", "layout"),
                      payload=output("assemble", "payload")))
    encoder["inputs"]["payload"] = output("rebind", "payload")
    run(runner, "run", flow_file(root, nodes))
    report = decoded(runner, root, other, "C", target.read_bytes())
    assert report["identity"]["number"] == 2, report


def vmf_controls(runner, root):
    def literal(type_, value):
        return {"type": type_, "value": value}

    def write_report(nodes, source, target):
        nodes.extend([
            card("serialize", "json.serialize", value=source),
            card("octets", "core.cast", {"type": "octets"},
                 value=output("serialize", "text")),
            card("write-report", "file.write", {"path": str(target)},
                 data=output("octets", "value")),
        ])

    layout = card("layout", "vmf.layout", {
        "message_number": "K01.1", "message_standard": "MIL-STD-6017D",
        "elements": [
            {"key": "samples", "recurrence": {"maximum": 4,
                "body": {"key": "reading", "number_of_bits": 6}}},
            {"key": "details", "optional": [
                {"key": "note", "number_of_bits": 8}]},
        ],
    })
    ref = output("layout", "layout")
    packet = root / "packet.bin"
    report_path = root / "report.json"
    encoder = card("encode", "vmf.encode-d", layout=ref,
                   payload=output("payload", "payload"),
                   header=output("header", "header"))
    nodes = [
        card("read", "file.read", {"path": str(FIXTURE)}), layout,
        card("batch", "vmf.fields.u64", {"key": "reading"},
             values=literal("u64[]", [7, 25, 33]),
             occurrences=literal("u64[][]", [[0], [1], [2]])),
        card("count", "vmf.repeat-count", {"key": "samples"},
             value=literal("u64", 2)),
        card("presence", "vmf.group-presence", {"key": "details"},
             value=literal("bool", False)),
        card("controls", "array.make", {"type": "vmf.control"}, **{
            "item.0": output("count", "control"),
            "item.1": output("presence", "control"),
        }),
        card("payload", "vmf.payload", layout=ref,
             field_array=output("batch", "fields"),
             controls=output("controls", "array")),
        card("header", "vmf.header", {"precedence": "priority",
                                      "originator": 472, "recipients": [473]}),
        encoder,
        card("save", "file.write", {"path": str(packet)},
             data=output("encode", "data")),
    ]
    write_report(nodes, output("encode", "report"), report_path)
    path = flow_file(root, nodes)
    run(runner, "validate", path)
    run(runner, "run", path)
    assert json.loads(report_path.read_text()) == [
        {"key": "reading", "entry": 2, "occurrence": [2]}]
    actual = decoded(runner, root, layout, "D", packet.read_bytes())
    assert actual["fields"] == [
        {"key": "reading", "occurrence": [i], "type": "u64", "value": value}
        for i, value in enumerate((7, 25))
    ], actual

    packet.unlink()
    encoder["settings"] = {"unused_fields": "error"}
    path = flow_file(root, nodes)
    failure = subprocess.run([runner, "run", path], cwd=ROOT, text=True,
                             capture_output=True, timeout=TIMEOUT)
    assert "unused VMF field" in failure.stdout and not packet.exists(), failure

    # A literal is checked at compile time when its field has a startup layout.
    nodes.append(card("bad", "vmf.field.u64", {"key": "note"},
                      layout=ref, value=literal("u64", 256)))
    failure = subprocess.run([runner, "validate", flow_file(root, nodes)],
                             cwd=ROOT, text=True, capture_output=True,
                             timeout=TIMEOUT)
    assert failure.returncode and "VMF field note" in failure.stderr, failure

    # A typed card can be checked even when its source will emit at runtime.
    nodes.pop()
    nodes.append(card("bad-type", "vmf.field.octets", {"key": "note"},
                      layout=ref, value=output("read", "data")))
    failure = subprocess.run([runner, "validate", flow_file(root, nodes)],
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
    for chosen, expected in [
        (None, {"C": 7, "D": 0}),
        ({"precedence": "priority"}, {"C": 6, "D": 1}),
        ({"raw_precedence": 4}, {"C": 4, "D": 4}),
    ]:
        flow, targets = vmf_header_flow(root, chosen)
        run(runner, "run", flow)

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
    run(runner, "run", flow)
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
    result = subprocess.run([runner, "validate", flow], cwd=ROOT,
                            text=True, capture_output=True, timeout=TIMEOUT)
    assert result.returncode and "VMF" in result.stderr, result

    for profile in ("C", "D"):
        response = targets[profile]
        report = root / "response.json"
        layout = card("layout", "vmf.layout", {
            "message_number": "K01.1", "message_standard": "MIL-STD-6017B",
            "elements": [],
        })
        flow = flow_file(root, [
            card("read", "file.read", {"path": str(FIXTURE)}),
            layout,
            card("header", "vmf.header", {"originator": 472,
                 "recipients": [473], "response": {"code": 1,
                     "acknowledged": [26, 7, 16, 3, 4, 5]}}),
            card("encode", f"vmf.encode-{profile.lower()}",
                 layout=output("layout", "layout"), header=output("header", "header")),
            card("write", "file.write", {"path": str(response)}, data=output("encode", "data")),
        ])
        run(runner, "run", flow)
        flow = flow_file(root, [
            card("read", "file.read", {"path": str(response)}),
            card("inspect", "vmf.inspect-envelope", {"profile": profile},
                 data=output("read", "data")),
            card("report", "vmf.report", pdu=output("inspect", "pdu")),
            card("json", "json.serialize", value=output("report", "value")),
            card("octets", "core.cast", {"type": "octets"}, value=output("json", "text")),
            card("write", "file.write", {"path": str(report)}, data=output("octets", "value")),
        ])
        run(runner, "run", flow)
        actual = json.loads(report.read_text())
        assert actual["header_octets"] == response.stat().st_size, actual
        assert actual["originator"] == 472 and actual["recipients"] == [473], actual
        assert actual["messages"][0]["has_body"] is False, actual
        assert actual["messages"][0]["receipt_compliance"] == 1, actual


def vmf_typed_decode(runner, root):
    packet = root / "typed-packet.bin"
    value = root / "typed-value.txt"
    report = root / "typed-report.json"
    data = output("read", "data")
    read = card("read", "file.read", {"path": str(packet)})
    # Independent minimal C envelope, two one-octet K01 bodies.
    original = bytes.fromhex("022d004a1801f1ff01008003206108c4ff0700000e005a77")
    packet.write_bytes(original)
    layouts = [
        {"format": "vmf-schema/1", "standard_version": 0, "messages": [
            {"message_number": f"K01.{number}",
             "elements": [{"key": "reading", "number_of_bits": 8}]}]}
        for number in (1, 2)
    ]
    decode = card("decode", "vmf.decode-pdu", {"profile": "C"},
                  data=data, layouts={"type": "layout[]", "value": layouts})
    nodes = [read, decode,
        card("select", "vmf.select-field",
             {"descriptor": 1, "key": "reading", "type": "u64"},
             pdu=output("decode", "pdu")),
        card("value-text", "core.cast", {"type": "text"},
             value=output("select", "value")),
        card("value-octets", "core.cast", {"type": "octets"},
             value=output("value-text", "value")),
        card("save-value", "file.write", {"path": str(value)},
             data=output("value-octets", "value")),
    ]

    def report_nodes(source):
        return [
            card("report", "vmf.report", pdu=output(source, "pdu")),
            card("serialize-report", "json.serialize", value=output("report", "value")),
            card("report-octets", "core.cast", {"type": "octets"},
                 value=output("serialize-report", "text")),
            card("save-report", "file.write", {"path": str(report)},
                 data=output("report-octets", "value")),
        ]

    path = flow_file(root, nodes + report_nodes("decode"))
    run(runner, "run", path)
    assert value.read_text() == "119"
    decoded = json.loads(report.read_text())
    assert decoded["profile"] == "C"
    assert [item["identity"]["number"] for item in decoded["messages"]] == [1, 2]
    assert [item["fields"][0]["value"] for item in decoded["messages"]] == [90, 119]

    packet.write_bytes(original + b"\x00")
    failure = subprocess.run([runner, "run", path], cwd=ROOT, text=True,
                             capture_output=True, timeout=TIMEOUT)
    assert f"VMF PDU has trailing input at byte {len(original)}" in failure.stdout, failure

    packet.write_bytes(bytes.fromhex("ef00000015000000"))
    inspect = card("inspect", "vmf.inspect-envelope", {"profile": "D"}, data=data)
    run(runner, "run", flow_file(root, [read, inspect] + report_nodes("inspect")))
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
            card("octets", "core.cast", {"type": "octets"},
                 value=output("xpath", "text")),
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
        with active(runner, path, "--events", str(count)) as proc:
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
    assert {"json", "xml", "layout", "field", "payload"} <= {
        type_["name"] for type_ in types
    }
    for suffix, args in [("linked", []), ("shared", options)]:
        source = root / "source.json"
        source.write_text('{"a/b":[0,18446744073709551615]}')
        target = root / (suffix + ".json")
        path = flow_file(root, [
            card("read", "file.read", {"path": str(source)}),
            card("text", "core.cast", {"type": "text"}, value=output("read", "data")),
            card("parse", "json.parse", text=output("text", "value")),
            card("select", "json.select", {"pointer": "/a~1b/1"},
                 value=output("parse", "value")),
            card("serialize", "json.serialize", value=output("select", "value")),
            card("octets", "core.cast", {"type": "octets"},
                 value=output("serialize", "text")),
            card("save", "file.write", {"path": str(target)}, data=output("octets", "value")),
        ])
        run(runner, *args, "run", path)
        assert target.read_text() == "18446744073709551615"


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


def lattice_json_nodes(snapshot=False, components=None):
    settings = {}
    if snapshot:
        settings["snapshot"] = True
    if components is not None:
        settings["components"] = components
    return [
        card("lattice", "lattice.entity.stream", settings or None),
        card("serialize", "json.serialize", value=output("lattice", "event")),
        card("octets", "core.cast", {"type": "octets"}, value=output("serialize", "text")),
    ]


def lattice_event(kind, alias=None):
    entity = {"entityId": "sim-demo-1"}
    if alias:
        entity["aliases"] = {"name": alias}
    return {"eventType": f"EVENT_TYPE_{kind}", "time": "2025-01-01T00:00:00.250Z",
            "entity": entity}


def lattice_snapshot(runner, root, module, server):
    for mode in ("snapshot", "empty"):
        dest = root / f"{mode}.json"
        path = flow_file(root, lattice_json_nodes(snapshot=True) + [
            card("save", "file.write", {"path": str(dest)}, data=output("octets", "value")),
        ])
        with lattice_server(server, root, mode) as (_state, environment, _fixture):
            with running(runner, "--module", module, "run", path, env=environment) as proc:
                rows = complete(proc)
        if mode == "empty":
            assert not rows and not dest.exists(), rows
        else:
            assert [(row["event"], row["status"]) for row in rows
                    if row["node"] == "lattice"] == [(1, "ok")], rows
            assert json.loads(dest.read_text()) == lattice_event("PREEXISTING", "Training fixture")


def lattice_components(runner, root, module, server):
    dest = root / "components.json"
    path = flow_file(root, lattice_json_nodes(
        snapshot=True, components=["aliases", "location", "geo_shape"]) + [
        card("save", "file.write", {"path": str(dest)}, data=output("octets", "value")),
    ])
    with lattice_server(server, root, "components") as (_state, environment, _fixture):
        with running(runner, "--module", module, "run", path, env=environment) as proc:
            rows = complete(proc)
    assert [(row["node"], row["status"]) for row in rows
            if row["node"] in ("lattice", "save")] == [
                ("lattice", "ok"), ("save", "ok")], rows
    assert json.loads(dest.read_text()) == lattice_event("PREEXISTING", "Training fixture")


def lattice_live(runner, root, module, server):
    dest = root / "unrelated-message"
    with bound_udp() as sink, bound_udp() as sender:
        with bound_udp() as reservation:
            port = reservation.getsockname()[1]
        path = flow_file(root, lattice_json_nodes() + [
            card("send", "udp.send", {"address": HOST, "port": sink.getsockname()[1]},
                 data=output("octets", "value")),
            card("unrelated", "udp.receive", {"address": HOST, "port": port}),
            card("save", "file.write", {"path": str(dest)}, data=output("unrelated", "data")),
        ])
        with lattice_server(server, root, "live") as (state, environment, fixture):
            with running(runner, "--module", module, "run", path, env=environment) as proc:
                wait_fixture_file(state / "quiet", fixture)
                children = Path(f"/proc/{proc.pid}/task/{proc.pid}/children").read_text().split()
                assert len(children) == 1, children
                wait_udp(proc, HOST, port)
                udp_send(sender, b"ready while Lattice is quiet", port)
                assert wait_fixture_file(dest, proc) == "ready while Lattice is quiet"
                (state / "resume").touch()
                payloads = [json.loads(sink.recv(65507)) for _ in range(4)]
                proc.terminate()
                rows = complete(proc)
            wait_fixture_file(state / "cancelled", fixture)
            assert not Path(f"/proc/{children[0]}").exists(), "subscriber was not reaped"

    assert payloads == [lattice_event("PREEXISTING", "Training fixture"),
                        lattice_event("PREEXISTING", "Training fixture"),
                        lattice_event("UPDATE", "Updated fixture"), lattice_event("DELETED")], payloads
    source_rows = [(row["node"], row["event"], row["status"]) for row in rows
                   if row["node"] in ("lattice", "unrelated")]
    assert source_rows == [("unrelated", 1, "ok")] + [
        ("lattice", event, "ok") for event in range(2, 6)
    ], rows


def lattice_auth(runner, root, module, server):
    path = flow_file(root, [card("lattice", "lattice.entity.stream")])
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


def main():
    scenario, runner, module, encoder, consumer, lattice_events_module, server = sys.argv[1:]
    with TemporaryDirectory(prefix="stream-acceptance-") as temp:
        root = Path(temp)
        cases = {
            "file": lambda: translate(runner, root),
            "udp": lambda: translate(runner, root, udp=True),
            "named-pipelines": lambda: named_pipelines(runner, root),
            "vmf-layouts": lambda: vmf_layouts(runner, root),
            "vmf-controls": lambda: vmf_controls(runner, root),
            "vmf-typed-decode": lambda: vmf_typed_decode(runner, root),
            "vmf-precedence": lambda: vmf_precedence(runner, root),
            "multicast": lambda: multicast(runner, root),
            "tak-xml": lambda: tak(runner, root, encoder, protobuf=False),
            "tak-protobuf": lambda: tak(runner, root, encoder, protobuf=True),
            "tak-named": lambda: tak(runner, root, encoder, protobuf=False, named=True),
            "tak-multiple": lambda: tak(runner, root, encoder, protobuf=False, multiple=True),
            "plugins": lambda: plugins(runner, root, module),
            "runtime": lambda: run(consumer, module),
            "lattice-snapshot": lambda: lattice_snapshot(runner, root, lattice_events_module, server),
            "lattice-components": lambda: lattice_components(runner, root, lattice_events_module, server),
            "lattice-live": lambda: lattice_live(runner, root, lattice_events_module, server),
            "lattice-auth": lambda: lattice_auth(runner, root, lattice_events_module, server),
        }
        cases[scenario]()


if __name__ == "__main__":
    main()
