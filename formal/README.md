# Omni 全双工运行时：TLA+ 形式化规约

本目录包含全双工多模态控制协议的三份可执行 TLA+ 规约、配置矩阵、严格轨迹校验脚本以及静态模型检查基线证据。关于这些规约如何映射到 C++20 内核与 `llama.cpp-omni`，请参考 [架构总览](../docs/architecture.md) 与 [三方协议对齐](../docs/protocol-alignment.md)。

---

## 1. 三份规约的分工

| 规约文件 | 解决的核心问题 | 主要验证目标 |
|---|---|---|
| [specs/OmniDuplexRuntime.tla](specs/OmniDuplexRuntime.tla) | 单会话流水线、输入接纳、输出取消、设备任务、音频播放提交、挂起与关闭 | 单 LLM 拥有者；有界队列与任务；打断后旧输出不可交付；任务引用未归零不得回收槽位；有序且至多一次播放提交；安全排空与隔离 |
| [specs/KvInterleave.tla](specs/KvInterleave.tla) | 用户输入与模型推测输出交错写入同一上下文时，如何回滚和裁剪 KV | 已接纳输入永不丢失；系统前缀保留；旧 KV 版本任务不可提交；恢复前先排空旧写入任务再重放 |
| [specs/StreamingBoundaries.tla](specs/StreamingBoundaries.tla) | 输入单元、条件片段、语音轮次与 Token2Wav 滑动窗口的四层边界 | 普通片段结束不清空跨块缓存；自然 `Listen` 收尾后有序冲刷尾音；滑动窗口无遗漏和重复；输出取消代次 `epoch` 与正常轮次结束分离 |

---

## 2. 关键协议语义

- **取消输出与保留输入分离**：用户打断只递增输出代次 `epoch`、使旧语音输出失效，已接纳的音/视频输入仍留在输入记录表中；正在运行的旧任务仍可安全结束以归还资源，但不能发布旧输出。
- **自然 `Listen` 不等于用户打断**：模型自然切换到 `Listening` 只请求结束当前说话轮次——先封闭新条件片段接纳，再等条件队列有空位时排入有序 `turn_end` 冲刷标记；不递增 `epoch`，也不丢弃已经合法生成的音频，同时继续接纳麦克风和摄像头输入。
- **GPU 完成与 CPU 句柄寿命分离**：在途任务表 `jobs` 与槽位状态 `slotState` 相互独立。槽位进入 `Retiring` 时，只有引用该槽位的任务集合 `Refs(slot)` 为空才允许回收；若硬件结束无法确认，系统迁移至 `Quarantined` 保留租约和引用，绝不以“超时”为由提前释放设备内存。
- **KV 采用保守账本与重放策略**：打断时只从持久记录表移除未确认输出、保留已确认输出与全部输入（如 `输入 A → 未确认输出 X → 输入 B` 保留为 `输入 A → 输入 B`），递增 `kv_revision` 并等待旧写入任务结束后原子重算上下文。
- **两阶段音频播放提交**：`BeginRender` 从队列取出音频块，`CommitRender` 是软件播放接受点；两步之间发生打断时，提交点会复查 `epoch` 并丢弃旧音频。

---

## 3. 快速运行模型检查与轨迹校验

需要 Python 3.9+ 与 Java 21（在项目根目录使用 `direnv allow` 后，Nix 环境已自动提供 `python3`、`java` 与 `TLA2TOOLS_JAR`）。

如未启用 Nix 环境，可先在当前目录拉取固定版本的 TLC 工具包（`v1.7.4`，自动校验 SHA-256）：

```bash
python3 scripts/download_tlc.py
```

运行全部 8 组正常模型检查与 10 项故障注入自检：

```bash
python3 scripts/check_models.py --mutations --output ../verification/cpp-current/formal-models
```

若使用本地已有 JAR，可通过 `--jar /path/to/tla2tools.jar` 或环境变量 `TLA2TOOLS_JAR` 指定。单独运行主模型检查：

```bash
java -Xmx768m -XX:+UseParallelGC -cp "$TLA2TOOLS_JAR" tlc2.TLC \
  -workers 1 -config specs/OmniDuplexRuntime.cfg specs/OmniDuplexRuntime.tla
```

---

## 4. 配置矩阵与严格轨迹校验

| 配置文件 | 覆盖场景 |
|---|---|
| `specs/OmniDuplexRuntime.cfg` | 2 个输入、四阶段流水线、1 次打断及全部安全/活性性质 |
| `specs/OmniDuplexRuntime_suspend.cfg` | 在流水线不同阶段请求挂起，排空后恢复 |
| `specs/OmniDuplexRuntime_fault.cfg` | 故障上报关闭、超时隔离与已接纳输入的终态收敛 |
| `specs/OmniDuplexRuntime_safety.cfg` | 双槽位、双在途任务并发与打断/挂起组合安全性检查 |
| `specs/KvInterleave.cfg` | 最小输入/输出交错、打断恢复与 KV 裁剪 |
| `specs/KvInterleave_extended.cfg` | 更多事件与打断、KV 裁剪与在途写入任务并发交错 |
| `specs/StreamingBoundaries.cfg` | 多轮次、单单元多条件片段、滑动窗口与取消后延迟丢弃 |
| `specs/StreamingBoundaries.MultiUnit.cfg` | 同一说话轮次内跨越多个输入单元的 token 守恒 |

轨迹校验工具 [specs/OmniTraceCheck.tla](specs/OmniTraceCheck.tla) 与 [scripts/check_trace.py](scripts/check_trace.py) 要求每行 NDJSON 包含完整 `Snapshot`（`state` 与 `event`）。只有整条日志从 `Init` 出发、每步均匹配合法 `Next` 且满足 `Safety` 才返回通过；格式说明与合成正反例见 [trace 格式说明](docs/trace-format.md)，全部基线数据见 [形式化验证记录](docs/verification.md)。
