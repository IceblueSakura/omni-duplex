# 后端接入契约

本文定义真实推理后端（`BackendPort` 实现）接入 `omni::Runtime` 时必须遵守的线程模型、任务身份、提交/完成语义、故障上报顺序与数据生命周期规则。各阶段的张量与边界约束同时受 [三方协议对齐](protocol-alignment.md) 与 [形式化规约](../formal/README.md) 约束。

参考实现见 [`integrations/llama-cpp-omni/`](../integrations/llama-cpp-omni/)：原始 `JobToken` 随一次有界后台调用交回 owner，完成通过 `JobRetired` 结算；调度不委托给上游的 duplex session 或 worker。APM 使用上游同步读回，LLM/TTS 在返回前显式同步，Token2Wav 返回独立 host PCM。若已登记任务的安全完成无法确认，CLI 记录 `ReportFault` / `Quarantine` 后结束独立进程，不调用后端析构。它不是长期运行或设备恢复策略。

当前原生计算目标 `omni_duplex` 与锁定的上游源分开编译。`DuplexLM` 直接交付拥有 token 与 hidden 的 `ConditionChunk`，不经上游语音线程队列；`common_params` 只留在私有上游适配层。`ModelBundle` 持有权重和参考音色特征，同一时刻只允许一个 `DuplexSession` 使用其可变上下文。正常结束并排空后清理 APM/LLM/TTS 与 Token2Wav 会话状态；下一轮从内存参考音色重新播种 APM，再预填充 LLM，不重载权重。P0 的 CLI 宿主仍每轮启动一个进程；这里的进程内复用不等同于 App/Helper 已具备常驻功能。

复用同一计算后端的 [C ABI 与常驻 Helper](helper-protocol.md) 已接入内存 PCM；面向最终 App 的文件授权、沙盒与 Finder 验收独立于 P0 和无界面测试。

---

## 1. 单控制线程所有权

`Runtime` 实例的所有写操作（`apply()`）与状态查询（`snapshot()`、`enabled_events()`、`validate()`）必须由**构造它的同一控制线程**串行调用：

- 后端工作线程、GPU 完成回调、UI 事件和音频设备线程不能直接调用或重入 `Runtime`，只能把完成消息或外部事件投递到控制线程的消息队列（mailbox）。
- `Encode` 在控制内核中是一个聚合阶段：即使底层并行运行 VPM（视觉编码）和 APM（音频编码），也必须等两路编码及其结果搬运**全部完成**后，才上报这唯一一次 `CompleteEncode`。
- `LLM`、`TTS`、`T2W` 各自的可变会话上下文同一时刻最多只允许一个在途任务，不得以“输入编号不同”为由并发访问同一个可变推理上下文。
- turn 级滑窗由控制线程在 `CompleteLlm` / `JobRetired` 后且 `life == Active` 时调用；底层关闭隐式的逐次 decode 裁剪。暂停排空期间不裁剪 KV，恢复后可在下次 LLM 任务派发前补做这项检查。KV 移动只涉及系统前缀后的已登记位置，不清 TTS 缓存。
- 实验开关 `--overlap-encode` 只允许独立的 APM 在上一单元 CPU 声码器计算期间开始，至多提前接纳一个输入。Encode 不切换输出代次；旧代次 Encode 安全返回后，已接纳输入仍按顺序进入当前代次的 LLM。T2W 的 token、完成及 PCM 与预取的 embedding 不共用存储，LLM、TTS、T2W 及播放提交仍按原顺序执行。
- `enabled_events()` 仅用于查询当前协议前置条件允许哪些事件。列表中出现 `Complete*` 只表示“若后端此刻已完成，内核允许接收该完成事件”，真实调度器必须以可信后端通知为依据，而不能凭此列表伪造完成。

---

## 2. 完整任务身份校验（`JobToken`）

后端上报完成时，必须原样回传最初通过 `effects::SubmitJob` 下发的完整 `JobToken`，不能只传回 `input_id` 或 `slot` 编号：

| 身份字段 | 约束含义 |
|---|---|
| `runtime_id` | 进程内单调递增的实例编号（禁止回绕），防止旧会话实例的回调误命中新实例 |
| `job.stage` | `Encode` / `LLM` / `TTS` / `T2W`，同一输入的不同阶段不可混用 |
| `job.id` | 单调分配的输入编号 `input_id` |
| `job.epoch` | 提交时刻捕获的输出取消代次；回调时必须保留原值，禁止改写为当前 `epoch` |
| `job.slot` | 中间资源槽位号；`Encode` 固定为哨兵值 `0`，其余阶段持有非零槽位 |
| `job.lease` | 该槽位本次分配的租约编号，用于拦截槽位复用后的上一个任务回调 |
| `job.gate` | 提交时记录的生命周期门控（应为 `Life::Active`） |

状态机遇到未知、重复、错阶段、旧租约或跨实例的完成事件时，会统一返回 `ApplyStatus::Invalid`，既不修改输入记录表，也不释放其他任务的引用。

> 每次输入的每个阶段目前最多启动一次。后续支持失败重试时，需要显式增加 `attempt` 编号并同步扩展规约，不能用同一个 `JobToken` 覆盖两次物理执行。

---

## 3. 提交、完成与故障的顺序语义

### 3.1 提交成功不等于执行结束

`Runtime::apply(Start*)` 只在状态机内登记在途任务并返回 `effects::SubmitJob`。控制循环必须可靠消费该 `Effect` 并调用 `BackendPort::try_submit(token)`，保证同一物理任务既不静默丢失也不重复提交。

`BackendPort::try_submit()` 返回 `SubmitStatus` 时，适配器必须严格区分三类结果：

