# Omni Duplex × MiniCPM Apps：需求基线与 `DuplexSession` 接口契约

本文档是 `omni-duplex` 与 `minicpm-design` 协同对齐后的正式需求与接口边界基线（冻结于 2026-12-04），指导双方下一阶段的并行演进：以 **macOS M1 全双工纯语音闭环** 为首要目标，让 `omni-duplex` 先取得独立会话控制权与内存媒体边界，再渐进接入视觉、深度插话与传统单工扩展。

> 现行已验证的 P0 文件/命令行进程协议仍记录在 [macOS 宿主与推理进程](session-protocol.md)；本文定义的是下一阶段落地的目标架构、演进路线与接口契约。

---

## 1. 核心决策总账（13 项基准）

| 维度 | 锁定决策 | 直接工程后果 |
|---|---|---|
| **1. App 主形态** | M1 **全双工优先**：复用 `minicpm-design` 现有主题（“纸与器”）、侧栏、设置与资源框架，传统文字/单图聊天按引擎能力隐藏至 M3 | 不再为传统聊天框做伪兼容；`MiniCPMCore` / `MiniCPMUI` 既有壳与规则直接承接全双工 |
| **2. 平台与双端拆分** | **下一阶段拆分 macOS 与 iOS App 独立维护**；M1 仅交付 **macOS 真机闭环**，iOS 暂缓真机集成但保持核心状态/协议语义同步 | 让 macOS 专注桌面体验与沙盒 Helper 隔离，不在 M1 提前背负 8 GB iPhone 内存压缩阻塞 |
| **3. 脱离传统 `llama.cpp`** | M1 达到**脱离层 1（控制与数据面独立）**：拆除 `omni.cpp` 单 TU 拼接、旧线程队列、CLI 参数与默认写盘，建立 5 段独立接口与内存 `libomni_duplex` C API；算子暂复用 `ggml` / `libllama` | 先取得完整控制权与数据面边界，后续可逐阶段替换原生 Metal / Core AI 算子而不改上层 |
| **4. 媒体 I/O 归属** | 统一归 **Apple App 平台音频层**（`AVAudioEngine` + `VoiceProcessingIO`）；`omni-duplex` 只收发内存 PCM 与可选图像 | `L1` 朱砂采集灯、`L3` 耳机切外放暂停、AEC、瞬时本地静音与双轨录音全部基于硬件真相；CLI 仅留作调试工具 |
| **5. macOS 进程拓扑** | **独立沙盒 Helper / XPC** 包装 `libomni_duplex`（`SessionSupervisor` 管理，framed 控制 + 二进制/共享内存帧） | 保留 `Quarantined` 崩溃与 GPU 悬停隔离，支持 App 与 Helper 分列采样 `phys_footprint`；C API 保持纯正以便 M2 iOS 进程内链接 |
| **6. 视觉切入节奏** | **M1 纯语音打穿**（`push_unit` 预留可选图像字段）；**M2** 先开放“随话附一帧”，再开放 1 fps 摄像头与 macOS `ScreenCaptureKit` 屏幕共享 | M1 稳态占用保持在 ~3.65 GiB 量级、无 VPM/相机变量，聚焦语音实时性与稳定度 |
| **7. 打断、插话与控制** | **M1** 做确定性手动控制（“停下这次回应” + “先听我说”即 `interrupt + force_listen`）+ `VoiceProcessingIO` 外放 AEC；**M2** 做 VAD 自动插话与 `KvInterleave.tla` 未听 KV 回滚 | 立刻解决嘈杂环境与可控性，不以未成熟自动插话阻塞首期闭环 |
| **8. 字幕与用户记录** | **M1** 展示**模型回应文字 + 用户发言片段/双轨波形**，不引入用户 ASR；**M2** 评估可选 Apple 本机离线听写（标明仅供参考） | 避免额外端侧功耗与“听写错字但模型听对了”的割裂 |
| **9. 通话留存与零落盘** | **普通会话默认完整双轨通话留存**（App 侧按统一时钟保存用户录音 + 模型回复音频 + 模型文字 + `L5` 暂停空白 + 测量摘要，支持整段回放）；**临时对话严格零落盘（`I5`）**；**引擎本身默认零落盘** | 既补齐 M1 无用户 ASR 时的完整回顾体验，又通过 App 侧 `I9` 附件管理守住隐私隔离边界 |
| **10. 长会话与滑窗 KV** | **M1** 落地**滚动控制账本 + turn 级滑窗 KV 淘汰**（解除 60 秒上限，保护 `system_preserve_length`，支持 10+ 分钟连续通话） | 运行详情如实展示 `kv_used / kv_capacity` 与已淘汰轮数 |
| **11. 常驻与暂停恢复** | **权重常驻（`ModelBundle`）与单次会话（`DuplexSession`）分离**（结束仅复位 KV 不重载权重）+ 真实 **`Suspend / Resume`**（排空 GPU、保留 KV、`L2/L3`）+ 空闲卸载 | 避免每次开关通话重等 ~2 秒权重加载；满足耳机断连/过热/静默暂停与人工恢复 |
| **12. 模型、人设与四层测量** | **M1** 支持本地目录导入校验（断点下载器放 M2）、场景/人设/回答语言与默认预设音色（移除无底层对应的语速滑块）、**双工专属四层测量与真实生效参数** | 坚持“看得见真实能力、缺字段隐藏绝不填 0、绝无假开关” |
| **13. 实时性目标** | **M1** 保**“跟得上 1s 实时节拍不积压”**（独立 `LLM → TTS` 边界 + 已验证的 `overlap_encode`）；**M1.5 / M2** 推进流式条件切片提前启动 TTS 压低首音 | 先稳定消除积压，再系统性优化首音延迟 |

