# Omni 全功能补齐清单（第一阶段）

> **阶段策略声明（2026-12-05 收敛）**：`omni-duplex` 引擎预集成阶段的核心功能（`F0-2` / `F0-3` 与实时视觉运行时 `F1-1a` / `F1-1b`）均已落地并完成实机复验（`1a2346e`），**现已正式停止独立并行开发**。开发模式切换为 **App 接入与需求反馈驱动**：独立桌面产品仓 [`../minicpm-macos`](../../minicpm-macos/README.md)（围绕 16 GiB+ / 32 GiB M5 基准构建多模型按需分工个人助手，`omni-duplex` 承担全双工 Omni 赛道）优先推进 `F0-1` 接入联调，其余未勾选的 `P1`/`P2` 功能项与 [性能与内存优化清单](performance-roadmap.md) 全部由 `../minicpm-macos/docs/integration-and-roadmap.md` 中的真实使用反馈按需拉动，不再脱离客户端闭门硬堆功能。（`minicpm-design` 继续作为上层产品/交互/Token 权威规范源。）

---

## 1. 基线与参照依据

- **当前仓库基线（引擎预集成里程碑，含 `F0-2` + `F0-3` + `F1-1a` + `F1-1b`）**：
  - **控制与形式化内核**：`omni::Runtime` 单控制线程状态机（11 场景 TLC 严格重放）、`KvInterleave` 账本与写者围栏（`ack_playback` + 因果 KV 回滚/重放，18 项 TLA+ 模型/变异校验 + TLC 轨迹重放）、`VisionPolicy` 状态机（`ctest` 4/4）。
  - **纯音频与多模态运行时**：内存级 C11 接口（[duplex.h](../include/omni/duplex.h)，保持 v1/v2 二进制向后兼容）、Apple Silicon 纯音频全双工（APM KV 快照 + LLM Prefix Cache + Token2Mel FP16 + HiFi-GAN AMX/BLAS，10 分钟 610 单元 `<1s` 节拍，`~3.57–3.66 GiB` 稳态内存）、内存 JPEG/PNG 视觉推流（`od_session_push_media` / Helper `kind=2` 零落盘）、VPM 安全屏障按需加载（`~244–278 ms`）与卸载（`~3.8–4.9 ms` 立省 `~1.05–1.08 GiB`）、发声期自动降频、闲置自动卸载/重载与 4 档压力阶梯（`nominal -> fair -> serious -> critical/Suspend`，严守 `L2` 禁自动恢复）。
  - **常驻 Helper 与 Swift 宿主**：沙盒常驻 `omni-duplex-helper`、全量真实遥测（逐单元 7 阶段 `OD_UNIT_METRICS` + `vision_frame`、`closed.summary_metrics`、动态 `footprint_bytes` / `get_status`、6 阶段 `bundle_loading`）、强类型 [ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift)、[SystemPressureMonitor.swift](../macos/SessionHost/Sources/OmniSessionHost/SystemPressureMonitor.swift)（macOS `ProcessInfo` 热/低电量监听）与 `L1VisionIndicator`（Swift XCTest 13/13）。
