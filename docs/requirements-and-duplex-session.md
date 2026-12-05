# Omni Duplex × MiniCPM macOS：收敛需求基线与 `DuplexSession` 接口契约

本文档记录 `omni-duplex`、[`../minicpm-macos`](../../minicpm-macos/README.md) 与 [`../minicpm-design`](../../minicpm-design/README.md) 对齐后的收敛基线（2026-12-05 修订）。当前三仓已完成拆分与引擎预集成（`omni-duplex @ 1a2346e` 已就绪 `F0-2` / `F0-3` / `F1-1a` / `F1-1b` 并**停止独立并行开发**），后续进入 **macOS App 接入验证与使用反馈驱动引擎调整** 阶段。

> 历史 P0 文件/命令行进程协议记录在 [macOS 宿主与推理进程](session-protocol.md)；当前常驻 Helper 线格式与 `ResidentHelperProtocol` 权威接口见 [常驻 Helper 与内存帧协议](helper-protocol.md)。

---

## 1. 核心决策总账（13 项基准）

| 维度 | 锁定决策 | 直接工程后果 |
|---|---|---|
| **1. App 主形态与多模型定位** | `minicpm-macos` 主打 **16 GiB+（32 GiB M5 基准）桌面个人助手**，主体极简安静 + 按需展开两级精密 `Swift Charts` 性能面板（`⌘I` / `⌥⌘P`）；支持按任务显式切换专才模型（`MiniCPM5` / `MiniCPM-V` / `MiniCPM-o`），`omni-duplex` 承担全双工 Omni 赛道；现阶段纯本机运行，暂缓 API | 客户端以抽象 `AssistantRuntime` / `ModelProfile` 解耦引擎，绝不因早期只接全双工而限制桌面多模型个人助手演进 |
| **2. 三仓拆分与独立 iOS** | 三仓物理拆解已完成：`minicpm-design`（设计/原型/Token 权威源）、`minicpm-macos`（独立 macOS 产品仓，4 个本地 SwiftPM 包 + 单一 `vendor/omni-duplex` submodule）、`omni-duplex`（引擎仓，停止独立并行开发）；iOS 由其他团队独立开发 | `minicpm-macos` 零 `#if os(iOS)` 代码，专注 16–32+ GiB 统一内存、非抢焦 `NSPanel` 伴侣与沙盒 Helper 隔离 |
| **3. 脱离传统 `llama.cpp`** | M1 达到**脱离层 1（控制与数据面独立）**：拆除 `omni.cpp` 单 TU 拼接、旧线程队列、CLI 参数与默认写盘，建立 5 段独立接口与内存 `libomni_duplex` C API；算子暂复用 `ggml` / `libllama` | 已在 `omni-duplex` 完成；后续 Layer 2/3（`F2-3`）仅按 `minicpm-macos` 反馈与算子研究按需推进 |
| **4. 媒体 I/O 归属** | 统一归 `minicpm-macos` **`Packages/MiniCPMMacMedia`**（`AVAudioEngine` + `VoiceProcessingIO`、`ScreenCaptureKit`、相机）；`omni-duplex` 只收发内存 PCM 与可选图像帧 | `L1` 朱砂采集灯、`L3` 耳机切外放暂停、AEC、瞬时本地静音与双轨录音全部基于硬件真相；CLI 仅留作调试工具 |
| **5. macOS 进程拓扑** | 独立沙盒 `omni-duplex-helper` 包装 `libomni_duplex`，通过强类型 [`ResidentHelperHost`](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperHost.swift) + 二进制帧 IPC 对接 `App/MiniCPM/Adapter/OmniDuplexAdapter.swift`（替代早期过渡 `SessionSupervisor`） | 保留 `Quarantined -> SIGKILL/reaped` 故障隔离与 App/Helper 分列 `phys_footprint` 采样；C API 仍保持可由外部 iOS 进程内链接 |
| **6. 视觉切入节奏** | **引擎侧已就绪 `F1-1a` + `F1-1b`**：支持内存 JPEG/PNG `kind=2` 推流、安全屏障按需 VPM 加载/卸载、`VisionPolicy`（发声降频 + 闲置卸载）与 4 档压力阶梯；UI/屏幕共享采集归 `minicpm-macos` 按能力交集点亮 | 纯音频稳态 `~3.61–3.66 GiB`，开启 1-slice F16 视觉约 `~4.88 GiB`（卸载可立省 `~1.05–1.08 GiB`），满足 16 GiB 单槽预算 |
| **7. 打断、插话与控制** | **引擎侧已落地 `F0-2`**：支持手动 `interrupt` / `force_listen` + [KvInterleave.tla](../formal/specs/KvInterleave.tla)（`ack_playback` 播放前沿裁剪与因果 KV 重放）；外放 AEC 归 `MiniCPMMacMedia`，自动 VAD 插话列入后续按反馈拉动 | 确定性手动控麦先于 `F0-1` 联调闭环；待真实播放与 AEC 稳定后再按反馈决定自动插话时机 |
| **8. 字幕与用户记录** | 当前阶段展示**模型回应文字 + 双轨波形**，不强制引入用户 ASR；后续再评估可选本机离线听写 | 避免额外端侧功耗与“听写错字但模型听对了”的割裂 |
| **9. 通话留存与零落盘** | **普通会话默认完整双轨通话留存**（App 媒体与持久层保存用户 16 kHz + 模型 24 kHz 音频 + 文字 + `L5` 暂停空白 + `I9` 7 秒撤销清理）；**临时对话严格零落盘（`I5`）**；**引擎本身默认零落盘** | 既补齐完整回顾体验，又通过物理旁路守住临时对话零落盘边界 |
| **10. 长会话与滑窗 KV** | **已落地**：滚动控制账本 + turn 级滑窗 KV 淘汰（保护 `system_preserve_length`，支持 10+ 分钟 610 单元连续通话） | 如实向 App 上报 `kv_used / kv_capacity`、淘汰轮数及 `kv_revision` |
| **11. 常驻与暂停恢复** | **权重常驻（`ModelBundle`）与单次会话（`DuplexSession`）分离**（Helper 二次会话 `~4.6–5.2 ms` 就绪）+ 真实 `Suspend / Resume`（`L2/L3`/热临界）+ 菜单栏手动卸载释放内存 | 满足 16 GiB/32 GiB 快速释放回血，以及耳机断连/过热暂停后的人工恢复 |
| **12. 模型、人设与四层测量** | 本地目录安全书签只读导入校验（断点下载器后续）、场景/人设/语言与预设音色、**已就绪 7 阶段 `UnitMetrics` + `closed.summary_metrics` + 动态 `footprint_bytes`** | 坚持真值原则：未测字段省略绝不填 `0`，无底层对应不设假开关 |
| **13. 实时性目标与反馈闭环** | M5 已实测 10 分钟纯音频 `<1s` 实时节拍（`first_pcm_s ~1.80 s`、`decision_p95 0.300 s`）；**首音流式加速（`P0-1`）等下一轮优化改由 `minicpm-macos` 实机使用体感反馈拉动** | 先真机跑通真实对话并收集瓶颈，再精准改动内核与算子 |