---

## 2. 端到端系统架构与所有权边界

```mermaid
flowchart TB
    subgraph MACAPP["MiniCPM macOS App（M1 主交付）"]
        UI["SwiftUI + MiniCPMUI\n纸与器主题 · 双轨波形 · 通话回放\n朱砂采集灯 L1 · 四层双工测量与参数"]
        CORE["MiniCPMCore 规则层\n会话容器 · I1-I10 / L1-L5 · 热保护策略\nModelLifecycle · 隐私/临时对话控制"]
        AUDIO["macOS 音频与录音宿主\nAVAudioEngine + VoiceProcessingIO AEC\n路由监听 L3 · 普通会话双轨录制 · 瞬时静音"]
        STORE["本地存储与资产\n本地模型目录校验 · I9 音频归档回收\n临时会话完全绕过写入器 I5"]
    end

    subgraph IPC["macOS 沙盒 Helper / XPC 边界（崩溃与 GPU 隔离）"]
        SUP["SessionSupervisor（主 App 侧）\n超时看门狗 · SIGKILL/reaped 隔离 · footprint 采样"]
        HELPER["omni-duplex-helper（独立沙盒进程）\nframed 控制指令 + 二进制/共享内存 PCM 帧"]
    end

    subgraph ENGINE["libomni_duplex 核心库（纯内存、默认零落盘；M2 iOS 进程内直连）"]
        BUNDLE["ModelBundle（权重常驻池）\nLLM / APM / TTS / Token2Wav / M2 VPM"]
        RT["omni::Runtime 控制内核\n单控制线程 · 滚动账本 · epoch / M2 kv_revision\nActive ⇄ Draining -> Suspended -> Active / Quarantined"]
        PIPE["五段独立计算边界\n1.APM | 2.VPM M2 | 3.DuplexLM+Turn 滑窗KV | 4.TTS | 5.Token2Wav"]
    end

    UI <--> CORE
    CORE <--> AUDIO
    CORE <--> STORE
    AUDIO -- "普通会话写入双轨音频" --> STORE
    AUDIO <-->|"16kHz PCM in / 24kHz PCM(id,epoch) out"| SUP
    CORE <-->|"生命周期 / force_listen / Suspend / 遥测"| SUP
    SUP <--> HELPER
    HELPER <--> BUNDLE
    HELPER <--> RT
    RT <--> PIPE
```

### 2.1 唯一权威所有者

