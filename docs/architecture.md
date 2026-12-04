# 架构总览

本文说明 `omni-duplex` 控制内核解决的核心问题、系统内各标识的分工边界，以及单控制线程事务化提交模型。

---

## 1. 为什么需要独立的控制协议内核

全双工多模态语音/视频交互同时存在**音频/视频采集、多模态编码、LLM 预填充与解码、TTS 声学合成、Token2Wav 波形生成、音频播放**多条异步流水线。如果直接用若干布尔标志（如 `break_event`）和共享互斥锁协调这些阶段，实际工程中极易出现四类典型错误：

1. **计算未结束就提前释放缓冲区**：用户发起打断后，控制面清理了任务队列或标记槽位空闲，但 GPU/Metal/异步拷贝仍在读取中间张量或槽位内存，引发悬垂访问或数据损坏。
2. **音频出队与播放提交之间发生打断**：音频块刚从输出队列取出、尚未真正提交给播放设备前，用户恰好打断说话；如果只在出队时检查是否取消，旧音频仍会被送入播放。
3. **把自然停顿（Listen）当成用户打断（Interrupt）**：模型在回答结束时自然切换到倾听状态，此时应当等已经生成的语音有序播放完毕（turn-end flush），而不能用打断逻辑直接丢弃尾部音频，也不能停止麦克风和摄像头继续输入。
4. **KV 回滚误删插话期间的新输入**：用户说话 A → 模型开始回复 X（未播放完）→ 期间用户输入 B → 用户打断。若直接按 KV cache 长度截断回 X 之前的坐标，会连带丢弃已经到达的输入 B。

`omni-duplex` 把“协议决策与生命周期控制”从“张量数值计算”中剥离出来：由 C++20 控制内核严格裁决状态迁移与资源回收条件，底层推理引擎只作为受控的 `BackendPort` 执行单元。

---

## 2. 七大核心标识与状态维度

全双工协议必须区分不同的生命周期，绝不能只用一个计数器或“代次”混用全部边界。系统明确划分以下 7 个正交标识：

| 标识 | 所属层面 | 变化时机 | 核心职责 |
|---|---|---|---|
| `input_id` | 主控内核 | 每次 `AdmitInput` 单调递增 | 唯一标识一次被接纳的音/视频输入单元；**永不因打断而撤销或复用** |
| `epoch` | 主控内核 | 仅在 `InitSystem`、`UserInterrupt`、`BeginSuspend`、`RequestClose`、`FinishScenario`、`ReportFault` 时递增 | 标识当前有效的**输出取消代次**。旧代次任务可以安全完成以归还资源，但不能发布或播放旧输出 |
| `slot_lease` | 主控内核 | 每次 `StartLlm` 分配空闲槽位时递增（回收时**不清零**） | 标识中间资源槽位的当次租约世代，防止已复用槽位收到上一个所有者的迟到回调 |
| `kv_revision` | KV 规约 | KV 触发打断回滚或滑窗裁剪时递增 | 标识当前 KV 投影版本；与输出 `epoch` 分离，防止旧 KV 写入任务在恢复期提交 |
| `turn_id` | 流式边界 | 模型开启新一轮语音回复时递增 | 标识一次连续的说话轮次（可跨越多个输入单元） |
| `chunk_seq` | 流式边界 | 同一 `turn_id` 内产生新的条件/语义片段时递增 | 标识一次语音条件片段；普通片段结束**不得**清空 TTS/Token2Wav 跨片段状态 |
| `window_seq` | 流式边界 | Token2Wav 按滑动窗口切出 PCM 时递增 | 标识输出音频窗口顺序及是否为该轮次的最终收尾窗口（`final`） |

> **关键原则**：`Phase::Listening` 与 `Phase::Speaking` 仅表示当前交互决策，不代表设备任务空闲或资源可以回收。即使 `phase` 切回 `Listening`，仍在运行的后端任务仍持有对应槽位引用。

---

## 3. 单控制线程事务化提交模型

`Runtime` 实例严格归属于构造它的控制线程（`owner_thread_`）。跨线程调用 `apply()` 会立即返回 `ApplyStatus::WrongThread` 且不读取任何内部状态；读取接口（`snapshot()`、`enabled_events()`、`validate()`）在非拥有线程上抛出 `std::logic_error`。