---

## 2. 端到端系统架构与所有权边界

```mermaid
flowchart TB
    subgraph MACAPP["minicpm-macos（独立桌面个人助手仓 · 16G+/32G）"]
        UI["MiniCPMDesign + MiniCPMDuplexUI\n伴侣 HUD · 主窗 ⌘K · 检查器 ⌘I · 性能窗 ⌥⌘P"]
        CORE["MiniCPMDuplexCore（纯 Swift）\nModelProfile · I1-I10 / L1-L5 · 能力交集 · 四层测量"]
        AUDIO["MiniCPMMacMedia（纯 macOS 硬件）\nAVAudioEngine + VoiceProcessingIO · 路由 L3\nScreenCaptureKit / 相机 · 双轨录制（I5 旁路）"]
        STORE["持久化与资产\n安全书签目录授权 · I9 音频归档回收"]
    end

    subgraph IPC["Swift 宿主与沙盒进程隔离"]
        ADAPTER["App/MiniCPM/Adapter/OmniDuplexAdapter.swift\n（minicpm-macos 唯一允许 import OmniSessionHost）"]
        HOST["ResidentHelperHost（OmniSessionHost）\n超时看门狗 · SIGKILL/reaped 隔离 · SystemPressureMonitor"]
        HELPER["omni-duplex-helper（独立沙盒进程）\nframed JSON v1 + 二进制 PCM/图像帧（kind=2/3）"]
    end

    subgraph ENGINE["libomni_duplex 核心库（纯内存、默认零落盘）"]
        BUNDLE["ModelBundle（权重常驻池）\nLLM / APM / TTS / Token2Wav / 按需 VPM"]
        RT["omni::Runtime + KvInterleave + VisionPolicy\n单控制线程 · epoch / kv_revision · 4 档压力"]
        PIPE["五段独立计算边界\n1.APM | 2.VPM 按需 | 3.DuplexLM 滑窗KV | 4.TTS | 5.Token2Wav"]
    end

    UI <--> CORE
    CORE <--> AUDIO
    CORE <--> STORE
    AUDIO -- "普通会话写入双轨音频" --> STORE
    AUDIO <-->|"16kHz PCM + 图像帧 / 24kHz PCM(id,epoch) + ack_playback"| ADAPTER
    CORE <-->|"生命周期 / force_listen / Suspend / 压力 / 遥测"| ADAPTER
    ADAPTER --> HOST
    HOST <--> HELPER
    HELPER <--> BUNDLE
    HELPER <--> RT
    RT <--> PIPE
```

