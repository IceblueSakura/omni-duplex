#!/usr/bin/env python3
"""Exercise the real MiniCPM-o audio backend and replay its Runtime traces."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import wave


PROJECT = Path(__file__).resolve().parents[1]


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def run_logged(command, log, timeout, expected_exit=0, *, cwd=None):
    with log.open("w", encoding="utf-8") as output:
        result = subprocess.run(command, cwd=cwd, stdout=output, stderr=subprocess.STDOUT, timeout=timeout)
    require(result.returncode == expected_exit, f"exit {result.returncode}, expected {expected_exit}: see {log}")


def snapshots(run):
    with (run / "runtime.ndjson").open(encoding="utf-8") as trace:
        return [json.loads(line) for line in trace]


def replay(run):
    run_logged([sys.executable, PROJECT / "formal/scripts/check_trace.py", run / "runtime.ndjson",
                "--config", run / "runtime.cfg", "--log", run / "tlc.log"],
               run / "trace-check.log", timeout=75)


def check_audio(path):
    with wave.open(str(path), "rb") as audio:
        require((audio.getnchannels(), audio.getsampwidth(), audio.getframerate()) == (1, 2, 24000),
                f"unexpected WAV format in {path}")
        frames = audio.getnframes()
        pcm = audio.readframes(frames)
        require(frames > 0 and len(pcm) == 2 * frames and any(pcm), f"empty, truncated or silent WAV: {path}")
    return frames


def inspect(run, mode):
    records = snapshots(run)
    terminal = records[-1]["state"]
    require(terminal["life"] == "Closed" and not terminal["jobs"]["$set"], f"{mode}: not closed and drained")
    require(terminal["committed"] == terminal["admitted"] == 5, f"{mode}: not all inputs were preserved")
    events = [record["event"] for record in records]
    accepted = [block["id"] for block in terminal["rendered"]]
    if mode != "normal":
        interrupt, = (i for i, event in enumerate(events) if event["kind"] == "UserInterrupt")
        previous, following = events[interrupt - 1], events[interrupt + 1]
        if mode == "t2w":
            require(previous["kind"] == "StartT2w" and following["kind"] == "CompleteT2w",
                    "t2w: interruption did not precede completion")
            stale = following["id"]
            require(all(block["id"] != stale for block in terminal["published"]), "t2w: stale PCM was published")
        else:
            require(previous["kind"] == "BeginRender" and following["kind"] == "CommitRender"
                    and following["detail"] == "Drop", "render: stale PCM was not dropped at commit")
            stale = following["id"]
        require(stale not in accepted and any(id_ > stale for id_ in accepted),
                f"{mode}: cancelled audio was rendered or no later input rendered")
        return accepted, stale, check_audio(run / "reply.wav")

    require(terminal["interrupts"] == 0 and len(accepted) >= 2, "normal: fixture did not exercise enough replies")
    return accepted, None, check_audio(run / "reply.wav")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=PROJECT / "build/native/omni_audio_run")
    parser.add_argument("--upstream", type=Path, required=True, help="locked checkout containing the audio fixtures")
    parser.add_argument("--model", type=Path, required=True, help="MiniCPM-o 4.5 LLM GGUF in its full model directory")
    parser.add_argument("--output", type=Path, required=True, help="new evidence directory")
    parser.add_argument("--bundle-probe", type=Path, help="also verify real in-process session reuse with this binary")
    parser.add_argument("--c-api-probe", type=Path, help="also exercise the memory PCM C ABI with this binary")
    parser.add_argument("--play", action="store_true", help="also play the streaming run through the macOS output device")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir()
    assets = args.upstream.resolve() / "tools/omni/assets"
    silence = out / "silence.wav"
    with wave.open(str(silence), "wb") as audio:
        audio.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
        audio.writeframes(bytes(32000))
    inputs = [assets / f"test_case/audio_test_case/audio_test_case_{i:04}.wav" for i in range(2)] + [silence] * 3
    base = [args.binary.resolve(), "--model", args.model.resolve(), "--reference",
            assets / "default_ref_audio/default_ref_audio.wav", "--startup-listen", "0"]
    command = base.copy()
    for input_ in inputs:
        command.extend(["--input", input_])

    normal = []
    for mode in ("normal", "t2w", "render"):
        run = out / mode
        interrupt = [] if mode == "normal" else ["--interrupt", mode]
        run_logged([*command, "--debug-record-dir", run, *interrupt], out / f"{mode}.log", timeout=180)
        accepted, stale, frames = inspect(run, mode)
        if mode == "normal":
            normal = accepted
            normal_frames = frames
        else:
            require(stale == normal[0] and accepted == normal[1:],
                    f"{mode}: expected to suppress only the first normal reply; baseline {normal}, rendered {accepted}")
            require(frames < normal_frames, f"{mode}: accepted WAV did not get shorter")
        replay(run)
        print(f"PASS {mode}: rendered={accepted} suppressed={stale} WAV frames={frames}; trace accepted", flush=True)

    run = out / "memory-only"
    run.mkdir()
    log = out / "memory-only.log"
    run_logged(command, log, timeout=180, cwd=run)
    text = log.read_text(encoding="utf-8", errors="replace")
    require(not list(run.iterdir()), f"memory-only: files created in {run}")
    require(re.search(rf"^terminal=Closed accepted_blocks={len(normal)} .* samples={normal_frames}$", text, re.M),
            "memory-only: accepted output differs from the recorded run")
    require(not re.search(r"^input=.* text=", text, re.M), "memory-only: decision text leaked into diagnostics")
    print(f"PASS memory-only: accepted {normal_frames} frames without files or decision text", flush=True)

    # The untreated run spoke and committed PCM at this exact input. Force
    # Listen only there, and check the real decoder's control trace (not a mute).
    force_id = normal[0]
    forced = base.copy()
    for i, input_ in enumerate(inputs, 1):
        forced.extend(["--input", input_])
        if i == force_id:
            forced.append("--force-listen")
    run = out / "force-listen"
    run_logged([*forced, "--debug-record-dir", run], out / "force-listen.log", timeout=180)
    records = snapshots(run)
    decision, = (row["event"] for row in records
                 if row["event"]["kind"] == "CompleteLlm" and row["event"]["id"] == force_id)
    terminal = records[-1]["state"]
    require(decision["detail"] == "Listen" and all(block["id"] != force_id for block in terminal["published"])
            and terminal["admitted"] == terminal["committed"] == len(inputs) and terminal["life"] == "Closed",
            "force-listen: the selected unit did not settle as Listen without PCM")
    replay(run)
    print(f"PASS force-listen: unit {force_id} changed from Speak to Listen; trace accepted", flush=True)

    # Low watermarks trigger actual KV moves in a short fixture. The same
    # history without a spoken turn must fall back to dropping whole units.
    for mode in ("turn", "unit"):
        run = out / f"kv-{mode}"
        run.mkdir()
        slide = [*base, "--kv-high-water", "120", "--kv-low-water", "100"]
        for input_ in inputs:
            slide.extend(["--input", input_])
            if mode == "unit":
                slide.append("--force-listen")
        log = out / f"kv-{mode}.log"
        run_logged(slide, log, timeout=180, cwd=run)
        text = log.read_text(encoding="utf-8", errors="replace")
        rows = [tuple(map(int, row)) for row in re.findall(
            r"^kv input=(\d+) used=(\d+) capacity=(\d+) system_preserved=(\d+) dropped_turns=(\d+) dropped_units=(\d+)$",
            text, re.M)]
        require([row[0] for row in rows] == list(range(1, len(inputs) + 1)) and not list(run.iterdir()),
                f"kv-{mode}: incomplete run or unexpected files")
        require(all(prefix == rows[0][3] and 0 < prefix <= used <= 120 < capacity
                    for _, used, capacity, prefix, _, _ in rows), f"kv-{mode}: capacity or system prefix changed")
        require(rows[-1][-1] > 0 and bool(rows[-1][-2]) == (mode == "turn")
                and any(a[1] > b[1] and b[1] <= 100 for a, b in zip(rows, rows[1:])),
                f"kv-{mode}: expected visible KV drop to low watermark by {mode}")
        print(f"PASS kv-{mode}: turns={rows[-1][-2]} units={rows[-1][-1]} with system prefix intact", flush=True)

    broken = out / "broken.wav"
    broken.write_bytes(b"not a WAV file\n")
    run = out / "fault"
    run_logged([*base, "--input", broken, "--debug-record-dir", run], out / "fault.log", timeout=180, expected_exit=1)
    records = snapshots(run)
    terminal = records[-1]["state"]
    require([row["event"]["kind"] for row in records[-3:]] == ["StartEncode", "ReportFault", "Quarantine"]
            and terminal["life"] == "Quarantined" and len(terminal["jobs"]["$set"]) == 1
            and not (run / "reply.wav").exists(), "fault: expected isolation without a false completion or WAV")
    replay(run)
    print("PASS fault: malformed input quarantined with its recorded Encode job; trace accepted", flush=True)

    run = out / "stream"
    log = out / "stream.log"
    playback = ["--play"] if args.play else []
    run_logged([*command, "--debug-record-dir", run, "--stream", *playback], log, timeout=180)
    accepted, _, frames = inspect(run, "normal")
    text = log.read_text(encoding="utf-8", errors="replace")
    windows = re.findall(r"^input=(\d+) windows=(\d+) final=([01]) frames=(\d+)$", text, re.MULTILINE)
    require(sum(int(final) for _, _, final, _ in windows) == 1
            and sum(final == "0" and int(count) > 0 for _, count, final, _ in windows) >= 2
            and windows[-1][2] == "1", "stream: expected regular windows on successive units and one tail flush")
    require("keeping KV cache" in text, "stream: pinned TTS did not keep cross-input state")
    if args.play:
        playback_frames = re.search(r"^coreaudio_frames=(\d+)", text, re.MULTILINE)
        require(playback_frames and int(playback_frames[1]) == frames, "CoreAudio did not receive every accepted frame")
    replay(run)
    print(f"PASS stream: rendered={accepted} WAV frames={frames}; ordered tail and trace accepted", flush=True)

    interrupted = out / "stream-interrupt"
    run_logged([*command, "--debug-record-dir", interrupted, "--stream", "--interrupt", "t2w"],
               out / "stream-interrupt.log", timeout=180)
    resumed, stale, _ = inspect(interrupted, "t2w")
    require(stale == accepted[0] and resumed == accepted[1:], "stream: new-epoch speech failed to restart after interrupt")
    replay(interrupted)
    print(f"PASS stream-interrupt: suppressed={stale} and rendered={resumed} after re-priming; trace accepted", flush=True)

    if args.bundle_probe or args.c_api_probe:
        units = []
        for i, path in enumerate(inputs):
            with wave.open(str(path), "rb") as audio:
                require((audio.getnchannels(), audio.getsampwidth(), audio.getframerate(), audio.getnframes())
                        == (1, 2, 16000, 16000), f"not a one-second PCM16LE unit: {path}")
                unit = out / f"bundle-{i}.pcm"
                unit.write_bytes(audio.readframes(16000))
                units.append(unit)
        for label, probe in (("bundle", args.bundle_probe), ("c-api", args.c_api_probe)):
            if not probe:
                continue
            run = out / label
            run.mkdir()
            log = out / f"{label}.log"
            run_logged([probe.resolve(), args.model.resolve(), assets / "default_ref_audio/default_ref_audio.wav",
                        *units], log, timeout=180, cwd=run)
            require(not list(run.iterdir()), f"{label}: probe wrote files in {run}")
            for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
                if line.startswith("PASS "):
                    print(line, flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(f"FAIL: {error}")
