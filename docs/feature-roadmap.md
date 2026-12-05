# Omni 全功能补齐清单（第一阶段）

> **执行顺序声明**：本项目采用**先补齐功能、再继续深化性能与内存优化**的推进策略。本文档汇总基于基线提交 `f184984` 的全部功能性缺口，作为当前优先执行清单；待核心功能形态闭环后，再转入 [性能与内存优化清单](performance-roadmap.md) 开展系统性加速与内存压测（若 M2 视觉因内存触顶受阻，可按依赖前置抽调其中的子模块离线量化）。

---

## 1. 基线与参照依据

- **当前仓库基线（`f184984`）**：已落地 `omni::Runtime` 单控制线程状态机与 11 场景 TLC 严格重放、内存级 C11 接口（[duplex.h](../include/omni/duplex.h)）、Apple Silicon 纯音频全双工流水线（APM KV 快照 + LLM Prefix Cache + Token2Mel FP16 + HiFi-GAN AMX/BLAS）、沙盒常驻 `omni-duplex-helper`、强类型 Swift 宿主接口 [ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift)，以及逐单元 7 阶段耗时遥测 `OD_UNIT_METRICS` / `unit_metrics`（已在 10 分钟 610 单元实时节拍与 `~3.61–3.66 GiB` 稳态内存下验证通过）。
- **对照权威基线**：
  - 冻结核准需求与 M1–M3 里程碑：[需求与会话契约](requirements-and-duplex-session.md)
  - 常驻 Helper 协议边界：[常驻 Helper 与内存帧协议](helper-protocol.md)
  - 形式化打断 KV 规约：[KV 交错回滚规约](../formal/specs/KvInterleave.tla)
  - 上游全功能面对照：[llama.cpp-omni](file:///Users/sakura/workspace/llama.cpp-omni/tools/omni/omni.h)（锁定提交 `7bee433`，含视觉多切片、`user_text` 混合输入、动态音色克隆与 `simplex` 单工推理）

---

## 2. 当前能力 vs Omni 全功能差距总览

| 维度 | 当前已具备（`f184984`） | 距离完整 MiniCPM-o 4.5 / Omni 的核心缺口 |
| :--- | :--- | :--- |
| **多模态视觉与混合输入** | 仅调试 CLI（[run.cpp](../integrations/llama-cpp-omni/run.cpp) `--image`）支持单切片 PNG 预览，且与 `--overlap-encode` 互斥 | 1. [duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp) `od_bundle_open` 硬编码 `vision = false`；<br>2. `od_session_push` 与 Helper 二进制帧 `kind=2` 尚未接通 `optional_image_bytes`；<br>3. [engine.cpp](../integrations/llama-cpp-omni/engine.cpp) 硬编码 `vision_set_max_slice_nums(..., 1)`，缺少高清多切片；<br>4. 缺少 VPM 按需加载/卸载与 4 级温控电量降级阶梯；<br>5. 双工会话内尚不支持实时用户文本注入（上游 `omni_embeds.user_text`）。 |
| **音色克隆与非双工模式** | 加载 `ModelBundle` 时绑定单一参考音频与 `<token2wav_model_dir>/prompt_cache.gguf`（[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)） | 1. 无法在会话间或运行期动态切换说话人音色，也无法对任意参考音频即时生成语音克隆缓存（上游 `Token2Mel::start_stream_with_prompt`）；<br>2. 缺少同权重底座下的单工多轮（`TurnBasedSession`）文字、单图/多图、视频问答、音频转写（ASR）、`regenerate` / `continue` 等非双工模式。 |
| **全双工语义与遥测闭环** | 手动 `OD_INTERRUPT`、`OD_FORCE_LISTEN_ON/OFF`、客户端 VAD 占位接口、`Suspend/Resume` 状态机及逐单元 `unit_metrics` | 1. C++ 引擎尚未落地 [KvInterleave.tla](../formal/specs/KvInterleave.tla)：`interrupt` 仅递增 `epoch` 并丢弃未播 PCM，未按 `ack_playback` 裁剪未听助手 KV（`kv_revision`）并重放穿插用户输入；<br>2. 缺少客户端自动语音打断（VAD / barge-in）；<br>3. `closed` 缺少 `summary_metrics`，`helper_footprint_bytes` 仅在 `bundle_ready` 上报一次，`bundle_loading` 缺少真实阶段进度；<br>4. App 侧 M1 门禁 4–6（`VoiceProcessingIO` 外放 AEC、`L1–L5`、20 分钟音频长稳、双轨导出 `I9` 与临时对话 `I5`）仍待 `minicpm-design` 完成联调闭环。 |
| **架构收敛与跨平台** | Mac 沙盒常驻 Helper + C11 内存 ABI 可独立运行并产出 Swift Package | 1. P0 过渡入口（`run.cpp --session` / [SessionSupervisor.swift](../macos/SessionHost/Sources/OmniSessionHost/SessionSupervisor.swift)）与 M1 常驻接口并存；<br>2. 仍通过 CMake overlay 耦合固定上游提交 `7bee433`（Layer 1 解耦），未进入可替换算子层（Layer 2/3）；<br>3. iOS 进程内构建与 8 GiB 机型 Jetsam 预算尚未真机验证。 |

---

## 3. 分阶段功能完善清单

### P0：闭环 M1 真实可用全双工（当前最高优先级）

#### `F0-1`：`minicpm-design` 接入强类型 Swift API 并闭环 M1 验收门 4–6
- **目标**：完成宿主 App 与 [ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift) / [ResidentHelperHost.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperHost.swift) 的完整对接，在真实 macOS 沙盒 App 中跑通 M1 全部 6 道验收门。
- **涉及模块**：`minicpm-design` 音频与会话层、`omni-duplex` Swift Host、Helper 协议事件消费。
- **核心交付**：
  1. 用强类型 `SessionOptions`、`UnitMetrics`、`ControlEvent` 替换 App 侧手写 JSON 字典解析，利用 `OD_UNIT_METRICS` 展示 7 阶段真实耗时并在未测时保持隐藏（门 6）。
  2. 完成外放 AEC（`VoiceProcessingIO`）与耳机热拔插 `Suspend -> L1/L2 -> Resume` 链路联调（门 4）。
  3. 验证 ≥ 20 分钟持续音频双工长会话稳态与双轨时间轴录制（`I9`）及临时对话零残留审计（`I5`）（门 3、门 5）。
- **验收标准**：[requirements-and-duplex-session.md](requirements-and-duplex-session.md#61-m1macos-全双工纯语音完整闭环当前首要目标) 中 M1 门 1–6 在签名沙盒 `.app` 下全部实测通过。

#### `F0-2`：在 C++ 引擎与 Helper 协议中落地 `KvInterleave.tla`
- **目标**：补全全双工打断后的因果上下文一致性，避免模型以为“自己已经说完了未播出的句子”。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp)、[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)、[main.cpp](../macos/Helper/main.cpp)、[ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift)、[KvInterleave.tla](../formal/specs/KvInterleave.tla)。
- **核心交付**：
  1. 在 C ABI 与 Helper 协议中增加 `ack_playback(session_id, epoch, played_frames)` 上行反馈，精确记录播放头确认已播出的助手 PCM 帧边界与对应文本 token 前沿。
  2. 为每次 `Speak` 单元保留分段映射（文本 token ↔ TTS / T2W 输出帧区间）与可回退 KV 水位标记（`kv_revision`）。
  3. 发生 `UserInterrupt` 时，将尚未播放的助手文本 token 从 LLM KV 中精确裁剪，同时保留已播部分与打断期间已受理的用户音频/语义穿插顺序并重放。
  4. 为 C++ 状态转移补充对应轨迹导出与 TLC 重放校验（对照 `KvInterleave.cfg` / `KvInterleave_extended.cfg`）。
- **验收标准**：打断测试中模型不再续接或引用“被截断且用户未听见”的半句内容；100% 轨迹通过 `KvInterleave.tla` 模型检查重放。
- **与性能衔接**：KV 裁剪与重放引入的额外 Prefill/回退代价，后续通过 `OD_UNIT_METRICS` 中的 `llm_prefill_ms` 监控。

#### `F0-3`：补全生命周期汇总与资源真实遥测
- **目标**：消除会话级可观测性盲区，满足长会话诊断与 M1 门 6 真实性要求。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp)、[main.cpp](../macos/Helper/main.cpp)、[helper-protocol.md](helper-protocol.md)。
- **核心交付**：
  1. `closed` 事件携带 `summary_metrics`（总单元数、`speak/listen/dropped_turns` 计数、首音延迟、P50/P95 决策与端到端延迟、平均与峰值水位）。
  2. 在会话期间周期性（或响应按需查询）采样并上报当前 Helper 进程真实 `phys_footprint`（`helper_footprint_bytes`），不再仅停留在 `bundle_ready` 静态值。
  3. 为 `bundle_loading` 补齐分组件真实进度（LLM / APM / TTS / Token2Wav / Warmup）而非固定阶段占位。