### 2.1 唯一权威所有者

| 概念 / 状态 | 唯一权威所有者 | 关键约束 |
|---|---|---|
| **硬件采集真相（`L1` 朱砂灯）** | `MiniCPMMacMedia`（`AVAudioEngine` / `ScreenCaptureKit` / 相机） | 引擎 `Listening`、`vision_loaded` 或预览开启均不代表正在送帧；仅硬件+实际送帧驱动 `L1` |
| **外放 AEC、路由切换（`L3`）、物理停播** | `MiniCPMMacMedia`（`VoiceProcessingIO` + CoreAudio） | 耳机切外放立刻停播停采并触发 `suspend()`；打断时先清本地播放环再向引擎发 `interrupt()` |
| **普通通话双轨录音与回放** | `MiniCPMMacMedia` + `MiniCPMDuplexCore`（`I9`） | 按统一时间轴保存用户 16 kHz + 模型已播 24 kHz + `L5` 暂停空白；临时会话（`I5`）物理旁路不建文件句柄 |
| **权重加载/卸载与 Helper 生死** | `MiniCPMDuplexCore` + `OmniDuplexAdapter` / `ResidentHelperHost` | 权重常驻 Helper；`Quarantined` 或崩溃时必须 `SIGKILL` 并等 `reaped` 确认退出后才允许重拉，绝不复用脏进程 |
| **输入顺序、`epoch`、`kv_revision`、GPU 栅栏** | `omni::Runtime`（单控制线程）+ `KvInterleave` | 状态只在 `Runtime::apply` 原子提交；`CompleteSuspend` / `Replay` 前在途写入必须归零 |
| **KV 容量水位、滑窗淘汰与 VPM 按需策略** | `omni-duplex` `DuplexLM` + `VisionPolicy` | 永久保护 `system_preserve_length`，优先按整 `turn` 淘汰；`critical` 降载仅挂起，遵循 `L2` 禁自动恢复 |

### 2.2 明确不承诺清单

1. **不承诺**控制芯片频率、读取精确摄氏度、节能瓦数或 ANE 实际执行归因（M5 实测 DiT Core ML 仍为 `ANECCompile() FAILED (11)`，0/25 归因，见 [M5 对照基线](../verification/duplex-ab/README.md)）。
2. **不提供**无底层对应的假开关：移除模型语速滑块；未接入能力（文字聊天、在线备用、远端下载、摄像头、自动插话、用户 ASR）按能力门控隐藏或标明未接入。
3. **不伪造**测量与转写：无数据时隐藏字段、绝不填 `0`；不用 `decision.text` 伪造 `tok/s`；不以文字转 WAV 假冒传统聊天。
4. **引擎默认零落盘**：`reply.wav`、`runtime.ndjson`、`upstream/` scratch 目录仅在显式调试开关下启用；生产路径严禁向磁盘或系统日志写入正文与用户语音。

---

## 3. “脱离传统 `llama.cpp`”三层演进验收线

为避免把“换一层外壳”误判为“引擎已独立”，脱离旧架构按三层递进验收：

