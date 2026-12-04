# C++20 代码与 TLA+ 规约映射

本文逐项对照 C++20 控制内核与主规约 [OmniDuplexRuntime.tla](../formal/specs/OmniDuplexRuntime.tla) 的状态、参数、动作与安全检查，并说明实现层补充的工程边界。

- 核心头文件与实现：[include/omni/runtime.hpp](../include/omni/runtime.hpp)、[src/runtime.cpp](../src/runtime.cpp)
- 快照与配置序列化：[include/omni/trace.hpp](../include/omni/trace.hpp)、[src/trace.cpp](../src/trace.cpp)
- 严格轨迹验证脚本：[formal/specs/OmniTraceCheck.tla](../formal/specs/OmniTraceCheck.tla)、[formal/scripts/check_trace.py](../formal/scripts/check_trace.py)

---

## 1. 参数映射与数值边界

| C++ `omni::Config` 字段 | TLA+ 常量 | 含义与约束 |
|---|---|---|
| `num_inputs` | `NumInputs` | 当前参考场景允许接纳的输入总预算（必须 ≥ 1；用于有界模型检验，并非产品会话长度限制） |
| `num_slots` | `NumSlots` | 中间资源槽位总数（必须 ≥ 1） |
| `input_capacity` | `InputCapacity` | 尚未结算完成（`Queued` / `Encoding` / `Encoded` / `LLM`）的在途输入上限（必须 ≥ 1） |
| `audio_capacity` | `AudioCapacity` | 有界音频输出队列 `audio_q` 容量（必须 ≥ 1） |
| `max_jobs` | `MaxJobs` | 所有阶段合计的最大在途逻辑任务数（必须 ≥ 1） |
| `interrupt_budget` | `InterruptBudget` | 参考场景允许的用户打断次数预算（允许为 0） |
| `suspend_budget` | `SuspendBudget` | 参考场景允许的挂起次数预算（允许为 0） |
| `allow_faults` | `AllowFaults` | 是否启用 `ReportFault` 与 `Quarantine` 路径 |

**整数范围检查**：C++ 标识符使用 `std::uint64_t`，构造函数在分配任何容器前校验：五个容量/数量参数位于 `1..INT32_MAX`，两个扰动预算位于 `0..INT32_MAX`，且 `3 + interrupt_budget + suspend_budget <= INT32_MAX`，保证与 TLC 32 位有符号整数域一致且永不发生静默回绕。

> `RequestClose`、`ReportFault`、各阶段 `Complete*` 与 `ReclaimSlot` 均不消耗场景预算。即使输入或打断预算已经用尽，系统依然能够干净排空并收敛至终态。

---

## 2. 状态数据结构投影

C++ 的 `Snapshot{state, event}` 直接对应 TLA+ 规约中的 `Snapshot == [state |-> s, event |-> evt]`：

| C++ `State` 字段 | TLA+ `s` 字段 | 存储与 JSON 序列化规则 |
|---|---|---|
| `life` | `life` | `Uninit` / `Active` / `Draining` / `Suspended` / `Closing` / `Closed` / `Failed` / `Quarantined` |
| `phase` | `phase` | `Listening` / `Speaking` |
| `epoch` | `epoch` | 当前输出取消代次 |
| `interrupts`、`suspends` | 同名 | 已触发的场景打断/挂起次数 |
| `admitted`、`committed` | 同名 | 已接纳输入前沿、按序完成 LLM 的输入前沿 |
| `input` | `input` | 0 基 `vector` 存 1 基编号（`input[id - 1]`）；JSON 导出为 `{"$function": [[1, ...], ...]}` |
| `chunk`、`chunk_epoch` | `chunk`、`chunkEpoch` | 1 基 `input_id` 到语音块状态及生成代次的映射（导出为 `$function`） |
| `slot_state`、`slot_owner`、`slot_lease` | `slotState`、`slotOwner`、`slotLease` | 1 基 `slot_id` 到槽位状态、持有输入（0 表示无）与租约编号的映射（导出为 `$function`） |
| `jobs` | `jobs` | 无重复 `Job` 集合（`stage / id / epoch / slot / lease / gate`）；JSON 导出为 `{"$set": [...]}` |
| `audio_q` | `audioQ` | 严格升序的待渲染 `input_id` 序列（普通 JSON 数组） |
| `render_pending` | `renderPending` | 已出队待提交的 `input_id`；0 表示空 |
| `published`、`rendered` | `published`、`rendered` | 保序的 `Publication{id, produced_epoch, accepted_epoch}` 序列（普通 JSON 数组） |
| `dispatch_cursor` | `dispatchCursor` | 轮询调度游标，取值 `1..4` |
| `stop_reason` | `stopReason` | `None` / `Close` / `Fault` |

