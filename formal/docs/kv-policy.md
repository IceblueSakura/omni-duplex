# KV 交错输入与回滚恢复策略

[KvInterleave.tla](../specs/KvInterleave.tla) 定义了一套面向双工交错场景的保守 KV 缓存恢复策略，作为后续接入真实后端时的协议依据（详见 [三方协议对齐](../../docs/protocol-alignment.md#3-kv-缓存交错与回滚策略对齐)）。

---

## 1. 核心思想：持久账本 + 可重建投影

同一份 LLM 上下文中会交替写入“用户输入”与“模型推测输出”。规约将二者拆分为两层：

- **持久有序记录表（`ledger`）**：按到达先后保存所有输入事件与尚未取消的输出事件，使用永不复用的单调事件编号，其中 `acceptedInputs` 独立记录全部已接纳输入。
- **物理 KV 缓存（`kv`）**：只是从系统前缀（`SystemPrefix`）和记录表中“已应用且未被滑窗淘汰”的条目投影出的工作缓存。

---

## 2. 回滚、裁剪与重放（`Replay`）

1. **写入隔离**：同一时刻最多运行一个 KV 写入任务（`job`），提交时捕获当前版本号 `revision`；只有系统处于 `Ready` 且版本号仍然匹配时才允许提交写入。
2. **打断保留输入**：发生 `Interrupt` 时，从 `ledger` 移除所有**未获播放确认**的输出事件，保留系统前缀、已确认输出以及穿插到达的新输入（例如 `输入 A → 未确认输出 X → 输入 B` 变为 `输入 A → 输入 B`），同时递增 `revision` 并切入 `Recovering` 状态关闭新的 KV 写入。
3. **显式滑窗裁剪**：`PruneKv` 将较早的历史事件加入 `forgotten`（仅从物理 KV 移除，不删持久记录表），同样递增 `revision` 并经过相同的写入排空屏障。
4. **原子重放重建**：进入 `Recovering` 后，必须先等待全部旧版本写入任务完成（`~job.active`），再执行 `Replay` 从有效检查点或系统前缀重新计算保留序列（包含输入 B 对前置上下文的新依赖），随后恢复 `Ready`。**不得**把简单裁剪 KV 张量行直接当作 `Replay`。

---

## 3. 安全与活性检查

| 检验性质 | 含义 |
|---|---|
| `AcceptedInputPreserved` | 记录表中的输入序列始终与独立接纳历史完全一致，打断与裁剪永不丢失输入 |
| `SystemPrefixPreserved` | 物理 KV 首项始终是完整的系统前缀（校验身份内容而非仅校验长度） |
| `KvProjectionCorrect` | 在 `Ready` 状态下，物理 KV 与持久记录表的预期投影精确相等 |
| `NoStaleJobCommit` / `NoCommitDuringRecovery` | 旧版本号任务及恢复期内完成的任务均不得写入 KV |
| `KvCapacitySafe` | 物理 KV 长度不超过 `KvCapacity` |
| 4 项活性性质 | 在公平调度前提下，恢复必收敛回 `Ready`，输入必被应用，输出必获确认或取消，场景必正常关闭 |

> 与主运行时组合时，`AcknowledgeOutput` 必须源自连续、已确认的播放前沿，且输出取消代次 `epoch` 与 KV 版本号 `revision` 必须保持分离（[三方协议对齐](../../docs/protocol-alignment.md#4-三规约组合同步要求与核心并发场景)）。