| 提交结果 | 适配器责任 |
|---|---|
| `Accepted` | 保留 `token` 与输入/中间数据引用，等待设备安全完成后回报完成事件 |
| 明确未提交且绝无异步资源访问（如 `CapacityExceeded` / `WrongRuntime` / `Invalid`） | 可保留尚未交付的 `SubmitJob` 稍后重试，或走故障关闭流程；**不得静默丢弃** |
| 状态不确定（例如驱动超时、异常导致无法确认 GPU 是否已入队） | 先向内核提交 `ReportFault` 关闭新提交与输出发布；取得明确完成证据后再回报完成，若始终无法确认则迁移至 `Quarantined` |

`Duplicate` 表示原操作可能仍在执行，不能据此伪造“安全取消”的完成事件。

### 3.2 `Complete*` 的安全保证

上报 `CompleteEncode`、`CompleteLlm`、`CompleteTts` 或 `CompleteT2w` 是一个**资源安全断言**，代表：

1. 该任务及其派生异步拷贝已经全部停止读写相关输入缓冲和中间槽位；
2. 若结果依然有效，数据对下游阶段已经内存可见。

仅仅获得结果指针、发出 GPU kernel launch 或刚发出取消请求，均不构成可上报完成的条件。即使输出已因打断（`epoch` 过期）而失效，旧任务在硬件结束后仍必须上报完成事件，以便内核安全撤销其 `jobs` 引用并释放槽位。

流式模式下，`ListenWithTail` 允许自然进入监听时继续冲刷同代次的尾音；这既不是取消信号，也不创建新的输出代次。T2W 安全返回但尚未形成 PCM 时，以 `has_pcm = false` 回报，当前输入的媒体结果结算为 `Buffered`，余下 token 由适配器持有，不借用已归还的槽位。打断后的下一次波形任务从音色提示缓存重启，不冲刷或复用被取消的尾音。

调用 `poll_completion()` 取出 `BackendCompletion` 后，必须保留该事件直至 `Runtime::apply(completion_event(...))` 成功或明确被判为 `Invalid`；若中途发生异常重试，不得因已出队而丢弃完成事件。

### 3.3 先上报故障，再回收完成

普通 `Complete*` 事件不承担错误上报职责。后端发现不可恢复错误时，必须按固定顺序推进：

1. 向内核发送 `ReportFault`，立即关闭新输入接纳与音频发布通道；
2. 等待正在运行的设备访问安全结束，再依次投递对应 `Complete*` 撤销引用；
3. 引用归零后由 `ReclaimSlot` 回收槽位，最终通过 `CompleteClose` 进入 `Failed`。

> 接入真实推理后端时，务必将 `Config::allow_faults` 设为 `true`，不可沿用关闭故障路径的演示默认值。

---

## 4. 数据载荷所有权与生命周期

控制内核仅追踪编号与代次，真实媒体数据和张量由适配层负责生命周期管理。各类数据载荷的所有权边界如下：

| 数据载荷 | 必须绑定的控制信息与所有权要求 |
|---|---|
| 输入单元（音频/视频/文本） | 类型、格式、时间戳与 `input_id`；异步编码期间保持只读有效的拥有权（如深拷贝、引用计数或平台 retain） |
| 编码特征（VPM/APM embedding） | 模态、shape、dtype、所在设备与完成同步事件，显式关联来源 `input_id` |
| LLM hidden block | 有效文本 token ID 与 hidden 行向量严格对齐，附带轮次/条件片身份（不可只传递裸设备指针） |
| 声学 token 块 | `turn_id`、`chunk_seq`、序号、普通片段结束或最终 `turn_end` 冲刷标记，以及上下文续接状态 |
| PCM 音频块 | **独立拥有的样本缓冲**、采样率/格式、序号、`epoch` 与 `final` 标记 |

**特别约束**：主协议在 `PublishAudio` 之后即允许中间槽位进入 `Retiring` 并最终复用。因此从 Token2Wav 产出的 PCM 缓冲必须独立拥有（复制或独立托管），不能继续别名指向即将被复用的中间槽位。若未来在特定硬件上改为零拷贝别名，必须同步扩展槽位引用集合，将渲染持有期计入未归还引用。

---

## 5. 音频提交、隔离终态与测试后端

- **两步音频渲染**：`BeginRender` 仅从队列取出候选音频块，真正的软件接受点是 `CommitRender`。在两步之间发生打断或关闭时，`CommitRender` 会复查 `epoch` 与 `life`，将旧块拦截为 `AudioDropped`。
- **隔离实时音频回调**：禁止把可能分配内存、加锁或写日志的 `Runtime` 直接放进 CoreAudio 等实时音频回调；控制线程与回调通过预分配的单生产者/单消费者 PCM 环交换数据。`CancelEpoch` 让播放回调跳过旧环内容，不由 producer 强占 consumer 正在读的区域。已经送入操作系统或声卡硬件缓冲区的音频无法追溯撤回。
- **隔离终态不授予销毁许可**：`Quarantined` 表示无法确认硬件是否已停止访问资源。适配器必须让被隔离的推理上下文、输入缓冲与槽位底层存储继续存活，直到取得平台层面的安全销毁证据或进程退出。
- **`ManualBackend` 测试契约**：[ManualBackend](../include/omni/manual_backend.hpp) 是单线程确定性测试替身，用于检验上层驱动与内核边界：
  - `notify_cancel()` 只记录观测到的新 `epoch`，**绝不清空** `pending` 或 `ready` 队列；
  - `pending` 与 `ready` 共同占用在途容量；被拒绝的提交不会记入已受理历史，允许条件满足后重试；
  - 已受理的完整 `JobToken` 在适配器整个生命周期内保持去重，已通过 `poll_completion()` 取出的旧 token 再次提交会返回 `Duplicate`。