**为什么 `Publication` 同时记录两个 `epoch`**：同时保存 `produced_epoch` 与 `accepted_epoch`，可以在发生后续打断后，依然从历史序列中回溯验证“当时发布或播放被接受的瞬间，其生成代次与当前有效代次确实相等”。

**实现层补充的 `RuntimeId`**：主规约描述单会话状态，没有进程内多实例编号。C++ 在外层封装 `JobToken{runtime_id, job}` 拦截跨实例迟到回调；序列化为 TLA+ `Snapshot` 时自动擦除 `runtime_id`，仅保留规约中的六个 `Job` 字段。

---

## 3. 事件与 `Effect` 映射

除终态空转（`TerminalStutter`）保持整个 `Snapshot` 原封不动外，所有成功提交（`ApplyStatus::Applied`）都会精确触发对应动作并更新一次 `Snapshot::event`：

| 事件（`omni::events::*`） | 关键前置条件 | 状态变化与产生的 `Effect` |
|---|---|---|
| `InitSystem` | 仅 `Uninit` | 进入 `Active`，`epoch` 置为 1 |
| `AdmitInput` | `Active`、未封口、未超 `num_inputs`、在途输入 `< input_capacity` | 分配下一个 `input_id`，标记为 `Queued` |
| `SealSpeech` | `Active`、`Speaking`、已接纳媒体全部提交且资源空闲；下一编号未使用。驱动还须确认该 epoch 的 TTS 有开放轮次 | 以 `admitted+1` 仅标识收尾输出，申请新租约，转 `Hidden`、相位切 `Listening`。不伪造媒体输入或修改 `committed`；该会话不再接纳新输入 |
| `StartEncode` | 轮询选中 `Encode`、有 `Queued` 输入 | 选最小 `Queued` 输入，登记无槽位 `Encode` 任务 → `SubmitJob` |
| `StartLlm` | 轮询选中 `LLM`、`committed + 1` 为 `Encoded`、有空槽位 | 选最小空闲 `slot`，`slot_lease` 加 1，登记 `LLM` 任务 → `SubmitJob` |
| `StartTts` | 轮询选中 `TTS`、存在当前 `epoch` 的 `Hidden` 块 | 选最小 `id` 复用其持有槽位，登记 `TTS` 任务 → `SubmitJob` |
| `StartT2w` | 轮询选中 `T2W`、存在当前 `epoch` 的 `Tokens` 块 | 选最小 `id` 复用其持有槽位，登记 `T2W` 任务 → `SubmitJob` |
| `CompleteEncode` | 完整 `JobToken` 匹配在途 `Encode` 任务、非 `Quarantined` | 移除任务；`Closing` 下输入转 `Aborted`，否则转 `Encoded` → `JobRetired` |
| `CompleteLlm` | 完整 `JobToken` 匹配在途 `LLM` 任务、合法 `Speak` / `Listen` / `ListenWithTail` 决定 | 移除任务；非 `Closing` 时推进 `committed`；`Active` 同代次的 `Speak` 或 `ListenWithTail` 排入 `Hidden`。`ListenWithTail` 切换为 `Listening`，不取消同代次音频 → `JobRetired` |
| `CompleteTts` | 完整 `JobToken` 匹配在途 `TTS` 任务 | 移除任务；有效则转 `Tokens`，否则输出 `Cancelled`、槽位转 `Retiring` → `JobRetired` |
| `CompleteT2w` | 完整 `JobToken` 匹配在途 `T2W` 任务 | 移除任务；有效且有 PCM 则转 `Ready`；无 PCM 则 `Buffered`，旧代次则 `Cancelled`，后二者的槽位转 `Retiring` → `JobRetired` |
| `PublishAudio{id}` | `Active`、同代次 `Ready`、`audio_q` 有空位、更早的同代次输出均已推进 | 入队 `audio_q` 并追加 `published`，中间槽位转 `Retiring` |
| `ReclaimSlot{slot}` | 槽位为 `Retiring`、没有任何 `jobs` 引用该槽位、非 `Quarantined` | 槽位变 `Free`、`slot_owner` 清 0（**保留 `slot_lease` 不清零**） |
| `BeginRender` | `render_pending == 0`、`audio_q` 非空、非 `Quarantined` | 队首移入 `render_pending`；**此时尚未最终接受播放** |
| `CommitRender` | `render_pending != 0`、非 `Quarantined` | 复查 `Active`、同代次与块状态；有效则入 `rendered`（`AudioAccepted`），否则丢弃（`AudioDropped`） |
| `UserInterrupt` | `Active` 且 `interrupts < interrupt_budget` | `epoch` 加 1、`phase` 切 `Listening`、在途语音块取消、在途槽位转 `Retiring`；保留已接纳输入与 `jobs` 引用 → `CancelEpoch` |
| `BeginSuspend` | `Active` 且 `suspends < suspend_budget` | 进入 `Draining`、`epoch` 加 1、`phase` 切 `Listening`、取消旧输出 → `CancelEpoch` |
| `CompleteSuspend` | `Draining` 且任务/槽位/队列/待提交渲染全部排空 | 进入 `Suspended` |
| `Resume` | `Suspended` | 回到 `Active`（不递增 `epoch`） |
| `RequestClose` | `Active` / `Draining` / `Suspended` | 进入 `Closing`（`Close`）、`epoch` 加 1、取消旧输出、未开始输入转 `Aborted` → `CancelEpoch` |
| `FinishScenario` | `Active`、所有已接纳输入 `Done`，预算耗尽或提前封口尾音已结算，且资源全部排空 | 按正常关闭进入 `Closing` → `CancelEpoch` |
| `ReportFault` | `allow_faults` 开启、处于可停止状态且未报过 `Fault` | 按故障关闭进入 `Closing`（`Fault`）、中止未开始输入与旧输出 → `CancelEpoch` |
| `CompleteClose` | `Closing` 且全部任务/槽位/队列/待提交渲染已排空 | 按 `stop_reason` 进入 `Closed` 或 `Failed` |
| `Quarantine` | `allow_faults` 开启、`Draining` 或 `Closing` 且仍有未结束 `jobs` | 进入 `Quarantined`、未结算输入标为 `Aborted`、保留在途 `jobs` 与槽位租约 |
| `TerminalStutter` | 已处于 `Closed` / `Failed` / `Quarantined` | 返回 `ApplyStatus::Stuttered`，`Snapshot`（含 `event`）完全不变 |

