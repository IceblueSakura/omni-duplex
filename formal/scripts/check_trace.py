#!/usr/bin/env python3
"""Strict, finite trace replay against OmniDuplexRuntime using only stdlib.

Exit 0: complete match with Safety checked. Exit 1: REJECT (including malformed
data and unmatched prefixes). Exit 2: ERROR / timeout, which is never a pass.
"""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


PROJECT = Path(__file__).resolve().parents[1]
PARAMETERS = (
    "NumInputs", "NumSlots", "InputCapacity", "AudioCapacity", "MaxJobs",
    "InterruptBudget", "SuspendBudget", "AllowFaults",
)
STATE_FIELDS = {
    "life", "phase", "epoch", "interrupts", "suspends", "admitted", "committed",
    "input", "chunk", "chunkEpoch", "slotState", "slotOwner", "slotLease",
    "jobs", "audioQ", "renderPending", "published", "rendered",
    "dispatchCursor", "stopReason",
}
NUMBER_FIELDS = {
    "epoch", "interrupts", "suspends", "admitted", "committed",
    "renderPending", "dispatchCursor",
}
JOB_FIELDS = {"stage", "id", "epoch", "slot", "lease", "gate"}
PUBLICATION_FIELDS = {"id", "producedEpoch", "acceptedEpoch"}
IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\Z")


class FormatError(ValueError):
    pass


def object_pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise FormatError(f"duplicate JSON key: {key!r}")
        result[key] = value
    return result


def json_loads(text):
    def reject_constant(value):
        raise FormatError(f"non-JSON numeric constant: {value}")
    return json.loads(text, object_pairs_hook=object_pairs, parse_constant=reject_constant)


def literal_string(value):
    escapes = {"\\": "\\\\", '"': '\\"', "\n": "\\n", "\r": "\\r",
               "\t": "\\t", "\f": "\\f"}
    chars = []
    for char in value:
        if (ord(char) < 32 and char not in escapes) or 0xD800 <= ord(char) <= 0xDFFF:
            raise FormatError("string contains an unsupported control character or surrogate")
        chars.append(escapes.get(char, char))
    return '"' + "".join(chars) + '"'


def canonical(value):
    """Type-aware identity for duplicate detection, including tagged values."""
    if type(value) is bool:
        return ("bool", value)
    if type(value) is int:
        return ("int", value)
    if isinstance(value, str):
        return ("str", value)
    if isinstance(value, list):
        return ("seq", tuple(canonical(item) for item in value))
    if isinstance(value, dict):
        if set(value) == {"$set"}:
            return ("set", frozenset(canonical(item) for item in value["$set"]))
        if set(value) == {"$function"}:
            return ("function", frozenset((canonical(k), canonical(v))
                                         for k, v in value["$function"]))
        return ("record", tuple(sorted((key, canonical(val)) for key, val in value.items())))
    raise FormatError("only integers, booleans, strings, records, sequences and tagged sets/functions are supported")


def to_tla(value):
    if type(value) is bool:
        return "TRUE" if value else "FALSE"
    if type(value) is int:
        return str(value)
    if isinstance(value, str):
        return literal_string(value)
    if isinstance(value, list):
        return "<<" + ", ".join(to_tla(item) for item in value) + ">>"
    if not isinstance(value, dict):
        raise FormatError("null and floating-point values are not supported")
    if "$set" in value:
        if set(value) != {"$set"} or not isinstance(value["$set"], list):
            raise FormatError("a set must be exactly {\"$set\": [...]}" )
        items = value["$set"]
        rendered = [to_tla(item) for item in items]
        keys = [canonical(item) for item in items]
        if len(set(keys)) != len(keys):
            raise FormatError("duplicate member in tagged set")
        return "{" + ", ".join(rendered) + "}"
    if "$function" in value:
        if set(value) != {"$function"} or not isinstance(value["$function"], list):
            raise FormatError("a function must be exactly {\"$function\": [[key, value], ...]}" )
        pairs = value["$function"]
        if any(not isinstance(pair, list) or len(pair) != 2 for pair in pairs):
            raise FormatError("function entries must be [key, value] pairs")
        rendered = [(to_tla(key), to_tla(val)) for key, val in pairs]
        keys = [canonical(key) for key, _ in pairs]
        if len(set(keys)) != len(keys):
            raise FormatError("duplicate domain key in tagged function")
        if not rendered:
            return "[traceKey \\in {} |-> 0]"
        domain = "{" + ", ".join(key for key, _ in rendered) + "}"
        cases = " [] ".join(f"traceKey = {key} -> {val}" for key, val in rendered)
        return f"[traceKey \\in {domain} |-> CASE {cases}]"
    if not value or any(not IDENT.fullmatch(key) for key in value):
        raise FormatError("records must be nonempty and use TLA+ identifier field names")
    return "[" + ", ".join(f"{key} |-> {to_tla(val)}" for key, val in sorted(value.items())) + "]"


