#!/usr/bin/env python3
"""Run real C++ scenarios and replay their full snapshots against the TLA+ model.

No inference, automatic dependency download, or generated synthetic traces.
Exit 0 means every selected scenario reached its expected result and its complete
trace was accepted by the strict checker. Any failure/timeout is a nonzero exit.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import subprocess
import sys
import time


PROJECT = Path(__file__).resolve().parents[1]
SCENARIOS = (
    "normal", "normal_reverse", "listen", "interrupt_tts", "interrupt_t2w",
    "interrupt_render", "suspend", "close_in_flight", "fault", "quarantine", "slot_reuse",
)


def sha256(path):
    result = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def run_logged(command, path, timeout):
    started = time.monotonic()
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, encoding="utf-8", errors="replace",
                                timeout=timeout, check=False)
        output = result.stdout
        code = result.returncode
    except subprocess.TimeoutExpired as error:
        output = error.stdout or ""
        if isinstance(output, bytes):
            output = output.decode("utf-8", errors="replace")
        output += "\nERROR: execution timed out; this is not a pass.\n"
        code = None
    path.write_text(output, encoding="utf-8")
    return {"returncode": code, "seconds": round(time.monotonic() - started, 3)}, output


def check_outcome(name, summary, snapshots):
    problems = []

    def require(condition, message):
        if not condition:
            problems.append(message)

    final = snapshots[-1]["state"]
    events = [row["event"] for row in snapshots]
    kinds = [event["kind"] for event in events]
    expected_life = {"fault": "Failed", "quarantine": "Quarantined"}.get(name, "Closed")
    require(summary["scenario"] == name, "demo reported the wrong scenario")
    require(summary["life"] == final["life"] == expected_life, "wrong terminal state")
    require(summary["transitions"] + 1 == len(snapshots), "snapshot count differs from applied transitions")
    require(summary["admitted"] == final["admitted"] == 2, "input budget was not admitted as expected")
    require(summary["committed"] == final["committed"], "commit summary does not match trace")
    require(summary["accepted_audio"] == len(final["rendered"]), "accepted-audio summary does not match trace")
    require(summary["dropped_audio"] == sum(event["kind"] == "CommitRender" and event["detail"] == "Drop"
                                              for event in events), "dropped-audio summary does not match trace")
    jobs = final["jobs"]["$set"]
    require(summary["backend_outstanding"] == len(jobs), "backend and protocol job ownership differ")

    if name == "quarantine":
        require(bool(jobs), "quarantine must retain uncertain jobs")
        require("BeginSuspend" in kinds and kinds[-1] == "Quarantine", "quarantine checkpoint not reached")
        require(any(value == "Retiring" for _, value in final["slotState"]["$function"]),
                "quarantine unexpectedly released every slot")
    else:
        require(not jobs and final["renderPending"] == 0 and not final["audioQ"],
                "terminal state did not drain all jobs and audio descriptors")
        require(all(value == "Free" for _, value in final["slotState"]["$function"]),
                "terminal state still owns an intermediate slot")

    if name in ("normal", "normal_reverse", "slot_reuse", "suspend"):
        require(final["committed"] == 2 and summary["accepted_audio"] == 2,
                "expected both inputs and audio chunks to complete")
    if name == "listen":
        require(final["committed"] == 2 and not final["published"] and not final["rendered"],
                "Listen decisions unexpectedly produced audio")
        require(sum(event["kind"] == "CompleteLlm" and event["detail"] == "Listen" for event in events) == 2,
                "Listen branch did not run for both inputs")
    if name.startswith("interrupt_"):
        require(kinds.count("UserInterrupt") == 1, "interrupt action missing or duplicated")
        before_interrupt = snapshots[kinds.index("UserInterrupt") - 1]["state"]
        if name == "interrupt_render":
            require(before_interrupt["renderPending"] != 0 and summary["dropped_audio"] == 1,
                    "render cancellation window was not exercised")
        else:
            stage = "TTS" if name == "interrupt_tts" else "T2W"
            require(any(job["stage"] == stage for job in before_interrupt["jobs"]["$set"]),
                    f"interrupt did not overlap a {stage} job")
    if name == "suspend":
        require(all(kind in kinds for kind in ("BeginSuspend", "CompleteSuspend", "Resume")),
                "suspend/drain/resume sequence was not exercised")
    if name == "close_in_flight":
        require("RequestClose" in kinds and final["committed"] == 0,
                "close was not requested during uncommitted work")
        before_close = snapshots[kinds.index("RequestClose") - 1]["state"]
        require(any(job["stage"] == "LLM" for job in before_close["jobs"]["$set"]),
                "close did not overlap LLM work")
    if name == "fault":
        require("ReportFault" in kinds and final["stopReason"] == "Fault", "fault shutdown was not exercised")
    if name == "slot_reuse":
        require(final["slotLease"]["$function"] == [[1, 2]], "one-slot lease was not reused exactly once")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path, help="built omni_runtime_demo executable")
    parser.add_argument("--jar", type=Path, default=os.environ.get("TLA2TOOLS_JAR")
                        or PROJECT / "formal/.tools/tla2tools.jar")
    parser.add_argument("--output", type=Path, default=PROJECT / "verification/cpp-current")
    parser.add_argument("--scenario", choices=SCENARIOS, action="append", help="repeat to select cases; default: all")
    parser.add_argument("--timeout", type=float, default=60.0, help="seconds per command")
    args = parser.parse_args()
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be finite and positive")
    binary, jar, output = args.binary.expanduser().resolve(), args.jar.expanduser().resolve(), args.output.resolve()
    if not binary.is_file() or not jar.is_file():
        parser.error("--binary and --jar must refer to existing files")
    output.mkdir(parents=True, exist_ok=True)
    checker = PROJECT / "formal/scripts/check_trace.py"
    sources = sorted([*PROJECT.glob("include/omni/*.hpp"), *PROJECT.glob("src/*.cpp"),
                      PROJECT / "examples/omni_runtime_demo.cpp", Path(__file__).resolve(), checker,
                      PROJECT / "formal/specs/OmniDuplexRuntime.tla", PROJECT / "formal/specs/OmniTraceCheck.tla"])
    report = {
        "scope": "finite real C++ execution traces; not a proof of all implementation behaviors",
        "started_at_utc": datetime.now(timezone.utc).isoformat(),
        "platform": platform.platform(), "python": platform.python_version(),
        "binary_sha256": sha256(binary), "tla2tools_sha256": sha256(jar),
        "source_sha256": {str(path.relative_to(PROJECT)): sha256(path) for path in sources},
        "cases": [],
    }
    for name in args.scenario or SCENARIOS:
        folder = output / name
        folder.mkdir(parents=True, exist_ok=True)
        trace, config = folder / "trace.ndjson", folder / "trace.cfg"
        case = {"scenario": name, "passed": False}
        try:
            # Removing these generated files prevents a failed demo from reusing
            # an earlier run's successful trace or config as evidence.
            trace.unlink(missing_ok=True)
            config.unlink(missing_ok=True)
            case["demo"], demo_output = run_logged(
                [str(binary), "--scenario", name, "--trace", str(trace), "--config", str(config)],
                folder / "demo.log", args.timeout)
            if case["demo"]["returncode"] != 0:
                raise RuntimeError("C++ demo failed or timed out")
            summary = json.loads(demo_output)
            snapshots = [json.loads(line) for line in trace.read_text(encoding="utf-8").splitlines()]
            if not snapshots:
                raise RuntimeError("C++ demo produced an empty trace")
            case["summary"] = summary
            case["snapshots"] = len(snapshots)
            case["outcome_problems"] = check_outcome(name, summary, snapshots)
            case["checker"], checker_output = run_logged(
                [sys.executable, str(checker), str(trace), "--config", str(config), "--jar", str(jar),
                 "--timeout", str(args.timeout), "--log", str(folder / "tlc.log")],
                folder / "checker.log", args.timeout + 5)
            case["passed"] = case["checker"]["returncode"] == 0 and not case["outcome_problems"]
            case["trace_sha256"] = sha256(trace)
            case["config_sha256"] = sha256(config)
            print(f"{'PASS' if case['passed'] else 'FAIL'} {name}: {checker_output.strip()}", flush=True)
            if case["outcome_problems"]:
                print("  " + "; ".join(case["outcome_problems"]), flush=True)
        except (OSError, ValueError, KeyError, IndexError, TypeError, RuntimeError) as error:
            case["error"] = str(error)
            print(f"FAIL {name}: {error}", flush=True)
        report["cases"].append(case)
        report["passed"] = all(item["passed"] for item in report["cases"])
        (output / "results.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"{sum(case['passed'] for case in report['cases'])}/{len(report['cases'])} real C++ traces passed.")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
