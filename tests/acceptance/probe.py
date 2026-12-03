"""Synthetic transport and integration checks used by the Cucumber steps."""

from contextlib import contextmanager
import errno
import json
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
def active(runner, *args):
    with subprocess.Popen([runner, "run", *args], cwd=ROOT,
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


def main():
    scenario, runner, module, encoder, consumer = sys.argv[1:]
    with TemporaryDirectory(prefix="stream-acceptance-") as temp:
        root = Path(temp)
        cases = {
            "file": lambda: translate(runner, root),
            "udp": lambda: translate(runner, root, udp=True),
            "named-pipelines": lambda: named_pipelines(runner, root),
            "vmf-layouts": lambda: vmf_layouts(runner, root),
            "multicast": lambda: multicast(runner, root),
            "tak-xml": lambda: tak(runner, root, encoder, protobuf=False),
            "tak-protobuf": lambda: tak(runner, root, encoder, protobuf=True),
            "tak-named": lambda: tak(runner, root, encoder, protobuf=False, named=True),
            "tak-multiple": lambda: tak(runner, root, encoder, protobuf=False, multiple=True),
            "plugins": lambda: plugins(runner, root, module),
            "runtime": lambda: run(consumer, module),
        }
        cases[scenario]()


if __name__ == "__main__":
    main()