def exact_keys(value, keys, label):
    if not isinstance(value, dict) or set(value) != keys:
        found = sorted(value) if isinstance(value, dict) else type(value).__name__
        raise FormatError(f"{label}: expected fields {sorted(keys)}, found {found}")


def natural(value, label):
    if type(value) is not int or value < 0:
        raise FormatError(f"{label}: expected a nonnegative integer")


def function(value, count, value_type, label):
    exact_keys(value, {"$function"}, label)
    pairs = value["$function"]
    if not isinstance(pairs, list) or any(not isinstance(p, list) or len(p) != 2 for p in pairs):
        raise FormatError(f"{label}: expected an array of [key, value] pairs")
    keys = [p[0] for p in pairs]
    if any(type(key) is not int for key in keys) or sorted(keys) != list(range(1, count + 1)):
        raise FormatError(f"{label}: domain must contain each integer in 1..{count} exactly once")
    for key, item in pairs:
        if value_type is int:
            natural(item, f"{label}[{key}]")
        elif not isinstance(item, str):
            raise FormatError(f"{label}[{key}]: expected a string")


def validate_snapshot(snapshot, params):
    exact_keys(snapshot, {"state", "event"}, "Snapshot")
    state = snapshot["state"]
    event = snapshot["event"]
    exact_keys(state, STATE_FIELDS, "state")
    exact_keys(event, {"kind", "id", "detail"}, "event")
    natural(event["id"], "event.id")
    for key in ("kind", "detail"):
        if not isinstance(event[key], str):
            raise FormatError(f"event.{key}: expected a string")
    for key in NUMBER_FIELDS:
        natural(state[key], f"state.{key}")
    for key in ("life", "phase", "stopReason"):
        if not isinstance(state[key], str):
            raise FormatError(f"state.{key}: expected a string")
    for key, value_type in (("input", str), ("chunk", str), ("chunkEpoch", int)):
        function(state[key], params["NumInputs"], value_type, f"state.{key}")
    for key, value_type in (("slotState", str), ("slotOwner", int), ("slotLease", int)):
        function(state[key], params["NumSlots"], value_type, f"state.{key}")
    exact_keys(state["jobs"], {"$set"}, "state.jobs")
    if not isinstance(state["jobs"]["$set"], list):
        raise FormatError("state.jobs.$set: expected an array")
    for job in state["jobs"]["$set"]:
        exact_keys(job, JOB_FIELDS, "job")
        for key in ("id", "epoch", "slot", "lease"):
            natural(job[key], f"job.{key}")
        for key in ("stage", "gate"):
            if not isinstance(job[key], str):
                raise FormatError(f"job.{key}: expected a string")
    if not isinstance(state["audioQ"], list):
        raise FormatError("state.audioQ: expected a sequence array")
    for item in state["audioQ"]:
        natural(item, "state.audioQ item")
    for key in ("published", "rendered"):
        if not isinstance(state[key], list):
            raise FormatError(f"state.{key}: expected a sequence array")
        for record in state[key]:
            exact_keys(record, PUBLICATION_FIELDS, f"state.{key} item")
            for field, value in record.items():
                natural(value, f"state.{key}.{field}")
    to_tla(snapshot)  # Validate all literal values and set/domain uniqueness now.


