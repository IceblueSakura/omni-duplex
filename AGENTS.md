# Omni Duplex Runtime

C++20 / Metal / TLA+ full-duplex multimodal inference control core, sandboxed macOS Helper (`omni-duplex-helper`), and typed Swift host package (`OmniSessionHost`).

## Cross-Repo Context & Current Phase (Converged 2026-12-05)

- **Design authority (`../minicpm-design`):** Shared product/UX specification, `I1–I10` & `L1–L5` invariants, and DTCG tokens.
- **Primary desktop consumer (`../minicpm-macos`):** Standalone macOS 27 personal assistant (16 GiB+ MacBooks, 32 GiB Apple M5 benchmark) supporting specialized multi-model workflows (`MiniCPM5` / `MiniCPM-V` / `MiniCPM-o`), pinning this repo at `vendor/omni-duplex` behind `App/MiniCPM/Adapter/OmniDuplexAdapter.swift`.
- **Standalone parallel development is STOPPED (`1a2346e`):** Pre-integration milestones `F0-2` (`ack_playback` + `KvInterleave.tla`), `F0-3` (7-stage `UnitMetrics` + `closed.summary_metrics` + dynamic `footprint_bytes` + 6-stage `bundle_loading`), `F1-1a` (memory JPEG/PNG `kind=2` vision push + on-demand VPM load/unload), and `F1-1b` (`VisionPolicy` + 4-tier pressure ladder + `SystemPressureMonitor` + `L1VisionIndicator`) are complete and verified. Do NOT push speculative features (`F1-2`–`F2-3`, `P0–P2`) in isolation — all further engine adjustments are pulled strictly by real integration feedback recorded in `../minicpm-macos/docs/integration-and-roadmap.md`.

## Architectural & Safety Invariants

- **Single-control-thread atomic commits:** `omni::Runtime` validates preconditions and 14 safety checks on a private candidate snapshot before committing via `noexcept swap`. Keep `input_id`, `epoch`, `slot_lease`, and `kv_revision` strictly orthogonal.
- **Causal rollback fidelity:** Never slice raw KV rows mid-sequence after interruption without draining writer jobs and replaying retained causal sequence per `formal/specs/KvInterleave.tla`.
- **Pure in-memory by default:** Zero default disk writes for audio, video frames, transcripts, or traces outside explicit debug flags (`--debug-record-dir`). Never leak decrypted sandbox model paths outside the Helper bookmark boundary.
- **Media I/O belongs in the App:** `AVAudioEngine` / `VoiceProcessingIO` AEC, `L1` hardware capture truth, `L3` output-route pause, `ScreenCaptureKit` / camera capture, and dual-track conversation recording (`I9` / `I5` bypass) live exclusively in `../minicpm-macos/Packages/MiniCPMMacMedia`.
- **Truthful telemetry:** Report only actually measured stage timings, KV counters, `vision_frame`, and `task_vm_info.phys_footprint`. Omit unavailable fields — never fabricate `0`.
- **Repo hygiene & known negative results:**
  - Treat sibling `../llama.cpp-omni` (locked at `7bee433`) as read-only upstream; keep build patches inside `cmake/` and `integrations/llama-cpp-omni/`.
  - Keep `GGML_METAL_TENSOR_DISABLE=1` OFF (causes `+9.0 ms` regression on FP16 Token2Mel) and full-DiT Core ML ANE OFF (`ANECCompile() FAILED (11)` + `+780 MiB` RAM + `3.70 s` cold start).

## Verification Commands

- Pure C++ & TLA+ trace replay:
  - `cmake --preset debug && cmake --build --preset debug --parallel && ctest --preset debug --output-on-failure`
  - `python3 scripts/verify_cpp_traces.py --binary build/debug/omni_runtime_demo --output verification/cpp-current/debug`
  - `python3 formal/scripts/check_models.py --mutations --output verification/cpp-current/formal-models`
- Native engine (`OMNI_LLAMA_CPP_OMNI_SOURCE=../llama.cpp-omni`):
  - `cmake --preset native && cmake --build --preset native --parallel && ctest --preset native --output-on-failure`
- Swift Host package (model-free):
  - `swift test --package-path macos/SessionHost --scratch-path build/session-host`
- Real-model Helper & vision integration probes (requires local MiniCPM-o 4.5 weights + built `omni-duplex-helper`):
  - `python3 scripts/verify_duplex_helper.py --helper build/native/omni-duplex-helper --swift-host build/session-host/debug/omni-helper-check --upstream ../llama.cpp-omni --model "$MODEL" --output build/helper-smoke`
  - `python3 scripts/verify_vision_feasibility.py --helper build/native/omni-duplex-helper --upstream ../llama.cpp-omni --model "$MODEL" --output /tmp/omni-f1-1a-verify`
- Documentation language: Simplified Chinese in `README.md` and `docs/*.md` (preserving technical symbols, paths, and `[待实测]`); English in `AGENTS.md`.