| 概念 / 状态 | 唯一权威所有者 | 关键约束 |
|---|---|---|
| **硬件采集真相（`L1` 朱砂灯）** | App 音频宿主（`AVAudioEngine`） | 引擎 `Listening` 不代表麦克风在采；双麦关闭、准备中、暂停态严禁亮朱砂 |
| **外放 AEC、路由切换（`L3`）、物理停播** | App 音频宿主（`VoiceProcessingIO`） | 耳机切外放立刻停播停采并触发 `suspend()`；打断时先清本地播放环再向引擎发 `interrupt()` |
| **普通通话双轨录音与回放** | App 存储层（`I9`） | 按统一时间轴保存用户 16 kHz + 模型已播 24 kHz + `L5` 暂停空白元数据；临时会话（`I5`）不创建任何文件句柄 |
| **权重加载/卸载与 Helper 生死** | `ModelLifecycle` + `SessionSupervisor` | 权重常驻 Helper；`Quarantined` 或崩溃时必须 `SIGKILL` 并等 `reaped` 确认退出后才允许重拉并重新加载 |
| **输入顺序、`epoch`、在途 GPU 栅栏、`Suspend` 排空** | `omni::Runtime`（单控制线程） | 状态只在 `Runtime::apply` 原子提交；`CompleteSuspend` 发出前所有在途计算必须归零 |
| **KV 容量水位与滑窗淘汰** | `omni-duplex` `DuplexLM` 阶段 | 永久保护 `system_preserve_length`，优先按整 `turn` 淘汰，向 App 如实上报水位与裁剪计数 |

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
- **故障隔离语义**：会话进入 `Quarantined` 或 Helper 异常退出时，`SessionSupervisor` 强制 `SIGKILL` 并等待 `reaped` 确认进程回收，随后将 `ModelBundle` 标回 `Unloaded`，由 App `ModelLifecycle` 提示用户显式重试，绝不复用脏进程。

### 4.2 配置契约

**1. `BundleConfig`（加载权重时传入，变更需排空重载）**

| 字段 | 类型/约束 | 说明 |
|---|---|---|
| `model_dir` | 绝对路径 | 本地 MiniCPM-o 4.5 目录；加载前校验 LLM、audio、tts、projector、token2wav 五组必需资产 |
| `enable_vision` | `bool` | **M1 固定 `false`**；M2 按需加载 `vision/`（并可独立卸载） |
| `voice_profile` | 音色包标识/路径 | 成对绑定 `ref_audio` 与 `prompt_cache.gguf`（M1 提供默认预设音色） |
| `n_ctx` | `int32` | 默认 `4096`，支持档位/参数调节（如 `2048` / `4096` / `8192`） |
| `n_gpu_layers` | `int32` | LLM / TTS GPU offload 层数（默认 `99`） |
| `vocoder_device` | `"cpu" \| "gpu:0"` | Token2Wav 执行设备选择 |
| `n_threads` | `int32` | CPU 线程数（默认按平台调优值） |
| `debug_record_dir` | 可选路径 | **默认空（严格零落盘）**；仅开发调试显式传入时才写 `runtime.ndjson` / 原始音频 |

**2. `SessionConfig`（每次创建会话传入，毫秒级生效，不重载权重）**

| 字段 | 说明 |
|---|---|
| `session_id` | 宿主生成的 UUID |
| `system_prompt` | 由 App 场景（`life`/`work`/`game`/`community`）、人设、称呼与回答语言拼装生成 |
| `startup_listen_units` | 会话开局强制 `Listen` 单元数（默认 `3`，可调） |
| `listen_prob_scale` | 开口倾向调节因子（默认 `1.0`，支持会话中动态更新） |
| `max_new_speak_tokens_per_chunk` | 单单元最大语音文本 token 数（默认 `26`） |
| `llm_temperature` / `tts_temperature` | LLM 与 TTS 采样温度（TTS 默认 `0.8`） |
| `sliding_window` | `{ enabled: true, mode: "turn_with_unit_fallback", high_water_tokens, low_water_tokens }` |
| `overlap_encode` | 是否启用 CPU 声码器与下一帧编码重叠（M1 默认开启，可切换对比） |

### 4.3 上行指令（App → Helper → `libomni_duplex`）