| 阶段 | 独立化范围 | 验收标志 |
|---|---|---|
| **M1（脱离层 1：控制与数据面独立）** | [适配器](../integrations/llama-cpp-omni/engine.cpp) 与私有 `omni.cpp` 分开编译，`DuplexLM` 直接交付持有 token 与 hidden 的 `ConditionChunk`，不经 `tts_thread_info->queue`；移除 `common_params` 与磁盘 scratch 目录依赖；导出 `libomni_duplex` 纯内存 C API | `omni-duplex` 独自掌握五阶段编排、条件片段所有权、滑窗 KV 策略与两级生命周期；仅通过受控计算适配层调用 `ggml` / `libllama` / 编码器与声码器算子 |
| **M1.5 / M2（脱离层 2：流水线与内存自主）** | 在独立的 `LLM → ConditionChunk → TTS` 边界上实现流式切片提前启动 TTS；按 [KvInterleave.tla](../formal/specs/KvInterleave.tla) 落地未听输出 KV 回滚；支持 VPM 按需加载/卸载与模块低位宽量化评估 | M5 上在保持等质量前提下显著压低首音延迟；支持视觉按需挂载与热降载 |
| **M3+（脱离层 3：算子可替换与多模式扩展）** | 在五段稳定接口背后逐段替换原生 Metal / Core AI 计算实现，脱离对 `libllama` 整仓的强绑定；同权重底座扩展单工 `TurnBasedSession` 并与 LES / Core AI 轨道合流 | 任一计算子图可独立 A/B 切换与替换，不破坏 `Runtime` 契约与 App 调用接口 |

---

## 4. 两级生命周期与 `libomni_duplex` 接口契约

### 4.1 `ModelBundle`（进程级常驻）与 `DuplexSession`（单次会话）

```mermaid
stateDiagram-v2
    state "ModelBundle（Helper 进程级）" as B {
        [*] --> Unloaded
        Unloaded --> Loading: load_bundle(manifest)
        Loading --> Loaded: 全部必需权重就绪
        Loading --> Unloaded: 校验或加载失败
        Loaded --> Unloaded: unload_bundle / 空闲超时 / Helper退出
    }

    state "DuplexSession（绑定已加载 Bundle）" as S {
        [*] --> Ready: create_session(SessionConfig)\n重置 KV + prefill system/voice
        Ready --> Active: start()
        Active --> Draining: suspend() [L2/L3/热临界/静默]
        Draining --> Suspended: 全部在途任务归零(GPU 排空, 保留 KV)
        Suspended --> Active: resume() [仅用户显式确认]
        Active --> Closing: finish() [冲刷当前轮尾音]
        Suspended --> Closing: finish()
        Closing --> Closed: 尾音与任务结算完毕(重置 KV, 权重保留)
        Active --> Quarantined: 未确认硬件故障 / 看门狗超时
        Draining --> Quarantined: 排空超时
        Closing --> Quarantined: 关闭超时
    }
```

- **权重复用语义**：结束会话（`Closed`）只复位会话 KV 与播放代次，`ModelBundle` 保持 `Loaded`；同一 Helper 连续开下一轮会话时直接 `create_session`（目标 `< 500 ms` 就绪）。
- **故障隔离语义**：会话进入 `Quarantined` 或 Helper 异常退出时，`ResidentHelperHost` 强制 `SIGKILL` 并等待 `reaped` 确认进程回收，随后经 `OmniDuplexAdapter` 将 `DuplexSessionStore` 的 `bundleState` 标回受隔离/未就绪状态提示用户显式重试，绝不复用脏进程。

### 4.2 配置契约（完整线格式权威定义见 [helper-protocol.md](helper-protocol.md)）

**1. `BundleLoadOptions`（加载权重时传入，变更需排空重载）**

| 字段 | 类型/约束 | 说明 |
|---|---|---|
| `model_directory_bookmark` + `model_filename` | 临时 Base64 安全书签 + 单文件名（开发验证互斥传 `model_path`） | 本地 MiniCPM-o 4.5 目录；加载前校验 LLM、audio、tts、projector、token2wav 必需资产 |
| `enable_vision` | `bool` | 默认 `false`（按需传 `true` 加载并在空闲态支持 `set_vision` 动态加载/卸载） |
| `reference_audio_path` | 绝对路径 | 预设参考音色 WAV（随 App 打包提供默认值；多音色动态克隆属后续 `F1-2`） |
| `n_ctx` / `n_gpu_layers` / `n_threads` | 可选 `int32` | 默认上下文、GPU offload 层数与线程数 |
| `token2wav_device` | 可选字符串 | Token2Wav 执行设备选择 |

