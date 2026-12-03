# 形式化规约验证记录

本页记录三份 TLA+ 规约的模型检查、故障注入自检以及合成轨迹校验基线。关于 C++20 真实执行轨迹重放与构建测试结果，请见 [构建与验证记录](../../docs/verification.md)。

- **工具链**：TLA+ Tools `v1.7.4`、TLC CLI `2.19`（`rev: 5a47802`）、OpenJDK `21`（单 worker、768 MB Java heap，`tla2tools.jar` SHA-256：`936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`）。
- **验证方式**：所有正常模型均开启死锁检查；故障注入自检仅对临时副本施加单项破坏性改动，必须精确命中预期目标不变量才算通过。

---

## 1. 八组模型全状态检查（8/8 通过）

| 配置名称 | 覆盖范围 | 生成状态数 | 去重状态数（Distinct） | 最大深度 |
|---|---|---:|---:|---:|
| `runtime_normal` | 主运行时：双输入、流水线与打断 + 6 项活性 | 4,080 | 2,144 | 31 |
| `runtime_suspend` | 主运行时：不同阶段挂起、排空与恢复 + 6 项活性 | 365 | 230 | 20 |
| `runtime_fault` | 主运行时：故障关闭、隔离与终态结算 + 6 项活性 | 2,648 | 1,410 | 22 |
| `runtime_safety` | 主运行时：双槽位、双任务并发安全性 | 103,491 | 44,579 | 35 |
| `kv_default` | KV 规约：最小输入/输出交错、恢复与裁剪（11 安全 + 4 活性） | 1,965 | 1,167 | 18 |
| `kv_extended` | KV 规约：多事件与并发交错（11 安全 + 4 活性） | 22,103 | 12,423 | 24 |
| `streaming_default` | 流式边界：双轮次、多片段与打断延迟丢弃（6 安全 + 4 活性） | 17,361 | 7,816 | 38 |
| `streaming_multi_unit` | 流式边界：单轮次多输入单元（6 安全 + 4 活性） | 15,631 | 4,113 | 33 |

以上状态数已在原 Linux 基线与本机 macOS（Apple Silicon + OpenJDK 21.0.13.1）上复跑一致通过。

---

## 2. 九项故障注入自检（9/9 命中目标反例）

| 用例名称 | 注入的错误 | 精确命中的安全检查 |
|---|---|---|
| `mutation_runtime_early_reclaim` | 任务仍持有引用时提前回收槽位 | `LeaseSafety` |
| `mutation_runtime_stale_render` | 播放提交时不复查 `epoch` 与取消状态 | `NoStaleRender` |
| `mutation_runtime_out_of_order` | 允许较后的已就绪音频先于前序发布 | `OrderedExactlyOnceRender` |
| `mutation_kv_input_loss` | 打断时误删已接纳的输入记录 | `AcceptedInputPreserved` |
| `mutation_kv_prefix_loss` | 重放恢复时丢失系统前缀 | `SystemPrefixPreserved` |
| `mutation_kv_stale_commit` | 绕过恢复期写入隔离与版本号检查（同时移除两层防线） | `NoStaleJobCommit` |
| `mutation_streaming_chunk_reset` | 普通 `TakeChunkEnd` 误清空重叠缓冲区 | `StreamConservation` |
| `mutation_streaming_stale_playback` | 播放排队 PCM 时跳过 `epoch` 核对 | `PlaybackSafety` |
| `mutation_streaming_tail_loss` | 最终冲刷窗口遗漏尾部最后一个 token | `CoverageAndFlush` |

每项注入补丁、配置与反例路径日志均保留在 [formal/verification/baseline/](../verification/baseline/)，汇总摘要见 [results.json](../verification/baseline/results.json)。

---

## 3. 八条合成轨迹验收（8/8 正确接受/拒绝）

3 条合法合成轨迹（`valid_close` 4 快照、`valid_pipeline` 17 快照、`valid_cancel_during_render` 18 快照）全部接受，5 条构造错误轨迹（`invalid_initial`、`invalid_action`、`invalid_transition`、`invalid_format`、`invalid_accept_after_cancel`）全部拒绝。原始结果保留在 [formal/verification/trace-baseline/](../verification/trace-baseline/)。

---

## 4. 边界说明

上述验证覆盖有限参数规模下的协议状态空间，不涵盖三份规约合入同一代码库后的组合证明，也不代替真实 C++ 多线程内存模型、GPU/Metal 同步栅栏、张量数值等价性或实时音频延迟测试。