每次状态转移在逻辑上是一个完整的事务：

1. **前置条件检查（`check_event`）**：验证生命周期、容量、round-robin 调度顺序和完整 `JobToken` 身份。不满足时直接返回 `Blocked` 或 `Invalid`，原状态纹丝不动。
2. **私有副本归约（`reduce`）**：深拷贝当前 `Snapshot`，仅在临时副本上推进状态，并记录需要外部执行的 `Effect`。所有动态内存分配都发生在提交之前。
3. **安全不变量校验（`validate_snapshot`）**：在临时副本上验证结构、账本、租约、队列与终态约束。生产模式在校验前只回收已提交且无活跃引用的媒体记录。
4. **原子提交（`noexcept swap`）**：全部校验通过后，以无异常的指针交换完成提交，随后将 `Effect` 返回给调用层。

```mermaid
sequenceDiagram
    participant App as 控制线程 / 调度器
    participant RT as omni::Runtime
    participant BE as BackendPort
    participant Audio as 音频输出层

    App->>RT: apply(StartT2w)
    RT-->>App: Applied + SubmitJob{token(epoch=1, lease=1)}
    App->>BE: try_submit(token)

    Note over App,Audio: 音频完成并进入队列
    BE-->>App: poll_completion() -> CompleteT2w{token}
    App->>RT: apply(CompleteT2w) -> apply(PublishAudio) -> apply(BeginRender)
    RT-->>App: Applied (render_pending = id, epoch = 1)

    Note over App,RT: 出队后、真正提交播放前发生用户打断
    App->>RT: apply(UserInterrupt)
    RT-->>App: Applied (epoch: 1->2, CancelEpoch)
    App->>BE: notify_cancel(epoch=2)

    App->>RT: apply(CommitRender)
    RT-->>App: Applied + AudioDropped (epoch mismatch)
    Note over Audio: 旧音频在软件提交点被拦截丢弃
```

### 3.1 有限与滚动账本

`Config::rolling` 选择同一控制内核的生产模式。输入 ID 和 slot lease 不复用；只有 ID 不超过 `committed` 且不再由在途任务、槽位、音频队列或待提交播放引用时，才移除该记录。记录按绝对 ID 稀疏保存，因此悬而未决的旧音频也不会保留它和当前输入之间整段已结算的历史。已播放顺序只保留单调水印；历史交付由 `AudioAccepted` 消费者自行归档。尾音封口使用 `admitted+1`，仍保留封口记录以拒绝后续输入。

有限模式保留全索引、完整 `published` / `rendered` 和输入/打断/暂停预算，供原格式 TLC 重放。滚动快照不属于该形式化投影；诊断接口不会将它序列化为 TLC 配置或轨迹。滚动模式的稀疏回收与容量由 C++ 测试验证，不宣称有限轨迹证明了无界会话。

---

## 4. 三份形式化规约的分工与协同

当前仓库通过三份彼此独立、接口互补的 TLA+ 规约覆盖不同抽象层次的问题：

1. **`OmniDuplexRuntime.tla`（已落地 C++20）**：单会话核心控制协议。涵盖输入接纳、四阶段 round-robin 调度、完整任务身份与槽位租约、两阶段播放提交、打断、挂起/恢复、关闭/故障与资源隔离。
2. **`StreamingBoundaries.tla`（流式边界规约）**：细化主模型中一个抽象“语音块”的内部结构。描述单个输入单元如何产生多个条件片段、自然 `Listen` 如何封闭当前说话轮次并排入有序 `turn_end` 冲刷标记，以及 Token2Wav 的滑动窗口与尾部覆盖守恒。
3. **`KvInterleave.tla`（KV 交错恢复规约）**：描述输入与推测输出交错写入同一 LLM KV 上下文时的回滚策略。将输入/输出历史保留在持久记录表中，打断时仅删除未确认输出并保留全部用户输入，排空旧 KV 写入任务后再重算上下文。

关于这三份规约与上游 `llama.cpp-omni` 的精确对接细节，见 [三方协议对齐](protocol-alignment.md)。