| 指令 | 语义与前置约束 |
|---|---|
| `push_unit(unit_seq, pcm_16k_int16, optional_image_bytes, flags)` | 仅在收到对应 `input_credit` 后投递；`pcm_16k_int16` 为 1 秒单声道 16 kHz PCM；`optional_image_bytes` 在 M1 为空，M2 承接静帧/1 fps 图像；`flags.force_listen` 强制本单元仅听不说。用户静音麦克风时，由 App 音频层决定喂静音帧保持时间线或暂停。 |
| `interrupt()` | 递增 `epoch` 并下发 `CancelEpoch`，使旧输出提交点作废、作废未出队音频；此前已接纳输入继续结算，不清空 KV（M2 结合 `ack_playback` 裁剪未听 KV）。 |
| `set_force_listen(enabled)` | 配合 `interrupt()` 构成“先听我说”：开启时立即打断当前回应，并对后续单元持续强制 `Listen`，直至取消。 |
| `update_runtime_params(params)` | 运行期热更新安全参数（如 `listen_prob_scale`），不触及权重与 KV 结构。 |
| `suspend()` | 触发 `Active → Draining → Suspended`：立即停止新单元准入、递增 `epoch` 作废未播输出、等待全部在途计算与 GPU 栅栏归零，**保留当前 KV**。 |
| `resume()` | 仅由用户显式恢复操作触发（`L2`）：从 `Suspended` 迁回 `Active`，分发新的 `input_credit`。 |
| `finish()` | 停止接纳新单元；若当前 `epoch` 存在未封口语音轮次，经 `SealSpeech` 冲刷尾音后迁入 `Closed`（复位会话 KV，保留 `ModelBundle`）。 |
| `abort()` | 宿主强制中止：跳过尾音冲刷，若在限定时间内未退出则由 `SessionSupervisor` 发 `SIGKILL` 并等待 `reaped`。 |
| `ack_playback(id, epoch, played_frames)` *(M2)* | 上报硬件已实际播放到的 PCM 前沿，用于 `KvInterleave.tla` 未听输出识别与重放。 |

### 4.4 下行事件与结构化测量（`libomni_duplex` → Helper → App）

| 事件 | 负载与契约含义 |
|---|---|
| `bundle_loading(stage, fraction?)` | 加载阶段：`mapping \| warming_up`，无真实进度时不补假百分比 |
| `bundle_ready(footprint_bytes)` | 权重常驻就绪 |
| `session_ready(session_id, kv_system_tokens, kv_capacity)` | 会话 KV 与 system/voice prefill 完成 |
| `input_credit(next_unit_seq, prefetch)` | 有界背压许可；`prefetch=true` 表示 `overlap_encode` 提前准入下一编码单元 |
| `stage(unit_seq, epoch, stage)` | 当前推进阶段：`encode \| llm \| tts \| t2w` |
| `decision(unit_seq, epoch, kind, text, metrics)` | `kind: listen \| speak \| listen_with_tail`；旧代次 LLM 完成只归还资源，不向 UI 投递文本；附带本次 `UnitMetrics` 与 `KvTelemetry` |
| `audio_pcm(unit_seq, epoch, pcm_24k_int16_bytes, frames, final)` | **仅通过 `AudioAccepted` 软件提交点后发出**；`pcm_24k_int16_bytes` 为独立所有权内存块，不再强制先写 `reply.wav` |
| `interrupted(new_epoch)` | 代次切换确认（不等同于扬声器物理静音确认） |
| `suspended(kv_used, kv_capacity)` | 所有在途任务已安全归零，GPU 空闲且 KV 已保留 |
| `resumed(epoch)` | 会话恢复运行 |
| `closed(admitted_units, dropped_turns, summary_metrics)` | 会话正常收尾，KV 已重置 |
| `faulted(life, code, message)` | `life: failed \| quarantined`；若带未知在途设备任务必须进入 `Quarantined` |

**结构化测量字段（所有字段均为真值或省略，绝不以 `0` 占位）**：
- `UnitMetrics`：`ms_apm`、`ms_vpm?`、`ms_llm_prefill`、`ms_llm_decode`、`ms_tts`、`ms_t2w_mel`、`ms_t2w_vocoder`、`ms_unit_wall`、`pending_units`、`rtf`（单单元处理耗时 / 1.0s）。
- `KvTelemetry`：`kv_used`、`kv_capacity`、`kv_system_preserved`、`dropped_turns`、`dropped_units`。
- 宿主进程内存（由 macOS `SessionSupervisor` 独立采集）：`app_footprint_bytes`、`helper_footprint_bytes`、`system_memory_pressure`。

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

