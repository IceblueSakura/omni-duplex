#!/usr/bin/env python3
"""Run the bounded TLC suite and optional invariant-directed mutation checks.

Examples (from any working directory):
  python path/to/scripts/download_tlc.py
  python path/to/scripts/check_models.py --mutations
  python path/to/scripts/check_models.py --jar /path/to/tla2tools.jar --timeout 120

Requires Python 3.9+ and a Java installation. Only the Python standard library
is used. Every TLC process runs in a disposable directory; specs are never
edited. A timeout, parse error, unexpected invariant failure, or unrecognized
TLC output is a failed check. Mutation checks must violate their exact target.
"""

import argparse
from datetime import datetime, timezone
import difflib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
from download_tlc import PROJECT_ROOT, TLC_RELEASE, TLC_SHA256, TLC_VERSION, sha256


NORMAL_CASES = (
    ("runtime_normal", "OmniDuplexRuntime", "OmniDuplexRuntime.cfg"),
    ("runtime_suspend", "OmniDuplexRuntime", "OmniDuplexRuntime_suspend.cfg"),
    ("runtime_fault", "OmniDuplexRuntime", "OmniDuplexRuntime_fault.cfg"),
    ("runtime_safety", "OmniDuplexRuntime", "OmniDuplexRuntime_safety.cfg"),
    ("kv_default", "KvInterleave", "KvInterleave.cfg"),
    ("kv_extended", "KvInterleave", "KvInterleave_extended.cfg"),
    ("streaming_default", "StreamingBoundaries", "StreamingBoundaries.cfg"),
    ("streaming_multi_unit", "StreamingBoundaries", "StreamingBoundaries.MultiUnit.cfg"),
)