- **验收标准**：`verify_duplex_helper.py` 与 Swift XCTest 验证 `closed.summary_metrics`、`bundle_loading` 多阶段事件与动态内存上报非空且数值真实。

---

### P1：补齐 M2 / M3 Omni 核心多模态、音色与交互能力

#### `F1-1`：实时视觉推流与 VPM 按需生命周期 / 4 级温控降级
- **目标**：在常驻内存双工会话中正式启用实时看画面能力（覆盖“随话附一帧”与 `1 fps` 摄像头 / 屏幕共享）。
- **涉及模块**：[duplex.h](../include/omni/duplex.h)、[duplex-api.cpp](../integrations/llama-cpp-omni/duplex-api.cpp)、[engine.cpp](../integrations/llama-cpp-omni/engine.cpp)、[main.cpp](../macos/Helper/main.cpp)、[ResidentHelperHost.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperHost.swift)。
- **核心交付**：
  1. 解除 `od_bundle_open` 中 `vision = false` 硬编码，支持通过配置按需启用视觉编码器（VPM），并在纯音频模式关闭摄像头超过闲置阈值时卸载释放 VPM 内存、重开时按需加载。
  2. 打通 `od_session_push` 与 Helper 二进制帧 `kind=2` 的 `optional_image_bytes` 负荷，并将 VPM 编码耗时真实写入 `UnitMetrics.vpmEncodeMs`。
  3. 接入 4 档热/电量/实时性降级阶梯：`1 fps -> 1 帧/3s -> 仅音频（Audio-Only） -> Suspend`，并在 `runtime_params` / 控制事件中向 UI 明确暴露当前实际送入帧率边界（`L1`）。
