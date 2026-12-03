# 上游源码锚点参考（`tc-mb/llama.cpp-omni`）

本文列出三份 TLA+ 规约在对照上游仓库 [`tc-mb/llama.cpp-omni`](https://github.com/tc-mb/llama.cpp-omni) 时锁定的源码位置。完整的三方协议对齐分析、边界结论与接入策略见 [三方协议对齐](../../docs/protocol-alignment.md)。

- **锁定提交**：[`7bee43349f06c1ba979b1e36fb2a3e914ae24ab0`](https://github.com/tc-mb/llama.cpp-omni/commit/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0)（`master`，`tag: b301`，PR #169，2026-11-30）
- **本地对照路径**：`~/workspace/llama.cpp-omni`

---

## 1. 关键源码锚点

| 协议职责 | 上游源码位置 | 关键符号 / 行号 |
|---|---|---|
| 构建目标 | [CMakeLists.txt](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/CMakeLists.txt#L75) | `omni` 库目标（依赖 `ggml`、`llama`、`llama-common`、`Threads`） |
| 编码并发与 LLM 串行 | [omni.cpp（encoder）](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L9398)、[prefill](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L9671)、[decode](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L9841)、[LLM worker](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L10144) | `duplex_encoder_thread_func`、`duplex_do_prefill_one`、`duplex_do_decode`、`duplex_llm_thread_func` |
| 跨片段与流式缓存 | [audition.cpp](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/audition.cpp#L1415)、[TTS generation](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L5672)、[duplex TTS worker](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L6242)、[T2W worker](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L8913)、[Token2WavSession](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/token2wav/token2wav-impl.h#L2213) | Whisper KV、TTS 累积位置与历史 token、25+3 Token2Wav 窗口缓冲 |
| Host ↔ Device 搬运路径 | [vision.cpp](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/vision.cpp#L2630)、[audition.cpp](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/audition.cpp#L1554)、[hidden 提取](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L1203)、[tts-condition-graph.cpp](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/tts-condition-graph.cpp#L271) | 当前 VPM/APM/LLM/TTS/T2W 之间仍通过 host buffer 中转，非全程设备零拷贝 |
| 滑窗、清理与中断入口 | [滑窗删除](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L3525)、[滑窗策略](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L3737)、[stop_speek/clean_kvcache](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/omni/omni.cpp#L11697)、[server break](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/server/server.cpp#L5950) | `SlidingWindowConfig`、`stop_speek`、`clean_kvcache`、`break_event` |
| Server 会话与传输协议 | [protocol.h](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/server/protocol.h)、[session.h](https://github.com/tc-mb/llama.cpp-omni/blob/7bee43349f06c1ba979b1e36fb2a3e914ae24ab0/tools/server/session.h) | `ProtocolMetrics`、`SessionManager`、`OmniSession` |

---

## 2. 上游未合入分支边界

2026-12-03 核查基线时，上游 PR [#170](https://github.com/tc-mb/llama.cpp-omni/pull/170)、[#171](https://github.com/tc-mb/llama.cpp-omni/pull/171)、[#172](https://github.com/tc-mb/llama.cpp-omni/pull/172) 尚未合并至上述 `master` 提交。若后续后端接入依赖 Metal 修复、DSpark 多模态或 LES non-UMA 特性并升级了基线，需同步更新本页与 [三方协议对齐](../../docs/protocol-alignment.md) 中的提交记录。