- **对照权威基线**：
  - 冻结核准需求与 M1–M3 里程碑：[需求与会话契约](requirements-and-duplex-session.md)
  - 常驻 Helper 协议边界：[常驻 Helper 与内存帧协议](helper-protocol.md)
  - 形式化打断 KV 规约：[KV 交错回滚规约](../formal/specs/KvInterleave.tla)
  - 上游全功能面对照：[llama.cpp-omni](file:///Users/sakura/workspace/llama.cpp-omni/tools/omni/omni.h)（锁定提交 `7bee433`，含视觉多切片、`user_text` 混合输入、动态音色克隆与 `simplex` 单工推理）

---

## 2. 当前能力 vs Omni 全功能差距总览

| 维度 | 当前已具备（`F0-2` + `F0-3` + `F1-1a/b` 后） | 距离完整 MiniCPM-o 4.5 / Omni 的核心缺口（按 App 反馈拉动） |
| :--- | :--- | :--- |
| **多模态视觉与混合输入** | 1. C ABI `od_session_push_media`、Helper `kind=2` 内存 JPEG/PNG 推流与 Swift `pushMedia`（支持 `overlap_encode=1` 与 `KvInterleave` 视觉回滚）；<br>2. 运行期 VPM 按需加载/卸载（含会话中途 4 ms 回收 `~1.05 GiB`）；<br>3. `VisionPolicy` 自动发声降频、闲置自动卸载/重载、4 档热/电量压力阶梯、`L1` 逐帧遥测与 macOS `SystemPressureMonitor` | 1. App 侧摄像头取景预览 UI 与 macOS `ScreenCaptureKit` 屏幕共享采集（归 `../minicpm-macos/Packages/MiniCPMMacMedia` 与 `MiniCPMDuplexUI`）；<br>2. 高清多切片视觉（当前固定 `vision_set_max_slice_nums(..., 1)` 单 overview）；<br>3. 双工会话内实时用户文本注入（上游 `omni_embeds.user_text`）。 |
| **音色克隆与非双工模式** | 加载 `ModelBundle` 时绑定单一参考音频与 `<token2wav_model_dir>/prompt_cache.gguf`（[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)） | 1. 无法在会话间或运行期动态切换说话人音色，也无法对任意参考音频即时生成语音克隆缓存（上游 `Token2Mel::start_stream_with_prompt`）；<br>2. 缺少同权重底座下的单工多轮（`TurnBasedSession`）文字、单图/多图、视频问答、音频转写（ASR）、`regenerate` / `continue` 等非双工模式（注：在 `minicpm-macos` 多模型架构下，日常写脚本/识图亦可按需显式切换专才模型如 `MiniCPM5` / `MiniCPM-V`，同底座单工需求按实际切换成本反馈决定优先级）。 |
| **全双工语义与遥测闭环** | 手动 `OD_INTERRUPT`、`OD_FORCE_LISTEN_ON/OFF`、`Suspend/Resume`、`ack_playback` + [KvInterleave.tla](../formal/specs/KvInterleave.tla) 因果回滚、逐单元 `unit_metrics`（含 `vision_frame`）、`closed.summary_metrics`、动态 `footprint_bytes`、`get_status` 与 6 阶段 `bundle_loading` | 1. App 侧 M1 门禁 2–6（`VoiceProcessingIO` 外放 AEC、`L1–L5`、20 分钟音频长稳、双轨导出 `I9` 与临时对话 `I5`）待 `../minicpm-macos` 接入联调闭环；<br>2. 缺少客户端自动语音打断（VAD / barge-in）。 |
| **架构收敛与跨平台** | Mac 沙盒常驻 Helper + C11 内存 ABI 可独立运行并产出 Swift Package | 1. P0 过渡入口（`run.cpp --session` / [SessionSupervisor.swift](../macos/SessionHost/Sources/OmniSessionHost/SessionSupervisor.swift)）与 M1 常驻接口并存；<br>2. 仍通过 CMake overlay 耦合固定上游提交 `7bee433`（Layer 1 解耦），未进入可替换算子层（Layer 2/3）；<br>3. iOS 进程内构建与 8 GiB 机型 Jetsam 预算尚未真机验证。 |

---

## 3. 分阶段功能完善清单

### P0：闭环 M1 真实可用全双工（当前最高优先级）

#### `F0-1`：`minicpm-macos` 接入强类型 Swift API 并闭环 M1 验收门 2–6
- **目标**：在独立桌面仓 [`../minicpm-macos`](../../minicpm-macos/README.md) 将 `vendor/omni-duplex` 推进至 `1a2346e`，完成 `OmniDuplexAdapter` 与 [ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift) / [ResidentHelperHost.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperHost.swift) 的完整对接，在真实 macOS 沙盒 `.app` 中跑通 M1 全部 6 道验收门，并打通实机需求反馈闭环。
- **涉及模块**：`minicpm-macos`（`App/MiniCPM/Adapter/OmniDuplexAdapter.swift`、`Packages/MiniCPMMacMedia`、`Packages/MiniCPMDuplexCore`、`Packages/MiniCPMDuplexUI`）、`omni-duplex` Swift Host、Helper 协议事件消费。
- **核心交付**：
  1. 对接强类型 `SessionOptions`、`UnitMetrics`（含 `vision_frame`）、`closed.summary_metrics`、动态 `footprint_bytes`、`ack_playback`、`VisionPolicy` 与 `SystemPressureMonitor`（按 `minicpm-design` 规则缺失字段保持隐藏，绝不填 `0`）。
  2. 在 `MiniCPMMacMedia` 完成外放 AEC（`VoiceProcessingIO`）与耳机热拔插 CoreAudio 监听（`Suspend -> L1/L2 -> Resume`）链路联调（门 4）。
  3. 验证 ≥ 20 分钟持续音频双工长会话稳态与双轨时间轴录制（`I9`）及临时对话零残留审计（`I5`）（门 3、门 5）。
- **验收标准**：[requirements-and-duplex-session.md](requirements-and-duplex-session.md#61-m1macos-全双工纯语音完整闭环当前首要目标) 中 M1 门 1–6 在 Finder 启动的签名沙盒 `.app` 下全部实测通过；接入过程中暴露的引擎需求统一登记到 `../minicpm-macos/docs/integration-and-roadmap.md`。

#### `F0-2`（已完成）：在 C++ 引擎与 Helper 协议中落地 `KvInterleave.tla`
- **目标**：补全全双工打断后的因果上下文一致性，避免模型以为“自己已经说完了未播出的句子”。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp)、[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)、[main.cpp](../macos/Helper/main.cpp)、[ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift)、[KvInterleave.tla](../formal/specs/KvInterleave.tla)。
- **核心交付**：
  1. 在 C ABI 与 Helper 协议中增加 `ack_playback(session_id, epoch, played_frames)` 上行反馈，精确记录播放头确认已播出的助手 PCM 帧边界与对应文本 token 前沿。
  2. 为每次 `Speak` 单元保留分段映射（文本 token ↔ TTS / T2W 输出帧区间）与可回退 KV 水位标记（`kv_revision`）。
  3. 发生 `UserInterrupt` 时，将尚未播放的助手文本 token 从 LLM KV 中精确裁剪，同时保留已播部分与打断期间已受理的用户音频/语义穿插顺序并重放。
  4. 为 C++ 状态转移补充对应轨迹导出与 TLC 重放校验（对照 `KvInterleave.cfg` / `KvInterleave_extended.cfg`）。
- **验收标准**：打断测试中模型不再续接或引用“被截断且用户未听见”的半句内容；100% 轨迹通过 `KvInterleave.tla` 模型检查重放。
- **与性能衔接**：KV 裁剪与重放引入的额外 Prefill/回退代价，后续通过 `OD_UNIT_METRICS` 中的 `llm_prefill_ms` 监控。

#### `F0-3`（已完成）：补全生命周期汇总与资源真实遥测
- **目标**：消除会话级可观测性盲区，满足长会话诊断与 M1 门 6 真实性要求。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp)、[main.cpp](../macos/Helper/main.cpp)、[helper-protocol.md](helper-protocol.md)。
- **核心交付**：
  1. `closed` 事件携带 `summary_metrics`（总单元数、`speak/listen/dropped_turns` 计数、首音延迟、P50/P95 决策与端到端延迟、平均与峰值水位）。
  2. 在会话期间周期性（或响应按需查询）采样并上报当前 Helper 进程真实 `phys_footprint`（`helper_footprint_bytes`），不再仅停留在 `bundle_ready` 静态值。
  3. 为 `bundle_loading` 补齐分组件真实进度（LLM / APM / TTS / Token2Wav / Warmup）而非固定阶段占位。