| 验收门 | 可观察通过条件（必须真实运行验证） |
|---|---|
| **门 1：引擎解耦与默认零落盘** | `libomni_duplex` 脱离 `omni.cpp` 单 TU 拼接与 `tts_thread_info->queue`；无 `--debug-record-dir` 时在工作目录、容器目录及系统日志中零语音/正文落盘；C++ 轨迹（含 `Suspend/Resume`、`ForceListen`）全量通过 TLC 重放 |
| **门 2：macOS 沙盒与权重常驻** | 签名后的 `.app` 脱离开发目录从 **Finder** 启动；导入本地 MiniCPM-o 4.5 目录校验通过并加载常驻；连续“开会话 → 结束 → 再开会话”时第 2 轮不重载权重（`< 500 ms` 就绪） |
| **门 3：10 分钟长会话与实时节拍** | 持续语音通话 ≥ 10 分钟，期间真实触发 turn 级滑窗淘汰（详情可见 KV 水位回落与 `dropped_turns > 0`），`decision P95` 跟得上 1s 节拍无持续积压，全程无崩溃无 OOM |
| **门 4：控制、外放 AEC 与 `L1–L5`** | 扬声器外放经 `VoiceProcessingIO` 不自激复读；手动打断后本地瞬间停播且旧 `epoch` 音频不通过提交点；开启“先听我说”期间模型持续 `Listen`，释放后恢复回应；拔耳机切外放自动 `Suspend` 排空 GPU 并灭 `L1`，人工点“外放继续”（`L2`）后保留前文继续对话 |
| **门 5：双轨留存 vs 临时对话 `I5`** | 普通会话结束后可回放时间轴对齐的用户原声与模型原声，并附模型文字与 `L5` 暂停空白；删对话 7 秒内可撤销，过期清理音频文件；**临时对话**全程审计容器与系统日志确认零文件残留 |
| **门 6：故障隔离与测量真实性** | 注入 Helper 异常或超时后主 App 不崩溃，先 `SIGKILL` 等 `reaped` 再允许重试恢复；详情展示五阶段耗时、KV 水位及 App/Helper 分列 `phys_footprint`，未测项隐藏不补 0 |

### 6.2 后续里程碑（M1.5 / M2 / M3）

- **M1.5（首音低延迟优化）**：基于 M1 切出的独立 `LLM → ConditionChunk` 接口，实现按条件切片流式提前启动 TTS / Token2Wav；在 M5 上对照 M1 基线复测首音延迟与语音质量。
- **M2（实时看画面 + 深度插话 + iOS 真机切入）**：
  - 视觉两步：先“随话附一帧”，再 1 fps 摄像头与 macOS `ScreenCaptureKit` 屏幕共享（区分取景预览与实际送入的 `L1` 边界）；接入 VPM 按需卸载与 4 档热/电量降载阶梯（`1 fps → 1 帧/3s → 仅音频 → Suspend`）。
  - 深度打断：客户端 VAD 自动插话、`KvInterleave.tla` 按 `ack_playback` 前沿裁剪未听 KV、主动提醒冷却预算与可选 Apple 本机离线听写补充用户字幕。
  - 资产与 iOS：完整断点下载器与资产清单校验；评估非 F16 模块量化并启动 iOS 进程内真机验证（独立演进的 iOS App）。
- **M3（单工图文扩展与多后端合流）**：在 `libomni_duplex` 同权重底座上增加 `TurnBasedSession`（单工多轮文字/单图问答），重开 App 文字聊天、单图、重生成、续写、“定格提问”与“实时转文字”；支持按 `I4` 排空切换 MiniCPM-o 与 MiniCPM-V / LES 模型；与核心计算可替换层（Metal / Core AI / LES）合流。

---

## 7. 关联文档索引

- 仓库内部：[架构总览](architecture.md) · [三方协议对齐](protocol-alignment.md) · [后端接入契约](backend-contract.md) · [现行 P0 进程协议](session-protocol.md) · [KV 交错回滚规约](../formal/specs/KvInterleave.tla) · [M5 对照验证](../verification/duplex-ab/README.md) · [Omni 全功能补齐清单](feature-roadmap.md) · [性能与内存优化清单](performance-roadmap.md)
- 邻仓客户端规格（`minicpm-design`）：`docs/01-product.md`、`docs/02-structure.md`、`docs/04-privacy.md`、`docs/07-platforms.md`、`docs/08-client-architecture.md`、`docs/09-live-session.md`