**2. `SessionOptions`（每次创建会话传入，毫秒级生效，不重载权重）**

| 字段 | 说明 |
|---|---|
| `session_id` | 宿主生成的非空会话 ID |
| `system_prompt` | 由 App 场景（`life`/`work`/`game`/`community`）、人设、称呼与回答语言拼装生成 |
| `startup_listen` | 会话开局强制 `Listen` 单元数（默认 `3`，可调） |
| `listen_prob_scale` | 开口倾向调节因子（`[0, 8]`，默认 `1.0`，支持 `update_runtime_params` 热更新） |
| `max_new_speak_tokens_per_chunk` | 单单元最大语音文本 token 数（`1..32`，默认 `26`） |
| `llm_temperature` / `tts_temperature` | LLM 与 TTS 采样温度（`[0, 2]`，默认 `0.8`） |
| `kv_high_water` / `kv_low_water` | 配对滑窗水位 |
| `overlap_encode` | 是否启用 CPU 声码器与下一帧编码重叠 |
| `vision_tier` / `vision_stride` | 可选初始视觉档位（`audio_only \| throttled \| full`）与步长（`2..30`） |

### 4.3 上行指令（App → `ResidentHelperHost` → Helper → `libomni_duplex`）

| 指令 | 语义与前置约束 |
|---|---|
| `pushPCM` / `pushMedia`（帧 `kind=2`） | 仅在收到 `input_credit` 后投递；1 秒 16 kHz PCM16LE + 可选内存 JPEG/PNG（最多 4 MiB）+ `flags.force_listen`；静音时由 App 音频层决定喂静音帧或暂停 |
| `interrupt()` | 递增 `epoch` 并下发 `CancelEpoch`，使旧输出作废；配合 `ack_playback` 裁剪未听助手 KV 并按因果重放（`F0-2`） |
| `setForceListen(enabled)` | 关切开时先发 `interrupt()`，并对后续单元持续强制 `Listen`，直至取消 |
| `updateRuntimeParams(listenProbScale)` | 运行期热更新开口倾向，不触及权重与 KV 结构 |
| `setVision` / `setVisionTier` / `setVisionPolicy` / `setPressure` | 按需启停 VPM、调整采样档位/发声降频/闲置卸载与 4 档热电量压力阶梯（`critical` 发起合法 `suspend`） |
| `suspend()` | 触发 `Active → Draining → Suspended`：停准入、递增 `epoch`、等待 GPU 栅栏归零并保留 KV |
| `resume()` | 仅由用户显式恢复触发（`L2`）：从 `Suspended` 迁回 `Active` 并发放新 `input_credit` |
| `finish()` / `abort()` | `finish()` 冲刷当前轮尾音入 `Closed`（保留 `ModelBundle`）；`abort()` 跳过尾音（超时 `SIGKILL` 并等 `reaped`） |
| `ackPlayback(unitSeq, epoch, playedFrames)` | 上报硬件已实际播放到的 24 kHz 样本前沿，驱动 `KvInterleave` 精确识别已听/未听输出 |

### 4.4 下行事件与结构化测量（`libomni_duplex` → Helper → `ResidentHelperHost` → App）

| 事件 | 负载与契约含义 |
|---|---|
| `bundleLoading(stage, progress?)` | 加载真进度阶段：`validating → llm → tts → apm → (vpm?) → token2wav → warming_up`，无真值时不补假百分比 |
| `bundleReady` / `bundleUnloaded` | 权重常驻就绪 / 已释放，均携带 Helper 实时 `phys_footprint`（`footprintBytes`） |
| `sessionReady(kv, footprintBytes)` | 会话 KV 与前缀就绪，随后发放 `inputCredit(nextUnitSeq, prefetch)` |
| `stage` / `decision` / `unitMetrics` | 阶段进展与决策文本（旧代次拦截）；携带 7 阶段真实 `UnitMetrics`、`visionFrame`（`encoded / skipped_throttled / skipped_audio_only`）、`KvTelemetry` 与动态 `footprintBytes` |
| `audioPCM24k`（帧 `kind=3`） | 仅通过 `AudioAccepted` 后发出，带 `(unitSeq, epoch, final)` |
| `visionState` / `status` | 实际应用与请求档位快照、VPM 驻留状态、原因与 `footprintBytes` |
| `interrupted` / `suspended` / `resumed` / `closed` / `faulted` | 生命周期边界与关闭摘要 `summary_metrics`（`total_units`、`speak/listen/dropped_turns`、`first_pcm_ms`、`decision_p50/p95_ms`、`unit_total_p50/p95_ms`、`kv_peak_used`）；`quarantined` 后宿主力杀并等 `reaped` |