- **验收标准**：`verify_duplex_helper.py` 与 Swift XCTest 验证 `closed.summary_metrics`、`bundle_loading` 多阶段事件与动态内存上报非空且数值真实。

---

### P1：补齐 M2 / M3 Omni 核心多模态、音色与交互能力

#### `F1-1a`（已完成）：实时视觉推流 + VPM 按需加载/卸载 + 最小分级可行性验证
- **目标**：先不强求一次性覆盖全部温控/电量产品策略与屏幕共享细节，而是快速打通内存级视觉推流、VPM 运行期动态加载/卸载与最小可行分级控制面，实测 Apple Silicon 上视觉编码延迟、内存涨落、卸载回收效果及 1 fps / 降频节拍极限，为后续产品细化提供真实数据依据。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp)、[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)、[staged-kernels.inc](../integrations/llama-cpp-omni/staged-kernels.inc)、[main.cpp](../macos/Helper/main.cpp)、[ResidentHelperHost.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperHost.swift)、[ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift)。
- **核心交付**：
  1. **内存级视觉推流**：新增 `od_session_push_media`（保持既有 `od_session_push` 零破坏兼容），扩展 Helper 二进制帧 `kind=2` 尾部可选 `image_bytes`（JPEG/PNG 内存字节，无需落盘）与 Swift `pushPCM(_:imageBytes:)`，并通过内存 `vision_image_load_from_bytes` + `encode_image_with_vision_chunks`（1-slice overview）写入 `Encoded.overview` 与真实 `OD_METRIC_VPM`（`ms_vpm`）。
  2. **VPM 动态按需加载与卸载**：`od_bundle_open` 默认保持纯音频（不强制常驻 1.1 GiB VPM）；提供安全屏障保护的按需加载/卸载接口（Bundle 空闲态或会话中 `Encode` 空闲边界均可执行，卸载不销毁 LLM KV 与音频会话），经 `status` / `vision_state` 实时上报 `vision_loaded` 与 `footprint_bytes`。
  3. **最小可行分级控制（先验证能力边界）**：提供显式可控的 3 档视觉模式（配合既有 `suspend` 形成 4 档验证阶梯）：
     - `full`（1 fps，每单元编码图像帧）；
     - `throttled`（按步长抽帧，默认每 3 单元编码 1 帧，跳过单元不伪造 `ms_vpm`）；
     - `audio_only`（忽略/丢弃图像帧并在安全边界立即卸载 VPM 回收内存，保留音频会话继续运行）。
  4. **实测可行性探针**：基于上游 `duplex_omni_test_case` 真实音视频样本，实测 VPM 加载/卸载耗时与 `phys_footprint` 变化、`full` vs `throttled` vs `audio_only` 各阶段 `unit_metrics`（含与 `overlap_encode`、`KvInterleave` 回滚共存表现）。
