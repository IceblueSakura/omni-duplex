# 严格轨迹重放格式（NDJSON）

[check_trace.py](../scripts/check_trace.py) 读取每行一个 JSON 对象的 NDJSON 轨迹文件，将其转换为临时 `TraceData.tla` 模块，并调用 [OmniTraceCheck.tla](../specs/OmniTraceCheck.tla) 通过 TLC 检验：是否存在一条合法模型路径，从 `Init` 起逐条严格匹配整段记录且全程满足 `Safety`。

仅依赖 Python 3 标准库、Java 21 与 `tla2tools.jar`（可通过 `--jar`、环境变量 `TLA2TOOLS_JAR` 或默认路径 `.tools/tla2tools.jar` 提供）：

```bash
python3 formal/scripts/check_trace.py formal/tests/traces/valid_close.ndjson \
  --config formal/specs/OmniDuplexRuntime.cfg
```

---

## 1. Snapshot JSON 编码规范

每行必须是一个完整快照，顶层仅包含 `state`（对应主规约的 `s`）和 `event`（对应 `evt`：`kind` / `id` / `detail`），不得缺字段或拼接不同时刻的字段：

| TLA+ 类型 | JSON 表达方式 | 校验约束 |
|---|---|---|
| 整数、布尔、字符串 | 对应 JSON 基本类型 | 不接受浮点数与 `null` |
| 有序序列 `<<1, 2>>` | `[1, 2]` | 普通数组仅表示序列 |
| 集合 `{1, 2}` / `{}` | `{"$set": [1, 2]}` / `{"$set": []}` | 必须显式包装 `$set`，不允许重复元素 |
| 1 基整数域映射 | `{"$function": [[1, "Absent"], [2, "Queued"]]}` | 必须显式包装 `$function`，域大小严格等于 `1..NumInputs` 或 `1..NumSlots` |
| 记录（record） | `{"kind": "Init", "id": 0, "detail": ""}` | 不允许重复字段或缺省字段 |

---

## 2. 严格验收标准

`TraceInit` 要求主规约 `Init` 与第 1 行快照精确相等；`TraceNext` 要求主规约 `Next`、行号递增与下一行快照精确相等。校验器在每步都会先验证 `Safety`，再检查人为构造的 `TraceNotComplete == pos < Len(Trace)`。

- **通过（退出码 `0`）**：TLC 明确报告 `TraceNotComplete` 在**日志最后一行**被触发（`1..日志长度` 完整匹配），全程未违反 `Safety`，且以预期的不变量违例退出码 `12` 正常结束（wrapper 通过解析 TLC `-tool` 结构化消息编号确认，不靠模糊文本匹配）。
- **拒绝（退出码 `1`）**：格式错误、空日志、缺字段、初始状态不一致、动作标签或中间状态不匹配、只匹配了前缀。
- **运行失败（退出码 `2`）**：Java/TLC 工具报错或执行超时（默认 60 秒）。

---

## 3. 内置合成正反例（`formal/tests/traces/`）

[formal/tests/traces/](../tests/traces/) 下存放 8 条用于检验校验脚本自身的合成轨迹：

| 用例 | 类型 | 验证点 |
|---|---|---|
| `valid_close.ndjson` | 合法 | `Init → InitSystem → RequestClose → CompleteClose` 完整关闭路径 |
| `valid_pipeline.ndjson` | 合法 | 完整四阶段流水线、非空 `jobs`、槽位租约、音频发布、回收与接受播放 |
| `valid_cancel_during_render.ndjson` | 合法 | `BeginRender` 之后插入 `UserInterrupt`，验证随后 `CommitRender` 执行 `Drop` |
| `invalid_initial.ndjson` | 非法 | 初始 `epoch` 与 `Init` 不一致 |
| `invalid_action.ndjson` | 非法 | `InitSystem` 后的动作标签被篡改 |
| `invalid_transition.ndjson` | 非法 | `RequestClose` 未按规约递增 `epoch` |
| `invalid_format.ndjson` | 非法 | 把 `jobs` 集合错写为普通 JSON 数组 |
| `invalid_accept_after_cancel.ndjson` | 非法 | 输出被打断后仍试图执行 `Accept` |
