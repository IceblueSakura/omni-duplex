# 主运行时协议契约

本文概括 [OmniDuplexRuntime.tla](../specs/OmniDuplexRuntime.tla) 定义的单会话核心控制约束，与 C++20 内核的实现细节见 [架构总览](../../docs/architecture.md) 与 [代码与规约映射](../../docs/spec-mapping.md)。

---

## 1. 生命周期与状态维度

主运行时包含三个彼此正交的状态维度：

- **生命周期（`life`）**：`Uninit → Active ⇄ Draining → Suspended`，关闭经过 `Closing`，终态为 `Closed`、`Failed` 或 `Quarantined`（设备工作无法证明结束时隔离资源）。
- **交互状态（`phase`）**：`Listening` 或 `Speaking`，仅反映最近一次有效模型决策，不代表设备空闲或允许回收内存。
- **输入记录表（`input`）与输出代次（`epoch`）**：已接纳输入沿 `Queued → Encoding → Encoded → LLM → Done`（关闭/故障转 `Aborted`）推进；有 PCM 的输出沿 `Hidden → TTS → Tokens → T2W → Ready → Queued → RenderPending → Rendered` 推进。任务安全完成但尚无 PCM 时结算为 `Buffered`；取消转 `Cancelled`。`ListenWithTail` 切为 `Listening` 并驱动同代次尾音，不修改 `epoch`。

---

## 2. 身份、前置条件与提交点

| 机制 | 核心约束 | 实现要求 |
|---|---|---|
| `input_id` | 按接纳顺序单调递增，不因打断撤销 | VPM/APM 编码与 LLM prefill/decode 严格绑定同一输入编号 |
| `epoch` | 仅在初始化、打断、挂起、关闭或故障时递增 | 提交任务时捕获 `epoch`；完成写入队列与播放提交时复查 |
| `slot_lease` | 槽位每次分配递增，回收时**不清零** | 拦截已复用槽位收到上一个所有者的迟到完成通知 |
| `AdmitInput` | 队列满时拒绝接纳；一旦接受则必须保证其最终结算 | 背压时显式返回受阻，不可静默丢弃已接收输入 |
| `CompleteLlm` | 同一时间最多一个在途 LLM 任务 | 将一次输入单元的 prefill 与有界 decode 视为同一上下文的串行事务 |
| `PublishAudio` | 按逻辑输入顺序将 PCM 移交独立音频队列 | 完成后中间槽位可进入 `Retiring`，因此 PCM 必须具备独立所有权 |
| `CommitRender` | 音频播放的软件提交点，与 `BeginRender` 分离 | 提交前再次核对 `epoch` 与生命周期，拦截出队后被打断的旧块 |
| `ReclaimSlot` | 中间槽位允许复用的唯一提交点 | 必须确认 `Refs(slot)` 为空，禁止仅凭 CPU 对象析构提前回收 |

---

## 3. 调度、挂起与隔离规则

- **聚合编码与阶段串行**：`Encode` 代表单个输入单元完整的 VPM/APM 编码任务；内部可并行，但必须等两路编码与数据搬运全部结束后才回报完成。同一有状态阶段（`LLM`、`TTS`、`T2W`）同时最多运行 1 个逻辑任务，四阶段之间按 round-robin 调度；总在途任务数受 `MaxJobs` 限制。
- **排空与关闭**：`BeginSuspend`、`RequestClose`、`ReportFault` 均会停止新任务提交并使当前输出 `epoch` 失效，同时保留正在运行的硬件任务引用；只有当在途 `jobs`、活跃槽位、`audioQ` 与 `renderPending` 全部清零后，才可进入 `Suspended`、`Closed` 或 `Failed`。
- **隔离终态（`Quarantined`）**：若排空期间无法确认设备任务已停止，系统进入 `Quarantined`，把未结算输入标记为 `Aborted`，并**保留全部在途 `jobs` 与槽位租约**直至进程退出或外部安全重建。

---

## 4. 安全性与活性前提

主规约定义了 14 项安全性检查（类型合法性、输入账本、单上下文拥有者、任务容量、提交门控、租约与引用安全、阶段所有权、音频队列有序性、禁止过期发布、禁止过期播放、`Buffered` 不可发布、有序至多一次播放、停止态排空、终态输入全部结算），以及 6 项活性性质（已接纳输入最终结算、在途输出最终播放或以取消/无 PCM 结算、租约最终归还或隔离、挂起与关闭最终收敛、有限场景最终终止）。

活性结论依赖于“调度器持续推进、正常后端最终回报完成、音频回调与回收持续运行、挂起会话最终允许恢复”等运行环境前提；具体硬件耗时与实时截止期不在逻辑规约范围内。