- **验收标准**：实机跑通“纯音频加载 → 按需加载 VPM → `full` 视觉推流 → 降档 `throttled` → 降档 `audio_only` 卸载 VPM 回收内存 → 保留上下文继续音频对话”全链路，并产出实测数据基线。

#### `F1-1b`（仓库内运行时已完成；App 侧 GUI 采集待跨仓联调）：自动降载策略、`L1` 边界与屏幕共享
- **目标**：基于 `F1-1a` 实测极限，完善自动降载策略、系统压力感知与 `L1` 真实边界。
- **已完成（`omni-duplex` 仓库内）**：
  - 脱离模型的 `VisionPolicy` 状态机（[vision_policy.hpp](../include/omni/vision_policy.hpp) / [vision_policy.cpp](../src/vision_policy.cpp)），支持发声期自动降频（`auto_throttle_while_speaking`）、无图闲置自动卸载/按需重载（`idle_unload_units`）与 4 档压力阶梯（`nominal -> fair/throttled -> serious/audio_only 卸载 VPM -> critical/Suspend`，且恢复 `nominal` 时遵守 `L2` 绝不自动恢复）。
  - C ABI（`od_session_set_vision_policy` / `od_session_set_pressure` / `od_session_vision_detail`）、Helper v1、逐单元 `vision_frame`（`encoded` / `skipped_throttled` / `skipped_audio_only`）真实 `L1` 遥测，以及 macOS `OmniSessionHost` 中的 `SystemPressureMonitor`（监听 `ProcessInfo.thermalState` + `isLowPowerModeEnabled`）与 `L1VisionIndicator`。
- **待跨仓联调（`../minicpm-macos` App 侧）**：摄像头取景预览 UI 与 macOS `ScreenCaptureKit` 屏幕共享采集接入。
- **与性能衔接**：如后续要在发声期间也持续维持 `1 fps` 且 `<1.0 s`，需联动 [性能与内存优化清单](performance-roadmap.md) 中的 `P1-1`（VPM/子模块离线量化）与 `P0-1`（M1.5 单元内流式流水线）。

#### `F1-2`：动态参考音色切换与任意参考音频即时音色克隆
- **目标**：支持产品层多音色切换与用户自定义声音克隆，不再受限于构建期预烘焙的单一 `prompt_cache.gguf`。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)、[model-files.hpp](../integrations/llama-cpp-omni/model-files.hpp)、[staged-token2wav.inc](../integrations/llama-cpp-omni/staged-token2wav.inc)。
- **核心交付**：
  1. 在 `ModelBundle` 中允许多个预置音色或多路参考音频按需切换，而不必销毁重载整个 LLM / APM / TTS 权重包。
  2. 在 `od_session_options` 或会话配置阶段支持指定 `reference_audio_path` / 内存参考音频 WAV，调用上游 `Token2Mel::start_stream_with_prompt` 路径即时提取并内存缓存 `PromptBundle`（而非写死读取 `<token2wav_model_dir>/prompt_cache.gguf`）。
  3. 在不落盘的前提下对已计算过的参考音频指纹做会话内 LRU 内存缓存，兼顾首次生成与二次切换速度。
