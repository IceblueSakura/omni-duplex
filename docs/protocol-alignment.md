# 三方协议对齐（C++ 内核 ↔ TLA+ 规约 ↔ `llama.cpp-omni`）

本文档记录 `omni-duplex` 控制内核、三份 TLA+ 规约与上游推理引擎 [`tc-mb/llama.cpp-omni`](https://github.com/tc-mb/llama.cpp-omni)（固定核查提交 `7bee433`，即 `tag: b301`）之间的协议对齐结果，作为后续实现真实推理适配器的直接依据。

> 核查基准：`~/workspace/llama.cpp-omni`（commit `7bee43349f06c1ba979b1e36fb2a3e914ae24ab0`，核查模块：`tools/omni/omni.h`、`omni.cpp`、`vision.cpp`、`audition.cpp`、`tts-condition-graph.*`、`token2wav/token2wav-impl.h` 及 `tools/server/protocol.h`、`session.h`）。

---

## 1. 四层流式边界对齐

在真实推理链路中，“一次用户输入”到“一段可播放的 PCM”跨越四个不能混用的边界。下表给出三方的精确对应关系：

| 层级 | `llama.cpp-omni` 实现事实 | `omni-duplex` 规约定位 | 对齐与约束结论 |
|---|---|---|---|
| **1. 输入单元（Input Unit）** | `OmniDuplexFrame` / `duplex_encoder_thread_func`（VPM 与 APM 可并行编码）；`duplex_do_prefill_one` 与 `duplex_do_decode` 在单一 LLM 工作线程按帧顺序访问 `ctx_llama` | 主模型：1 个 `input_id` 对应 `Encode → LLM`；边界模型：一个 `turn` 可包含多个 `unit` | VPM/APM 内部可并行，但必须等两路编码与数据搬运**全部完成**后才上报一次 `CompleteEncode`；同一个 `llama_context` 绝对不允许并发执行 prefill/decode |
| **2. 条件片段（Condition Chunk）** | `duplex_do_decode` 按 `step_size = 10` 收集有效文本 token ID 与对应的 LLM `hidden_states`（`max_new_speak_tokens_per_chunk = 26`），送入 `tts_condition_graph_forward` 生成 TTS 条件向量 | 主模型当前抽象为每输入至多 1 个语音块；边界模型展开为每 unit 多个 `condition` 片段 | 上游在一次输入上可产生多个条件片段（1 对多）。适配器必须保证“有效 token ID 与 `hidden_states` 对齐”的前置条件，并将普通文本与特殊控制 token 剥离 |
| **3. 语音轮次（Speech Turn）** | `omni_context` 维护特殊控制 token：`<|speak|>`、`<|listen|>`、`<|chunk_eos|>`、`<|chunk_tts_eos|>`、`<|turn_eos|>`、`</unit>`；开局 `force_listen_count = 3`；`tts_thread_func_duplex` 跨 chunk 保留 TTS KV 与历史 token | 边界模型区分 `chunk_end`（不清空状态）、`NaturalListen`（封口当前轮次）与 `turn_end`（有序冲刷尾音） | `is_chunk_end` **绝对不能**清零 TTS/T2W 跨片段缓存；自然进入 `<|listen|>` 只封闭当前说话轮次并排入 `turn_end` 标记，**不递增 `epoch`**，也**不停止**麦克风/摄像头输入 |
| **4. 声学波形窗口（T2W Window）** | `t2w_thread_func_cpp` 使用 `CHUNK_SIZE = 25`、`PRE_LOOKAHEAD = 3`、`WINDOW_SIZE = 28`，初始填充 3 个静音 token `4218`；`is_last_window = is_final && token_buffer.size() <= 28`；输出 24kHz float32 PCM | 边界模型抽象为滑动窗口 `Chunk + Lookahead` 与终态 `FlushTail`；主模型 `PublishAudio` 将 PCM 移入独立存储 | 只有 `is_final` 且剩余 token 不足一个完整窗口时才触发 `is_last_window` 重置；通过 `audio_output_cb` 产出的 PCM 必须立即复制或移交独立所有权，不能继续借用槽位或引擎内部缓冲 |

> 注：边界模型（`StreamingBoundaries.tla`）中使用 `Chunk = 2, Lookahead = 1` 验证逻辑覆盖与守恒，上游的 `25 / 3` 是工程参数实例，二者语义完全同构。

---

## 2. 打断取消与资源生命周期对齐

### 上游现状与隐患

`llama.cpp-omni` 当前使用单个全局原子标志 `std::atomic<bool> break_event` 协调打断：
- `stop_speek()` 清空 `tts_thread_info->queue`；
- `tts_thread_func_duplex` 检测到 `break_event` 后清空队列和 TTS KV cache；
- `t2w_thread_func_cpp` 检测到 `break_event` 后清空队列、重置 `token_buffer`，并**由 T2W 线程单方面将 `break_event = false` 复位**。

这种实现在真实并发下存在两处协议风险：
1. **多消费者复位竞态**：如果 T2W 先复位 `break_event`，而 LLM 或 TTS 线程尚未观测到本次打断，可能错过打断信号或误清下一轮状态。
2. **队列清空不等于设备空闲**：清空 CPU 侧指针队列时，GPU/Metal 上正在运行的计算任务可能仍在读写对应缓冲区，缺少独立的在途引用追踪与栅栏等待。

### `omni-duplex` 对齐方案

- **单调代次替代布尔标志**：以单调递增的 `epoch` 替代 `break_event`。每次 `UserInterrupt`、`BeginSuspend`、`RequestClose`、`ReportFault` 递增 `epoch` 并下发 `CancelEpoch`。各执行线程比较任务携带的 `job.epoch` 与当前有效代次即可判定结果是否过期，彻底消除多方复位竞态。
- **独立引用计数保护资源**：槽位进入 `Retiring` 只代表“不再接受新任务使用”，只有等 `jobs` 中引用该 `slot` 的全部后端任务提交安全完成（设备栅栏已满足）后，才允许 `ReclaimSlot`。
- **出队与播放提交分离**：从 `audio_q` 取出块（`BeginRender`）后、真正交给声卡前（`CommitRender`），内核再次核对 `epoch` 与 `life`，防止打断窗口期的陈旧音频被送入播放。
- **不可证明结束时的隔离策略**：若悬停任务超时或设备调用失败导致无法确认硬件访问已停止，迁移至 `Quarantined` 终态，保留 `jobs` 与 `slot_lease` 不予释放。

---

## 3. KV 缓存交错与回滚策略对齐

### 上游现状

`llama.cpp-omni` 的 `omni_context` 目前提供两类 KV 管理机制：
- **滑动窗口淘汰（`SlidingWindowConfig`）**：按 `turn_id` 优先整轮淘汰较早对话，若只剩当前未收尾轮次则退化为按 `UnitEntry` 淘汰，并维护 `system_preserve_length` 保护系统前缀；
- **全量重置（`clean_kvcache`）**：通过 `llama_memory_seq_rm(mem, 0, n_keep, n_past)` 清除 `[n_keep, n_past)` 并把 `n_past` 重置回 `n_keep`。

上游**尚未实现**“按用户实际已听到的播放进度回滚 LLM KV”。

### 分阶段落地策略

1. **阶段一（当前内核 + 初始后端接入）**：采用主模型策略——用户打断仅推进输出 `epoch` 取消旧语音输出，保留全部已接纳输入与 LLM 既有序列（或按显式会话边界重置），不隐式截断交错写入的 KV。
2. **阶段二（接入 `KvInterleave.tla` 回滚契约）**：
   - 将“已接纳输入”和“推测输出”写入持久有序记录表（`ledger`），物理 KV 仅视为可重建投影；
   - 引入独立于 `epoch` 的 **`kv_revision`**；
   - 发生打断时，从记录表移除未获播放确认的输出（保留系统前缀、已确认输出和穿插到达的新输入，例如 `输入 A → 未确认输出 X → 输入 B` 变为 `输入 A → 输入 B`），递增 `kv_revision`，关闭新 KV 写入；
   - **必须先等待所有旧版本 LLM 写入任务排空**，再执行原子 `Replay`（从有效检查点或系统前缀重算保留序列的因果依赖，**严禁**简单从 KV 张量里挖掉中间几行了事）。

---

## 4. 三规约组合同步要求与核心并发场景

### 将三份规约合入同一 C++ 实现时必须满足的 6 条同步约束

1. **统一输入身份**：主内核的 `input_id`、边界模型的输入单元和 KV 记录表的输入事件映射到同一稳定编号；在边界层允许 1 个 `input_id` 展开为多个条件片段。
2. **恢复期准入锁门**：`StartLlm` 除检查主内核前置条件外，还必须确认 KV 状态机处于 `Ready`（`committed` 只代表逻辑输入推进前沿，恢复重放期间物理 KV 尚未就绪）。
3. **代次计数器隔离**：输出取消用 `epoch`，KV 失效/裁剪用 `kv_revision`，二者职责不同，禁止合并为同一个整数。
4. **跨片段状态清洁重置**：新轮次复用 TTS 或 Token2Wav 上下文前，必须先等待上一代次的旧任务全部安全结束，再重置 `tts_n_past_accumulated`、`tts_token_buffer` 与 `token2wav_buffer`。
5. **连续输出确认**：`KvInterleave.tla` 要求的输出确认必须是连续、已提交播放的有序前沿，不能把未到达声卡缓冲的软件队列出队误当成“用户已听到”。
6. **全链路统一排空**：`BeginSuspend`、`RequestClose`、`Quarantine` 必须覆盖 VPM、APM、LLM、TTS、Token2Wav、异步传输与保留的媒体缓冲区。

### 接入真实后端后必须覆盖的 7 个并发交错场景

1. **插话保留**：输出 X 正在生成期间输入 B 到达，随后 X 被打断——B 必须保留并继续完成推理或重放。
2. **迟到任务拦截**：TTS / T2W 旧任务在 `epoch` 递增后才回报完成——只能归还槽位引用，绝对不能把旧 PCM 重新入队。
3. **播放提交竞态**：音频块已从 `audio_q` 取出、尚未 `CommitRender` 时发生打断——提交点必须拦截并丢弃该块。
4. **延迟回收防线**：槽位已标记为 `Retiring`，但设备同步栅栏未到——即使 CPU 对象准备就绪也不得复用该槽位。
5. **有界背压**：`audio_q` 满而上游计算完成——必须在授权容量内等待发布，既不无限扩张队列，也不静默丢弃有效片段。
6. **自然 Listen 遇队列满**：`SPEAK` 后自然切换 `LISTEN`，恰逢条件队列满——先禁止本轮新增条件片段，待队列有空位后再有序追加 `turn_end` 冲刷标记。
7. **退后台与关闭排空**：进入 `Draining` 或 `Closing` 后立即停止新输入接纳，直到全部真实后端引用归还，或因无法确认而进入 `Quarantined`。

---

## 5. 从协议内核演进到生产推理后端的 5 项待补能力

| 编号 | 当前状态 | 后续接入目标 |
|---|---|---|
| 1 | `OmniDuplexRuntime` 每输入至多 1 个抽象语音块 | 在适配器中支持单个 `input_id` 驱动多个 `condition` 片段，并对接 `turn_end` 有序冲刷 |
| 2 | `ManualBackend` 为单线程手动推进的测试替身 | 实现基于并发工作线程 + 控制线程 completion mailbox 的真实 `BackendPort`，接通 Metal/CoreML 事件栅栏 |
| 3 | `Config::num_inputs`、`interrupt_budget`、`suspend_budget` 为有限验证预算 | 设计长会话输入账本回收、可重试 `attempt` 编号与数值溢出防护规约 |
| 4 | 仅在主内核实现逻辑输出取消 | 按阶段二计划接入 `KvInterleave.tla` 的记录表、裁剪与重放恢复机制 |
| 5 | 无音频设备回调；`apply()` 每次会复制状态并校验 | 保持 `Runtime` 独立运行于控制线程，仅通过无锁/预分配环形缓冲向 CoreAudio 等实时音频回调交付 PCM |