def read_constants(path):
    constants = {}
    in_constants = False
    for line_number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("\\*", 1)[0].strip()
        if not line:
            continue
        header = re.match(r"^CONSTANTS?\b(.*)$", line)
        if header:
            in_constants = True
            line = header.group(1).strip()
            if not line:
                continue
        elif re.match(r"^[A-Z_]+\b", line) and "=" not in line:
            in_constants = False
        if not in_constants:
            continue
        match = re.fullmatch(r"([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(TRUE|FALSE|[0-9]+)", line)
        if not match:
            raise FormatError(f"config line {line_number}: only integer/boolean literal constant assignments are supported")
        name, value = match.groups()
        if name in constants:
            raise FormatError(f"duplicate config constant: {name}")
        constants[name] = True if value == "TRUE" else False if value == "FALSE" else int(value)
    if set(constants) != set(PARAMETERS):
        raise FormatError(f"config constants must be exactly {', '.join(PARAMETERS)}")
    for key in PARAMETERS:
        if key == "AllowFaults":
            if type(constants[key]) is not bool:
                raise FormatError("AllowFaults must be TRUE or FALSE")
        elif type(constants[key]) is not int or constants[key] < (0 if key.endswith("Budget") else 1):
            raise FormatError(f"invalid config value for {key}")
    return constants


def read_trace(path, params):
    snapshots = []
    for line_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip():
            raise FormatError(f"line {line_number}: blank lines are not trace events")
        try:
            value = json_loads(line)
            validate_snapshot(value, params)
        except (FormatError, json.JSONDecodeError, TypeError, ValueError) as exc:
            raise FormatError(f"line {line_number}: {exc}") from exc
        snapshots.append(value)
    if not snapshots:
        raise FormatError("trace is empty")
    return snapshots


def tlc_messages(output):
    pattern = re.compile(r"@!@!@STARTMSG (\d+):(\d+) @!@!@\r?\n(.*?)\r?\n@!@!@ENDMSG \1 @!@!@", re.S)
    return [(int(code), int(severity), body.strip()) for code, severity, body in pattern.findall(output)]