- **验收标准**：同一常驻 `ModelBundle` 连续创建两个使用不同参考音色的 `DuplexSession`，音色切换生效、`second_ready_ms` 维持低延迟且容器内无新增缓存文件写盘。

#### `F1-3`：高清多切片视觉、双工文本注入与自动 VAD / Barge-in
- **目标**：补足复杂场景交互能力，使其对齐上游 MiniCPM-o 4.5 的多模态对话上限。
- **涉及模块**：[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)、[engine.hpp](../integrations/llama-cpp-omni/engine.hpp)、[duplex.h](../include/omni/duplex.h)、[duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp)。
- **核心交付**：
  1. **高清多切片视觉**：将 `vision_set_max_slice_nums` 从固定 `1` 改为由能力配置/帧类型动态控制（常规 `1 fps` 用 1 slice overview 保节拍，“定格看细节/读屏”场景可按需启用多 slice 高清编码）。
  2. **双工会话内文本注入**：支持用户在语音通话途中发送文本补充说明或指令（对应上游 `omni_embeds.user_text`），由当前控制状态机在下一个安全单元边界纳入 Prefill。
  3. **自动语音打断（VAD / Barge-in）**：在客户端或引擎侧配合外放参考信号提供可控灵敏度 VAD 触发器，从“仅手动按键/先听我说”升级为支持自然抢话打断，并与 `F0-2` 的 `KvInterleave` 回滚无缝衔接。
- **验收标准**：多切片静态图细字识别准确度显著高于单切片 overview；通话中注入文本可即时影响下一单元模型回答；用户说话超过阈值可自动触发 `UserInterrupt`。

#### `F1-4`：同权重底座扩展 `TurnBasedSession`（单工 Omni 多模式）
- **目标**：对齐 M3 目标，让文字聊天、图文问答、视频摘要、ASR 转写与全双工通话共享同一 `ModelBundle`，免除模型重复加载。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)、[main.cpp](../macos/Helper/main.cpp)、[ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift)。
- **核心交付**：
  1. 在 `od_bundle` 上新增 `TurnBasedSession` API（与 `DuplexSession` 互斥租用同一 GPU/slot 资源，遵守 `I4` 排空后再切换），支持纯文本、单图/多图、离线视频片段与音频输入（转写/语音问答）。
  2. 支持流式文本 delta 输出、可选语音合成输出，以及单工会话下的 `regenerate` / `continue`（对应上游 `media_type` 0/1/2 与 `_simplex` 生成控制）。
  3. 建立统一的系统状态切换守卫：从全双工切换至单工或切换模型系列（如 MiniCPM-V）时必须等待 `jobs == 0` 再交出槽位。
- **验收标准**：同一常驻 Helper 无需重启即可在 `DuplexSession` 与 `TurnBasedSession` 间多次往返切换，内存增量仅限会话 KV 上下文。

---

### P2：架构收敛、解耦演进与跨平台

#### `F2-1`：收敛退役 P0 旧双轨过渡代码
- **目标**：消除同一仓库内两套进程协议与推理入口并存的维护成本。
- **涉及模块**：[run.cpp](../integrations/llama-cpp-omni/run.cpp)（`--session` 分支）、[SessionSupervisor.swift](../macos/SessionHost/Sources/OmniSessionHost/SessionSupervisor.swift)、[session-protocol.md](session-protocol.md)。
- **核心交付**：确认 `../minicpm-macos` 通过 `OmniDuplexAdapter` 全量接入 `ResidentHelperHost` + `libomni_duplex` 并稳定后，移除旧 `--session` 行协议与 `SessionSupervisor`，保留轻量离线自检 CLI 用途并更新文档。
- **验收标准**：全仓库仅保留一套正式的 C ABI / Helper 运行时链路，CTest 与 Swift XCTest 全绿。

