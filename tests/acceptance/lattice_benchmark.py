#!/usr/bin/env python3
"""Compare the helper and async Lattice fixtures on the same Linux host."""

import argparse
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import tempfile
import time

from probe import ROOT, lattice_server, wait_fixture_file


UDP_WORKLOADS = {"quiet-udp", "track-udp", "route-udp"}
WORKLOADS = ("quiet-udp", "track-udp", "route-udp", "burst", "near-limit",
             "paused", "reconnect", "cancel")
LIVE = UDP_WORKLOADS | {"reconnect", "cancel"}
TRIALS = 3
SAMPLE_SECONDS = 0.025


def descendants(pid):
    found = set()
    pending = [pid]
    for parent in pending:
        children = Path(f"/proc/{parent}/task/{parent}/children")
        try:
            values = children.read_text().split()
        except (FileNotFoundError, ProcessLookupError):
            continue
        for value in values:
            child = int(value)
            if child not in found:
                found.add(child)
                pending.append(child)
    return found


def memory_kib(pid):
    try:
        start = Path(f"/proc/{pid}/smaps_rollup").read_text()
    except (FileNotFoundError, ProcessLookupError):
        return 0
    match = re.search(r"^Pss:\s+(\d+)\s+kB$", start, re.M)
    if not match:
        raise RuntimeError(f"cannot read proportional memory for PID {pid}")
    return int(match[1])


def sample_run(consumer, module, workload, root, server):
    with lattice_server(server, root, workload) as (state, env, fixture):
        env.pop("GRPC_TRACE", None)
        command = [consumer, module, workload, state]
        with subprocess.Popen(command, cwd=ROOT, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True) as runner:
            deadline = time.monotonic() + 22
            children = set()
            peak = 0
            paused = []
            try:
                while runner.poll() is None:
                    if time.monotonic() >= deadline:
                        raise TimeoutError(f"{workload} benchmark timed out")
                    current = descendants(runner.pid)
                    children.update(current)
                    pss = sum(memory_kib(pid) for pid in current | {runner.pid})
                    peak = max(peak, pss)
                    if (state / "paused").exists() and not (state / "resumed").exists():
                        paused.append(pss)
                    time.sleep(SAMPLE_SECONDS)
                stdout, stderr = runner.communicate()
                if runner.returncode:
                    raise RuntimeError(f"{workload} runner exited "
                                       f"{runner.returncode}: {stderr.strip()}")
            finally:
                if runner.poll() is None:
                    runner.kill()
                    runner.communicate()

        result = json.loads(stdout)
        if workload in LIVE:
            wait_fixture_file(state / "cancelled", fixture)
        if workload in {"track-udp", "route-udp"}:
            result["first_response_bytes"] = int(
                wait_fixture_file(state / "response-size", fixture))
        result["peak_combined_pss_kib"] = peak
        result["observed_child_processes"] = len(children)
        result["orphan_processes"] = [
            pid for pid in sorted(children) if Path(f"/proc/{pid}").exists()
        ]
        if workload == "paused":
            result["pause_pss_samples_kib"] = paused
        return result


def sample_lifecycle(consumer, module, root, server):
    with lattice_server(server, root, "lifecycle") as (state, env, _fixture):
        env.pop("GRPC_TRACE", None)
        command = [consumer, module, state]
        if "_async_" in module.name:
            command.append(module.parent / "libstream_lattice_provider_fixture.so")
        run = subprocess.run(command, cwd=ROOT, env=env,
                             capture_output=True, text=True, timeout=22)
        return {"returncode": run.returncode, "diagnostic": run.stderr.strip()}


def gate(workload, trials):
    failures = []
    large_max = 0
    for index, pair in enumerate(trials, start=1):
        helper, candidate = pair["helper"], pair["async"]
        label = f"{workload} trial {index}"
        if "error" in helper or "error" in candidate:
            for name, result in pair.items():
                if "error" in result:
                    failures.append(f"{label}: {name} {result['error']}")
            continue
        if candidate["poll_p99_ms"] > 5:
            failures.append(f"{label}: async poll p99 exceeds 5 ms")
        if workload in UDP_WORKLOADS:
            if candidate["udp_p99_ms"] > helper["udp_p99_ms"] + 2:
                failures.append(f"{label}: async UDP p99 exceeds helper by 2 ms")
        if workload == "quiet-udp":
            if not helper["observed_child_processes"]:
                failures.append(f"{label}: helper process was not observed")
        if workload == "paused":
            for backend, measurement in pair.items():
                if not measurement["upstream_stalled"]:
                    failures.append(f"{label}: {backend} finished sending during pause")
                if len(measurement["pause_pss_samples_kib"]) < 3:
                    failures.append(f"{label}: missing {backend} pause memory samples")
        if candidate["observed_child_processes"]:
            failures.append(f"{label}: async candidate created a child process")
        if helper["orphan_processes"] or candidate["orphan_processes"]:
            failures.append(f"{label}: a subscriber process survived teardown")
        if min(helper["peak_combined_pss_kib"], candidate["peak_combined_pss_kib"]) == 0:
            failures.append(f"{label}: missing process memory sample")
        large_max += candidate["poll_max_ms"] > 20
    if large_max >= 2:
        failures.append(f"{workload}: async max poll exceeds 20 ms in "
                        f"{large_max} trials")
    return failures


