#!/usr/bin/env python3
"""Exercise the opt-in, pipeline-driven Lattice EventEngine on Linux."""

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
from tempfile import TemporaryDirectory

from probe import ROOT, lattice_server, wait_fixture_file


MODES = ("stock", "pipeline", "pipeline-manual-timer")
WORKLOADS = ("burst", "route-udp", "near-limit", "cancel", "reconnect")
COUNTS = {
    "burst": (1024, 0),
    "route-udp": (64, 250),
    "near-limit": (8, 0),
    "cancel": (0, 0),
    "reconnect": (64, 0),
}
LEGACY_TIMER = "SP_TEST_COOPERATIVE_LEGACY_TIMER"
TIMEOUT = 30


def run(command, env):
    # A timed-out strace can have a live inferior. Reap the entire fixture
    # process group in that case.
    with subprocess.Popen(command, cwd=ROOT, env=env, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          start_new_session=True) as proc:
        try:
            out, err = proc.communicate(timeout=TIMEOUT)
        except subprocess.TimeoutExpired as timeout:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            _, err = proc.communicate()
            raise RuntimeError(f"fixture timed out: {err.strip()}") from timeout
        if proc.returncode:
            raise RuntimeError(f"fixture exited {proc.returncode}: {err.strip()}")
        return out, err


def count_threads(trace):
    # Separate files per thread keep interleaved clone calls from being split
    # into unfinished and resumed lines. Count successful clones, even if gRPC
    # never names the new thread.
    created = set()
    traced = set()
    names = {}
    files = list(trace.parent.glob(trace.name + ".*"))
    if not files:
        raise RuntimeError("strace produced no thread trace")
    for file in files:
        tid = int(file.suffix[1:])
        traced.add(tid)
        for line in file.read_text().splitlines():
            if line.startswith(("clone(", "clone3(")) and "CLONE_THREAD" in line:
                result = re.search(r"\)\s+=\s+(\d+)(?:\s|$)", line)
                if result:
                    created.add(int(result[1]))
            name = re.match(r'prctl\(PR_SET_NAME, "([^"]+)"', line)
            if name:
                names[tid] = name[1]
    main_threads = traced - created
    if len(main_threads) != 1:
        raise RuntimeError(f"expected one traced runner process: {main_threads}")
    return main_threads.pop(), dict(Counter(names.get(tid, "unnamed")
                                            for tid in created))


def engine_reports(stderr):
    reports = []
    for line in stderr.splitlines():
        if line.startswith("EventEngine owner_tid="):
            reports.append({key: int(value) for key, value in
                            (part.split("=", 1) for part in line.split()[1:])})
    if not reports:
        raise RuntimeError("pipeline EventEngine did not report activity")
    for report in reports:
        if (min(report["ticks"], report["jobs"], report["connections"]) <= 0 or
                any(report[key] for key in ("other_tick_threads", "ready",
                                             "timers", "pending_connections"))):
            raise RuntimeError(f"unexpected EventEngine activity: {report}")
    if len({report["owner_tid"] for report in reports}) != 1:
        raise RuntimeError("EventEngine owner changed during the fixture")
    return reports


def exercise(mode, workload, directory, server, consumer, lifecycle, fixture,
             tracer):
    module, provider = fixture
    with lattice_server(server, directory, workload) as (state, env, process):
        env.pop("GRPC_TRACE", None)
        env.pop(LEGACY_TIMER, None)
        if mode == "pipeline-manual-timer":
            env[LEGACY_TIMER] = "1"

        if workload == "lifecycle":
            command = [lifecycle, module, state, provider]
        else:
            command = [consumer, module, workload, state]
        if workload == "burst":
            trace = directory / "threads"
            command = [tracer, "-ff", "-qq", "-e", "trace=clone,clone3,prctl",
                       "-o", trace, *command]
        out, err = run(command, env)

        result = {}
        if workload != "lifecycle":
            result = json.loads(out)
            observed = result["lattice_events"], result["udp_events"]
            if observed != COUNTS[workload]:
                raise RuntimeError(f"unexpected event counts: {observed}")
        if workload in {"route-udp", "cancel", "reconnect"}:
            wait_fixture_file(state / "cancelled", process)
        if workload == "route-udp":
            result["first_response_bytes"] = int(wait_fixture_file(
                state / "response-size", process))
        if mode != "stock":
            result["event_engine"] = engine_reports(err)
        if workload == "burst":
            main_tid, threads = count_threads(trace)
            result["traced_main_tid"] = main_tid
            result["threads_created"] = threads
            result["timing_traced"] = True
            if mode == "stock" and not threads.get("event_engine"):
                raise RuntimeError(f"stock EventEngine workers missing: {threads}")
            if mode != "stock" and any(report["owner_tid"] != main_tid
                                       for report in result["event_engine"]):
                raise RuntimeError("EventEngine did not run on the main thread")
            if mode == "pipeline" and threads != {"grpc_global_tim": 1}:
                raise RuntimeError(f"unexpected stock-timer threads: {threads}")
            if mode == "pipeline-manual-timer" and threads:
                raise RuntimeError(f"manual timer created threads: {threads}")
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path,
                        help="JSON report path (default: inside build directory)")
    parser.add_argument("--skip-lifecycle", action="store_true")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    tracer = shutil.which("strace")
    if not tracer:
        parser.error("strace is required to count SDK threads")

    acceptance = build / "tests/acceptance"
    server = acceptance / "lattice_fixture_server"
    consumer = acceptance / "stream_lattice_benchmark"
    lifecycle = acceptance / "lattice_lifecycle_fixture"
    stock = build / "src/lattice-fixture"
    experimental = build / "src/lattice-engine-fixture"
    standard_fixture = (stock / "stream_lattice_events_async_fixture.so",
                        stock / "libstream_lattice_provider_fixture.so")
    tick_fixture = (experimental / "stream_lattice_events_tick_fixture.so",
                    experimental / "libstream_lattice_tick_provider_fixture.so")
    for path in (server, consumer, lifecycle, *standard_fixture, *tick_fixture):
        if not path.is_file():
            parser.error(f"missing fixture {path}; build lattice_event_engine_experiment")

    workloads = WORKLOADS if args.skip_lifecycle else (*WORKLOADS, "lifecycle")
    report = {"results": {}, "failures": []}
    with TemporaryDirectory(prefix="lattice-event-engine-") as tmp:
        for mode in MODES:
            fixture = standard_fixture if mode == "stock" else tick_fixture
            results = report["results"][mode] = {}
            for workload in workloads:
                directory = Path(tmp) / f"{mode}-{workload}"
                directory.mkdir()
                try:
                    result = exercise(mode, workload, directory, server,
                                      consumer, lifecycle, fixture, tracer)
                except (AssertionError, OSError, RuntimeError, ValueError) as err:
                    report["failures"].append(f"{mode} {workload}: {err}")
                    results[workload] = {"error": str(err)}
                    print(f"{mode} {workload}: failed: {err}", flush=True)
                    continue
                results[workload] = result
                detail = ""
                if workload == "burst":
                    detail = f"; SDK threads {result['threads_created']}"
                print(f"{mode} {workload}: passed{detail}", flush=True)

    path = args.output or build / "lattice-event-engine-results.json"
    path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"Report: {path}")
    return bool(report["failures"])


if __name__ == "__main__":
    raise SystemExit(main())