#### `F2-2`：iOS 进程内集成与 8 GiB 机型内存适配验证
- **目标**：对齐 M2/M3 跨平台基线，确认 `libomni_duplex` 可直接静态/动态嵌入 iOS Swift App（无外部 Helper 子进程）。
- **涉及模块**：[CMakeLists.txt](../CMakeLists.txt)、[duplex.h](../include/omni/duplex.h)、iOS 构建预设（待新增）。
- **核心交付**：补全 `arm64-ios` 工具链预设与 Metal shader 打包验证，实测加载常驻内存峰值（需先联动性能优化清单 `P1-1` 子模块量化，将内存压入 iOS Jetsam 安全窗口）。
- **验收标准**：真机 iOS 设备跑通连续 10 分钟以上全双工语音会话不触发 Jetsam。

#### `F2-3`：推进脱离 `llama.cpp-omni` CMake Overlay（Layer 1 -> Layer 2/3）
- **目标**：降低对上游固定提交 `7bee433` 源码补丁的脆性依赖，为替换 Metal / Core AI 独立算子实现铺路。
- **涉及模块**：`cmake/staged-*.cmake`、`integrations/llama-cpp-omni/*.inc`。
- **核心交付**：将 LLM KV 管理、APM/VPM 前向与 Token2Wav 执行器进一步抽象为纯 C++ 接口，不再依赖向 `omni.cpp` / `token2wav-impl.cpp` 文本注入区域补丁。
- **验收标准**：新后端实现可在不拉取/修补 `llama.cpp-omni/tools/omni/omni.cpp` 的前提下通过全部原生探针与 TLA+ 轨迹校验。

---

## 4. 实施追踪 Checklist

| 状态 | 编号 | 优先级 / 阶段 | 功能项 | 关键前置依赖 / 推进方式 |
| :---: | :---: | :---: | :--- | :--- |
| [ ] | `F0-1` | **P0（当前接入重点）** | `../minicpm-macos` 推进 submodule 并接入强类型 `OmniSessionHost` API，闭环 M1 门 1–6 与视觉/屏幕 GUI 采集 | `F0-2`、`F0-3`、`F1-1a`、`F1-1b`（引擎侧已就绪于 `1a2346e`，并行开发停止） |
| [x] | `F0-2` | **P0（已完成）** | C++ 引擎与 Helper 协议落地 `KvInterleave.tla`（`ack_playback` + KV 回滚） | 已验证（`d6c50dc`） |
| [x] | `F0-3` | **P0（已完成）** | 补全 `closed.summary_metrics`、动态 `helper_footprint_bytes` 与加载进度 | 已验证（`d53b4d5`） |
| [x] | `F1-1a` | **P1（已完成）** | 实时视觉推流（`kind=2` 内存图像）+ VPM 按需加载/卸载 + 最小分级可行性验证 | 已验证（`c89c222`） |
| [x] | `F1-1b` | **P1（引擎侧已完成）** | 自动降载策略、闲置自动卸载、`L1` 遥测与 macOS `SystemPressureMonitor`（GUI 采集并入 `F0-1`） | 已验证（`41ec2ab`） |
| [ ] | `F1-2` | **P1（按反馈拉动）** | 动态音色切换与任意参考音频即时音色克隆（解除 `prompt_cache.gguf` 强绑定） | 按 `minicpm-macos` 接入反馈优先级拉动 |
| [ ] | `F1-3` | **P1（按反馈拉动）** | 高清多切片视觉、双工文本注入 `user_text` 与自动 VAD/Barge-in | 按 `minicpm-macos` 实景体验反馈拉动（前置 `F0-2`/`F1-1a` 已就绪） |
| [ ] | `F1-4` | **P1（按反馈拉动）** | 同 `ModelBundle` 扩展 `TurnBasedSession` 单工图文/文本/ASR 模式 | 结合 `minicpm-macos` 多模型切换延迟实测反馈拉动 |
| [ ] | `F2-1` | **P2（收敛）** | 退役旧 `--session` / `SessionSupervisor` 双轨过渡代码 | `F0-1` 在 `../minicpm-macos` 稳态上线 |
| [ ] | `F2-2` | **P2（跨平台）** | `libomni_duplex` iOS 进程内构建与 8 GiB 真机内存验证 | 联动独立 iOS 团队节奏与性能优化 `P1-1` |
| [ ] | `F2-3` | **P2（架构解耦）** | 演进脱离 `llama.cpp-omni` CMake overlay（Layer 2/3 解耦） | 待 `minicpm-macos` 接入稳定、接口收敛后推进 |