def print_trial(workload, index, pair):
    columns = []
    for name in ("helper", "async"):
        result = pair[name]
        if "error" in result:
            columns.append(f"{name} failed: {result['error']}")
            continue
        wire = (f" wire={result['first_response_bytes']} B"
                if "first_response_bytes" in result else "")
        columns.append(
            f"{name} p99={result['poll_p99_ms']:.3f} ms "
            f"max={result['poll_max_ms']:.3f} ms "
            f"UDP p99={result['udp_p99_ms']:.3f} ms "
            f"rate={result['lattice_events_per_second']:.1f}/s "
            f"PSS={result['peak_combined_pss_kib'] / 1024:.1f} MiB{wire} "
            f"pipeline={result['planned_pool_bytes']} B"
        )
    print(f"{workload} #{index} | {' | '.join(columns)}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--workload", choices=WORKLOADS, action="append")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    cache = (build / "CMakeCache.txt").read_text()
    if not re.search(r"^CMAKE_BUILD_TYPE:\w+=Release$", cache, re.M):
        parser.error("--build-dir must be a single-configuration Release build")
    fixtures = build / "src/lattice-fixture"
    modules = {
        "helper": fixtures / "stream_lattice_events_fixture.so",
        "async": fixtures / "stream_lattice_events_async_fixture.so",
    }
    consumer = build / "tests/acceptance/stream_lattice_benchmark"
    server = build / "tests/acceptance/lattice_fixture_server"
    lifecycle = build / "tests/acceptance/lattice_lifecycle_fixture"
    for executable in (*modules.values(), consumer, server, lifecycle):
        if not executable.is_file():
            parser.error(f"missing benchmark build product {executable}")

    workloads = args.workload or WORKLOADS
    report = {
        "platform": platform.platform(),
        "logical_cpus": os.cpu_count(),
        "build": str(build),
        "memory_sample_seconds": SAMPLE_SECONDS,
        "full_campaign": set(workloads) == set(WORKLOADS),
        "trials": {},
        "lifecycle": {},
        "failures": [],
    }
    with tempfile.TemporaryDirectory(prefix="stream-lattice-bench-") as tmp:
        for workload in workloads:
            entries = []
            for index in range(TRIALS):
                pair = {}
                order = ("helper", "async") if index % 2 == 0 else ("async", "helper")
                for name in order:
                    root = Path(tmp) / f"{workload}-{name}-{index}"
                    root.mkdir()
                    try:
                        pair[name] = sample_run(consumer, modules[name], workload,
                                                root, server)
                    except (RuntimeError, TimeoutError, ValueError, AssertionError) as exc:
                        pair[name] = {"error": str(exc)}
                entries.append(pair)
                print_trial(workload, index + 1, pair)
            report["trials"][workload] = entries
            report["failures"].extend(gate(workload, entries))
        for name, module in modules.items():
            root = Path(tmp) / f"{name}-lifecycle"
            root.mkdir()
            try:
                result = sample_lifecycle(lifecycle, module, root, server)
            except (TimeoutError, subprocess.TimeoutExpired) as exc:
                result = {"returncode": 1, "diagnostic": str(exc)}
            report["lifecycle"][name] = result
            if result["returncode"]:
                report["failures"].append(f"{name} lifecycle failed: "
                                          f"{result['diagnostic'] or result['returncode']}")

    report["candidate_passed"] = not report["failures"]
    output = args.output or build / "lattice-benchmark-results.json"
    output.write_text(json.dumps(report, indent=2) + "\n")
    print(f"Report: {output}")
    for violation in report["failures"]:
        print(violation)
    print("Gate: " + ("passed" if report["candidate_passed"] else "failed"))
    return bool(report["failures"])


if __name__ == "__main__":
    raise SystemExit(main())