def digest_text(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def replace_exact(text, before, after, count=1):
    actual = text.count(before)
    if actual != count:
        raise ValueError(
            f"Mutation no longer matches its source: expected {count} occurrences "
            f"of {before!r}, found {actual}"
        )
    return text.replace(before, after)


def edit_section(text, start, end, edit):
    first = text.index(start)
    last = text.index(end, first + len(start))
    return text[:first] + edit(text[first:last]) + text[last:]


def set_constant(config, name, value):
    result, count = re.subn(
        rf"(?m)^\s*{re.escape(name)}\s*=\s*[^\r\n]+$",
        f"    {name} = {value}", config,
    )
    if count != 1:
        raise ValueError(f"Expected exactly one constant {name} in the config")
    return result


def invariant_config(config, target, safety_spec=False):
    marker = re.search(r"(?m)^INVARIANTS?\b", config)
    if marker is None:
        raise ValueError("No INVARIANT(S) section found in the source config")
    result = config[:marker.start()]
    if safety_spec:
        result = replace_exact(result, "SPECIFICATION Spec", "SPECIFICATION SafetySpec")
    return result + f"INVARIANT {target}\nCHECK_DEADLOCK TRUE\n"


def make_case(name, model, config_name, module, config, target=None, description=""):
    return {
        "name": name, "model": model, "config_name": config_name,
        "module_text": module, "config_text": config,
        "expected_invariant": target, "description": description,
    }


def load_cases(specs_dir, include_mutations):
    cases = []
    for name, model, config_name in NORMAL_CASES:
        cases.append(make_case(
            name, model, config_name,
            (specs_dir / (model + ".tla")).read_text(encoding="utf-8"),
            (specs_dir / config_name).read_text(encoding="utf-8"),
        ))
    if not include_mutations:
        return cases

    def add_mutation(name, model, config_name, module, config, target, description):
        original = (specs_dir / (model + ".tla")).read_text(encoding="utf-8")
        if module == original:
            raise ValueError(f"Mutation {name} made no source change")
        case = make_case(name, model, config_name, module, config, target, description)
        case["original_module_text"] = original
        cases.append(case)

    model = "OmniDuplexRuntime"
    runtime = (specs_dir / (model + ".tla")).read_text(encoding="utf-8")
    runtime_config = (specs_dir / (model + ".cfg")).read_text(encoding="utf-8")
    add_mutation(
        "mutation_runtime_early_reclaim", model, model + ".cfg",
        replace_exact(runtime, "        /\\ Refs(p) = {}", "        /\\ TRUE"),
        invariant_config(runtime_config, "LeaseSafety", True), "LeaseSafety",
        "Permit reclamation while a device job still references the slot.",
    )
    add_mutation(
        "mutation_runtime_stale_render", model, model + ".cfg",
        replace_exact(
            runtime,
            'live == s.life = "Active" /\\ s.chunkEpoch[f] = s.epoch\n'
            '                   /\\ s.chunk[f] = "RenderPending"',
            'live == s.life = "Active"',
        ),
        invariant_config(runtime_config, "NoStaleRender", True), "NoStaleRender",
        "Remove epoch and cancellation revalidation at the render commit point.",
    )
    ordered_guard = (
        "        /\\ \\A earlier \\in 1..(f-1) :\n"
        "              s.chunkEpoch[earlier] = s.epoch =>\n"
        '              s.chunk[earlier] \\notin {"Hidden", "TTS", "Tokens", "T2W", "Ready"}\n'
    )
    add_mutation(
        "mutation_runtime_out_of_order", model, model + ".cfg",
        replace_exact(runtime, ordered_guard, ""),
        set_constant(invariant_config(runtime_config, "OrderedExactlyOnceRender", True),
                     "NumSlots", 2),
        "OrderedExactlyOnceRender", "Allow a later ready speech block to publish first.",
    )
    add_mutation(
        "mutation_runtime_buffered_epoch", model, model + ".cfg",
        replace_exact(runtime, "!.chunkEpoch[j.id] = IF live /\\ ~ready THEN 0 ELSE @", "!.chunkEpoch[j.id] = @"),
        invariant_config(runtime_config, "BufferedIsNotPublishable", True),
        "BufferedIsNotPublishable", "Leave an output epoch on a settled no-PCM completion.",
    )

    model = "KvInterleave"
    kv = (specs_dir / (model + ".tla")).read_text(encoding="utf-8")
    kv_config_name = "KvInterleave_extended.cfg"
    kv_config = (specs_dir / kv_config_name).read_text(encoding="utf-8")
    add_mutation(
        "mutation_kv_input_loss", model, kv_config_name,
        replace_exact(kv, "ledger' = Keep(ledger, SeqSet(ledger) \\ removed)",
                      "ledger' = Keep(ledger, OutputEvents \\ removed)"),
        invariant_config(kv_config, "AcceptedInputPreserved"), "AcceptedInputPreserved",
        "Incorrectly remove accepted input events during output cancellation.",
    )
    add_mutation(
        "mutation_kv_prefix_loss", model, kv_config_name,
        replace_exact(kv, "kv' = ExpectedKv", "kv' = Tail(ExpectedKv)"),
        invariant_config(kv_config, "SystemPrefixPreserved"), "SystemPrefixPreserved",
        "Omit the protected system prefix when rebuilding KV.",
    )
    stale_kv = replace_exact(kv, "/\\ job.revision = revision", "/\\ TRUE")
    stale_kv = replace_exact(
        stale_kv, 'Replay ==\n    /\\ recovery = "Recovering"\n    /\\ ~job.active',
        'Replay ==\n    /\\ recovery = "Recovering"\n    /\\ TRUE',
    )
    add_mutation(
        "mutation_kv_stale_commit", model, kv_config_name, stale_kv,
        invariant_config(kv_config, "NoStaleJobCommit"), "NoStaleJobCommit",
        "Bypass both the replay writer fence and completion revision check; "
        "either remaining defense can otherwise reject the stale job.",
    )

    model = "StreamingBoundaries"
    streaming = (specs_dir / (model + ".tla")).read_text(encoding="utf-8")
    streaming_config = (specs_dir / (model + ".cfg")).read_text(encoding="utf-8")

    def clear_chunk_tail(section):
        section = replace_exact(
            section, "    /\\ acousticQ' = Tail(acousticQ)",
            "    /\\ acousticQ' = Tail(acousticQ)\n    /\\ buffer' = <<>>",
        )
        return replace_exact(
            section, "part, conditionQ, buffer, eosSeen, produced, windows,",
            "part, conditionQ, eosSeen, produced, windows,",
        )

    add_mutation(
        "mutation_streaming_chunk_reset", model, model + ".cfg",
        edit_section(streaming, "TakeChunkEnd ==", "TakeTurnEnd ==", clear_chunk_tail),
        invariant_config(streaming_config, "StreamConservation"), "StreamConservation",
        "Incorrectly clear overlap/tail tokens at a condition chunk boundary.",
    )
    add_mutation(
        "mutation_streaming_stale_playback", model, model + ".cfg",
        replace_exact(streaming, "    /\\ Head(pcmQ).epoch = epoch\n", ""),
        invariant_config(streaming_config, "PlaybackSafety"), "PlaybackSafety",
        "Allow queued PCM from an invalidated epoch to play.",
    )
    add_mutation(
        "mutation_streaming_tail_loss", model, model + ".cfg",
        edit_section(
            streaming, "FlushTail ==", "PlayCurrent ==",
            lambda section: replace_exact(
                section, "tokens |-> buffer", "tokens |-> Slice(buffer, 1, Len(buffer) - 1)",
                count=2,
            ),
        ),
        invariant_config(streaming_config, "CoverageAndFlush"), "CoverageAndFlush",
        "Lose the last acoustic token during final tail flush.",
    )
    return cases


def parse_stats(log):
    result = {}
    counts = re.findall(
        r"([\d,]+) states generated, ([\d,]+) distinct states found, "
        r"([\d,]+) states left on queue\.", log,
    )
    if counts:
        for name, value in zip(("generated", "distinct", "remaining"), counts[-1]):
            result[name] = int(value.replace(",", ""))
    depth = re.findall(r"The depth of the complete state graph search is (\d+)\.", log)
    if depth:
        result["depth"] = int(depth[-1])
    version = re.search(r"^TLC2 Version ([^\r\n]+)", log, re.MULTILINE)
    if version:
        result["tlc_version"] = version.group(1)
    return result


def run_case(case, jar, java, timeout, output):
    case_dir = output / case["name"]
    case_dir.mkdir(parents=True, exist_ok=True)
    log_path = case_dir / "tlc.log"
    result = {
        "name": case["name"],
        "kind": "mutation" if case["expected_invariant"] else "model_check",
        "model": case["model"], "source_config": case["config_name"],
        "module_sha256": digest_text(case["module_text"]),
        "config_sha256": digest_text(case["config_text"]),
        "expected_invariant": case["expected_invariant"],
        "description": case["description"],
        "log": str(Path(case["name"]) / "tlc.log"),
        "timeout_seconds": timeout,
    }
    if case["expected_invariant"]:
        patch = "".join(difflib.unified_diff(
            case["original_module_text"].splitlines(keepends=True),
            case["module_text"].splitlines(keepends=True),
            fromfile="original/" + case["model"] + ".tla",
            tofile="mutated/" + case["model"] + ".tla",
        ))
        (case_dir / "mutation.patch").write_text(patch, encoding="utf-8")
        (case_dir / "mutation.cfg").write_text(case["config_text"], encoding="utf-8")

    start = time.monotonic()
    returncode = None
    timed_out = False
    with tempfile.TemporaryDirectory(prefix="omni-tla-") as temporary:
        work = Path(temporary)
        module_name = case["model"] + ".tla"
        config_name = case["model"] + ".cfg"
        (work / module_name).write_text(case["module_text"], encoding="utf-8")
        (work / config_name).write_text(case["config_text"], encoding="utf-8")
        command = [
            java, "-Xmx768m", "-XX:+UseParallelGC", "-cp", str(jar),
            "tlc2.TLC", "-workers", "1", "-seed", "1", "-fp", "0",
            "-metadir", "states", "-config", config_name, module_name,
        ]
        result["command_template"] = [
            "java", *command[1:4], "<TLA2TOOLS_JAR>", *command[5:]
        ]
        with log_path.open("w", encoding="utf-8") as log_file:
            try:
                process = subprocess.run(
                    command, cwd=work, stdout=log_file, stderr=subprocess.STDOUT,
                    timeout=timeout, check=False,
                )
                returncode = process.returncode
            except subprocess.TimeoutExpired:
                timed_out = True
            except OSError as error:
                result["execution_error"] = str(error)
    log = log_path.read_text(encoding="utf-8", errors="replace")
    result.update(parse_stats(log))
    result.update({
        "exit_code": returncode, "timed_out": timed_out,
        "elapsed_seconds": round(time.monotonic() - start, 3),
    })
    failures = re.findall(r"^Error: Invariant (\S+) is violated\.$", log, re.MULTILINE)
    result["violated_invariants"] = failures
    if timed_out:
        result["status"] = "timeout"
    elif "execution_error" in result:
        result["status"] = "execution_error"
    elif case["expected_invariant"]:
        expected = case["expected_invariant"]
        result["status"] = (
            "passed" if returncode == 12 and failures == [expected] else "failed"
        )
    else:
        result["status"] = (
            "passed" if returncode == 0 and "No error has been found." in log
            and not re.search(r"^Error:", log, re.MULTILINE) else "failed"
        )
    (case_dir / "case.json").write_text(
        json.dumps(result, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    return result


def write_results(path, report):
    temporary = path.with_suffix(".json.tmp")
    temporary.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    os.replace(temporary, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--jar", type=Path,
                        help="pinned TLC JAR; otherwise TLA2TOOLS_JAR or project .tools/tla2tools.jar")
    parser.add_argument("--java", default="java", help="Java executable (default: java)")
    parser.add_argument("--timeout", type=float, default=120.0,
                        help="timeout per TLC case in seconds (default: 120)")
    parser.add_argument("--output", type=Path, default=PROJECT_ROOT / "verification" / "local-run",
                        help="log/results directory (default: project verification/local-run)")
    parser.add_argument("--mutations", action="store_true", help="also run nine expected-failure mutation checks")
    parser.add_argument(
        "--case", action="append", dest="selected_cases", metavar="NAME",
        help="run only this exact case name; repeat to select several cases "
             "(mutation names also require --mutations)",
    )
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    jar = (args.jar or Path(os.environ.get("TLA2TOOLS_JAR", PROJECT_ROOT / ".tools" / "tla2tools.jar"))).expanduser().resolve()
    if not jar.is_file():
        parser.error("TLC JAR not found; run scripts/download_tlc.py, provide --jar, or set TLA2TOOLS_JAR")
    actual_hash = sha256(jar)
    if actual_hash != TLC_SHA256:
        parser.error(f"TLC SHA-256 mismatch; use pinned release {TLC_RELEASE}: expected {TLC_SHA256}, got {actual_hash}")
    java = shutil.which(args.java)
    if java is None:
        parser.error(f"Java executable not found: {args.java}")
    try:
        cases = load_cases(PROJECT_ROOT / "specs", args.mutations)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if args.selected_cases:
        selected = set(args.selected_cases)
        known = {case["name"] for case in cases}
        unknown = sorted(selected - known)
        if unknown:
            parser.error("unknown case(s): " + ", ".join(unknown)
                         + "; available: " + ", ".join(sorted(known)))
        cases = [case for case in cases if case["name"] in selected]
    output = args.output.expanduser().resolve()
    output.mkdir(parents=True, exist_ok=True)
    report = {
        "schema_version": 1,
        "started_at_utc": datetime.now(timezone.utc).isoformat(),
        "toolchain": {"release": TLC_RELEASE, "tlc_cli_version": TLC_VERSION, "jar_sha256": actual_hash},
        "mutations_requested": args.mutations, "case_count": len(cases),
        "requested_cases": args.selected_cases,
        "complete": False, "all_passed": False, "cases": [],
    }
    write_results(output / "results.json", report)
    for number, case in enumerate(cases, 1):
        print(f"[{number}/{len(cases)}] {case['name']}", flush=True)
        result = run_case(case, jar, java, args.timeout, output)
        report["cases"].append(result)
        write_results(output / "results.json", report)
        print(f"  {result['status'].upper()} ({result['elapsed_seconds']}s; "
              f"distinct={result.get('distinct', 'n/a')})", flush=True)
    report.update({
        "complete": True,
        "all_passed": all(case["status"] == "passed" for case in report["cases"]),
        "finished_at_utc": datetime.now(timezone.utc).isoformat(),
    })
    write_results(output / "results.json", report)
    passed = sum(case["status"] == "passed" for case in report["cases"])
    print(f"{passed}/{len(cases)} checks passed. Results: {output / 'results.json'}")
    return 0 if report["all_passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