---

## 4. `ApplyStatus` 与 14 项内置安全检查

| 返回值 | 含义 | 状态与轨迹处理 |
|---|---|---|
| `Applied` | 状态已原子更新并生成 `Effect` | 记录新的完整 `Snapshot` |
| `Stuttered` | 合法终态自环，无状态变化 | 通常不重复写入轨迹 |
| `Blocked` | 当前生命周期、容量或前置条件未满足 | 状态不变，不记录伪造动作 |
| `Invalid` | `id`/`slot`/决策或 `JobToken` 身份非法 | 状态不变 |
| `WrongThread` | 调用来自非构造线程 | 未读取可变状态直接拒绝 |
| `InvariantViolation` | 候选状态未通过安全校验（实现缺陷防线） | 拒绝提交，保留原状态 |

每次提交前，`validate_snapshot()` 都会全量校验与主规约完全同名的 14 项安全属性：

1. `TypeOK`（枚举合法性、数组长度与集合无重复）
2. `InputLedgerSafe`（输入编号前沿、完成前沿与在途输入容量）
3. `SingleContextOwner`（每阶段最多一个在途任务、`LLM` 严格处理 `committed + 1`）
4. `JobCapacitySafe`（在途任务总数 ≤ `max_jobs`）
5. `SubmissionGateSafe`（全部在途任务均在 `Active` 门控下登记）
6. `LeaseSafety`（空闲槽位零持有者、在途任务精确匹配 `slot` 与 `slot_lease`、无槽位别名冲突）
7. `StageOwnershipSafe`（`Hidden`/`TTS`/`Tokens`/`T2W`/`Ready` 与槽位状态严格一致、`Encode` 无槽位）
8. `AudioQueueSafe`（`audio_q` 容量、状态合法性与严格升序，队首编号大于 `render_pending`）
9. `NoStalePublication`（已发布记录均满足 `produced_epoch == accepted_epoch`）
10. `NoStaleRender`（已播放记录均满足 `produced_epoch == accepted_epoch`）
11. `OrderedExactlyOnceRender`（播放记录严格递增且仅接受一次）
12. `SuspendedAndStoppedSafe`（`Suspended` / `Closed` / `Failed` 必须已完全排空）
13. `TerminalInputsSettled`（到达终态时所有已接纳输入均为 `Done` 或 `Aborted`）
14. `BufferedIsNotPublishable`（无 PCM 的完成不持有可发布的 epoch，也不产生发布记录）

---

## 5. 验证覆盖边界

`validate_snapshot()` 保障“单步状态不越界”，严格轨迹重放（`OmniTraceCheck.tla`）保障“已记录的真实 C++ 运行路径符合规约状态机可达迁移”。而系统活性（例如异步任务最终会回报完成、用户打断后调度器最终会让队列排空）依赖于外部运行环境持续推进的前提；真实多线程内存可见性、硬件同步栅栏、KV 回滚和跨片段窗口则在接入真实后端时另行验证。