def run(args):
    params = read_constants(args.config)
    snapshots = read_trace(args.trace, params)
    jar = args.jar.expanduser().resolve() if args.jar else None
    if jar is None or not jar.is_file():
        raise RuntimeError("provide an existing tla2tools.jar with --jar or TLA2TOOLS_JAR")
    java = shutil.which("java")
    if java is None:
        raise RuntimeError("java is not installed or not on PATH")
    spec_dir = args.spec_dir.resolve()
    for name in ("OmniDuplexRuntime.tla", "OmniTraceCheck.tla"):
        if not (spec_dir / name).is_file():
            raise RuntimeError(f"missing specification: {spec_dir / name}")
    with tempfile.TemporaryDirectory(prefix="omni-trace-") as temporary:
        work = Path(temporary)
        for source in spec_dir.glob("*.tla"):
            if source.name != "TraceData.tla":
                shutil.copy2(source, work / source.name)
        data = "---------------- MODULE TraceData ----------------\n"
        data += "Trace == <<\n" + ",\n".join(to_tla(item) for item in snapshots) + "\n>>\n"
        data += "==================================================\n"
        (work / "TraceData.tla").write_text(data, encoding="utf-8")
        cfg = "INIT TraceInit\nNEXT TraceNext\nINVARIANTS\n    Safety\n    TraceNotComplete\nCHECK_DEADLOCK FALSE\nCONSTANTS\n"
        cfg += "".join(f"    {key} = {to_tla(params[key])}\n" for key in PARAMETERS)
        (work / "OmniTraceCheck.cfg").write_text(cfg, encoding="utf-8")
        command = [java, "-XX:+UseParallelGC", f"-Xmx{args.java_heap_mib}m", "-cp", str(jar),
                   "tlc2.TLC", "-tool", "-workers", "1", "-config", "OmniTraceCheck.cfg",
                   "OmniTraceCheck.tla"]
        try:
            result = subprocess.run(command, cwd=work, text=True, encoding="utf-8",
                                    errors="replace", stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, timeout=args.timeout, check=False)
        except subprocess.TimeoutExpired as exc:
            if args.log:
                output = exc.stdout or ""
                if isinstance(output, bytes):
                    output = output.decode("utf-8", errors="replace")
                args.log.write_text(output + "\nTRACE CHECK TIMED OUT\n", encoding="utf-8")
            raise RuntimeError(f"TLC timed out after {args.timeout:g}s; trace was NOT accepted") from exc
        output = result.stdout
        if args.log:
            args.log.write_text(output, encoding="utf-8")
        messages = tlc_messages(output)
        def is_witness(code, severity, body):
            return severity == 1 and (
                (code == 2110 and body == "Invariant TraceNotComplete is violated.")
                or (code == 2107 and body.startswith(
                    "Invariant TraceNotComplete is violated by the initial state:\n")))

        accepted = any(is_witness(*message) for message in messages)
        safety_failed = any("Invariant Safety is violated" in body for _, _, body in messages)
        finished = any(code == 2186 and severity == 0 and body.startswith("Finished in ")
                       for code, severity, body in messages)
        unexpected_error = any(severity == 1 and not is_witness(code, severity, body)
                               and not (code == 2121 and body == "The behavior up to this point is:")
                               for code, severity, body in messages)
        positions = []
        for code, severity, body in messages:
            if (code == 2217 and severity == 4) or is_witness(code, severity, body):
                positions.extend(int(value) for value in re.findall(r"(?m)^/\\ pos = ([0-9]+)$", body))
        complete_witness = positions == list(range(1, len(snapshots) + 1))
        # The exact named invariant is the acceptance witness. A timeout, parser
        # error, crash, no initial state, ordinary completion, or other nonzero
        # exit cannot substitute for that witness.
        if (accepted and complete_witness and not safety_failed and not unexpected_error
                and finished and result.returncode == 12):
            print(f"PASS: all {len(snapshots)} complete snapshots matched; Safety held; TraceNotComplete failed at the last snapshot.")
            return 0
        tool_error = result.returncode not in (0, 12)
        reason = "Safety invariant failed" if safety_failed else "no complete matching path"
        if args.verbose:
            print(output, file=sys.stderr, end="" if output.endswith("\n") else "\n")
        if tool_error:
            print(f"ERROR: TLC did not complete a trace check (exit {result.returncode}); trace was NOT accepted.", file=sys.stderr)
            return 2
        print(f"REJECT: {reason} (TLC exit {result.returncode}).", file=sys.stderr)
        return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path, help="NDJSON containing complete Snapshot records")
    parser.add_argument("--config", type=Path, default=PROJECT / "specs/OmniDuplexRuntime.cfg")
    parser.add_argument("--jar", type=Path,
                        default=os.environ.get("TLA2TOOLS_JAR") or PROJECT / ".tools/tla2tools.jar")
    parser.add_argument("--spec-dir", type=Path, default=PROJECT / "specs")
    parser.add_argument("--timeout", type=float, default=60.0)
    parser.add_argument("--java-heap-mib", type=int, default=512,
                        help="TLC Java heap in MiB (increase for long traces with full snapshots)")
    parser.add_argument("--log", type=Path, help="save raw TLC output to this file")
    parser.add_argument("--verbose", action="store_true", help="print TLC output on rejection")
    args = parser.parse_args()
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be finite and positive")
    if args.java_heap_mib <= 0:
        parser.error("--java-heap-mib must be positive")
    try:
        return run(args)
    except (FormatError, json.JSONDecodeError, UnicodeError) as exc:
        print(f"REJECT: malformed trace/config: {exc}", file=sys.stderr)
        return 1
    except (OSError, RuntimeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