**结构化测量字段（所有字段均为真值或省略，绝不以 `0` 占位）**：
- `UnitMetrics`：`ms_apm`、`ms_vpm?`、`ms_llm_prefill`、`ms_llm_decode`、`ms_tts`、`ms_t2w_mel`、`ms_t2w_vocoder`、`ms_unit_wall`、`pending_units`、`rtf`、`vision_frame?`。
- `KvTelemetry`：`used`、`capacity`、`system_preserved`、`dropped_turns`、`dropped_units`、`revision?`、`rolled_back_units?`、`rolled_back_tokens?`。
- 宿主进程内存（供 `minicpm-macos` 检查器 `⌘I` 与性能窗 `⌥⌘P` 展示）：App 自身 `phys_footprint` + Helper `footprintBytes` + `SystemPressureMonitor`。

---

## 5. `omni::Runtime` 滚动账本与滑窗 KV 规约（M1 核心改造）

M1 的 `omni::Runtime` 采用[双模式同核](architecture.md#31-有限与滚动账本)。默认不录制的 CLI 已使用滚动模式；显式录制以供 TLC 重放时仍使用有限模式。生产沙盒 Helper 的端到端验收尚未完成：

1. **生产长会话模式**：
   - 将 `input`、`chunk`、`published`、`rendered` 从全会话线性增长数组改造为以 `committed` 与活跃在途窗口为界的有界滚动账本；当某输入已结算、音频已交付/丢弃且不再被任何在途 `jobs` 或 `slot_lease` 引用时，回收其旧槽位。
   - `interrupt` 与 `suspend` 采用单调递增计数器（不再设 60 次硬上限），支撑 10 分钟以上乃至数小时连续会话与 $O(1)$ 控制面内存。
2. **形式化回归模式**：
   - 保留有限预算配置与完整快照序列化，确保现有 11 项场景 C++ → TLA+ 严格轨迹重放继续全绿。
   - `Suspend / Resume` 使用现有生命周期动作；单元级 `force_listen` 在模型端写入 Listen 控制 token，在 [OmniDuplexRuntime.tla](../formal/specs/OmniDuplexRuntime.tla) 投影为该输入的 `CompleteLlm(Listen)`（或有同代尾音时 `ListenWithTail`），不是新的取消动作。
3. **Turn 级滑窗 KV 淘汰**：
   - 接入并独立控制 `sliding_window_enforce`：永久保护 `system_preserve_length`（system prompt + 参考音色），超过 `high_water_tokens` 时优先整 `turn` 淘汰最早的已完成轮次，若仅剩当前未收尾轮次则退化为按 `unit` 淘汰至 `low_water_tokens`，并重置 RoPE 位置偏移。
   - 严禁在存在在途 LLM 写入或跨 `Suspend` 排空未完成时执行 KV 淘汰。

---

## 6. 分阶段路线与可证伪验收门

### 6.1 M1：macOS 全双工纯语音完整闭环（当前首要目标）

| 验收门 | 引擎侧状态 | App 联调与可观察通过条件（`../minicpm-macos` 签名沙盒 `.app` 实测） |
|---|---|---|
| **门 1：引擎解耦与默认零落盘** | **已就绪**（`1a2346e`） | `libomni_duplex` 脱离 `omni.cpp` 单 TU 拼接；Finder 启动 `MiniCPM.app` 全程在容器及系统日志零语音/正文落盘；C++ 轨迹通过 TLC 重放 |
| **门 2：macOS 沙盒与权重常驻** | **已就绪**（Helper + bookmark 已验证） | 签名后的 `MiniCPM.app` 从 Finder 启动导入本地目录校验通过并加载常驻；连续重开第 2 轮会话 `< 500 ms` 就绪（实测 Helper `~4.6–5.2 ms`） |
| **门 3：10 分钟长会话与实时节拍** | **引擎 610 单元已验证** | `MiniCPM.app` 真麦连续通话 ≥ 10–20 分钟，真实触发滑窗淘汰（检查器/性能窗可见水位回落与 `dropped_turns > 0`），`decision P95` 跟得上 1s 节拍无 OOM |
| **门 4：控制、外放 AEC 与 `L1–L5`** | **引擎 `F0-2` / `L2` 已就绪** | `MiniCPMMacMedia` `VoiceProcessingIO` 外放不自激复读；打断瞬时停播且配合 `ack_playback` 拦截/裁剪未听输出；“先听我说”持续 `Listen`；拔耳机切外放自动 `Suspend` 灭 `L1` 并人工点恢复（`L2`） |
| **门 5：双轨留存 vs 临时对话 `I5`** | **引擎纯内存不涉及录音** | 普通会话在对话内回放双方时间轴对齐原声、模型文字与 `L5` 暂停空白，删对话 7 秒撤销与回收（`I9`）；**临时对话**全程审计容器确认零录音文件句柄（`I5`） |
| **门 6：故障隔离与测量真实性** | **引擎 `F0-3` 已就绪** | Helper 异常时主 App 不崩溃，`SIGKILL` 等 `reaped` 后方允许重试；`⌘I` 检查器与 `⌥⌘P` 性能窗展示 7 阶段耗时、KV 水位及 App/Helper 分列 `phys_footprint`，缺失项隐藏不补 0 |

### 6.2 后续候选方向（停止独立并行，转为按需拉动）

以下项不再脱离客户端推进，仅在 `../minicpm-macos` 真实使用出现需求信号后按优先级拉动：

- **视觉采集界面（`F1-1b` 收尾）**：`omni-duplex` 已就绪内存视觉推流、按需 VPM 卸载与 4 档压力阶梯；`minicpm-macos` 接入后逐步补齐摄像头预览框与 `ScreenCaptureKit` 屏幕共享采集并验证 `L1` 边界。
- **按反馈候选功能与优化（`F1-2`–`F2-3` / `P0–P2`）**：如 `P0-1` 流式条件切片压低首音、`F1-2` 动态音色克隆、`F1-3` 多切片视觉/双工文本注入/自动 VAD、`F1-4` 同底座 `TurnBasedSession`（视多模型切换与单双工互切体感决定）、以及 `P1-1` 子模块低位宽量化。

### 6.3 App 反馈驱动演进闭环

1. **体验驱动发现问题**：在 `../minicpm-macos` 中持续结合 `OmniDuplexAdapter` 真机联调与高保真仿真器/性能面板探索 16 GiB / 32 GiB 多模型桌面工作流。
2. **台账记录与定位**：将真实卡点（协议缺口、首音延迟、内存波动、切模型耗时或硬件 AEC 配合问题）登记到 [`../minicpm-macos/docs/integration-and-roadmap.md`](../../minicpm-macos/docs/integration-and-roadmap.md) 的需求反馈台账。
3. **定向调整与锁版验证**：在 `omni-duplex` 实现对应改动并通过 CTest / TLA+ / Helper 验证后，再由 `minicpm-macos` 显式更新 `vendor/omni-duplex` 子模块提交指针并复验签名 `.app`。

---

## 7. 关联文档索引

- 仓库内部：[架构总览](architecture.md) · [三方协议对齐](protocol-alignment.md) · [后端接入契约](backend-contract.md) · [常驻 Helper 与内存帧协议](helper-protocol.md) · [现行 P0 进程协议](session-protocol.md) · [KV 交错回滚规约](../formal/specs/KvInterleave.tla) · [M5 对照验证](../verification/duplex-ab/README.md) · [Omni 全功能补齐清单](feature-roadmap.md) · [性能与内存优化清单](performance-roadmap.md)
- 上游设计权威（`../minicpm-design`）：[产品与原则](../../minicpm-design/docs/01-product.md) · [结构与测量](../../minicpm-design/docs/02-structure.md) · [隐私与合规](../../minicpm-design/docs/04-privacy.md) · [平台落地](../../minicpm-design/docs/07-platforms.md) · [客户端架构](../../minicpm-design/docs/08-client-architecture.md) · [全双工实时会话](../../minicpm-design/docs/09-live-session.md)
- 桌面消费端（`../minicpm-macos`）：[接入路线与反馈台账](../../minicpm-macos/docs/integration-and-roadmap.md) · [macOS README](../../minicpm-macos/README.md)