- **验收标准**：带图像帧推流的内存会话可正确描述实时画面变化；开关摄像头与降级切换过程不阻塞音频节拍、VPM 卸载后 `helper_footprint_bytes` 明显回落。
- **与性能衔接**：由于当前 F16 视觉权重会使总占用升至 `~4.88 GiB`，若 16 GiB 机型内存余量紧张，需前置结合性能优化清单 `P1-1`（权重离线量化）与 `P1-2`（解除 `--overlap-encode` 与视觉互斥）。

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
- **核心交付**：确认 `minicpm-design` 全量切换至 `ResidentHelperHost` + `libomni_duplex` 并稳定后，移除旧 `--session` 行协议与 `SessionSupervisor`，保留轻量离线自检 CLI 用途并更新文档。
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

| 状态 | 编号 | 优先级 | 功能项 | 关键前置依赖 |
| :---: | :---: | :---: | :--- | :--- |
| [ ] | `F0-1` | **P0** | `minicpm-design` 接入强类型 Swift API 并闭环 M1 门 4–6 | 基线 `f184984`（已就绪） |
| [ ] | `F0-2` | **P0** | C++ 引擎与 Helper 协议落地 `KvInterleave.tla`（`ack_playback` + KV 回滚） | 无（可与 `F0-1` 并行） |
| [x] | `F0-3` | **P0** | 补全 `closed.summary_metrics`、动态 `helper_footprint_bytes` 与加载进度 | 无（已完成并复验） |
| [ ] | `F1-1` | **P1** | 实时视觉推流（`kind=2` / `optional_image_bytes`）+ VPM 按需与 4 级降级 | `F0-1`（内存紧时联动性能 `P1-1`） |
| [ ] | `F1-2` | **P1** | 动态音色切换与任意参考音频即时音色克隆（解除 `prompt_cache.gguf` 强绑定） | 无 |
| [ ] | `F1-3` | **P1** | 高清多切片视觉、双工文本注入 `user_text` 与自动 VAD/Barge-in | `F0-2`（自动打断依赖 KV 回滚）、`F1-1` |
| [ ] | `F1-4` | **P1** | 同 `ModelBundle` 扩展 `TurnBasedSession` 单工图文/文本/ASR 模式 | `F0-1`、`F1-1` |
| [ ] | `F2-1` | **P2** | 退役旧 `--session` / `SessionSupervisor` 双轨过渡代码 | `F0-1` 在 `minicpm-design` 稳态上线 |
| [ ] | `F2-2` | **P2** | `libomni_duplex` iOS 进程内构建与 8 GiB 真机内存验证 | 性能优化 `P1-1`（权重定量） |
| [ ] | `F2-3` | **P2** | 演进脱离 `llama.cpp-omni` CMake overlay（Layer 2/3 解耦） | `F1-1`–`F1-4` 核心接口定型 |
