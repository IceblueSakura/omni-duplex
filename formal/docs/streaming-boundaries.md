# 流式边界规约说明

[StreamingBoundaries.tla](../specs/StreamingBoundaries.tla) 展开了主运行时中单个抽象“语音块”背后的四层流式边界，重点检查**多片段缓冲守恒、自然 `Listen` 有序收尾**以及 **Token2Wav 滑动窗口与尾部冲刷**。

---

## 1. 四层边界与关键状态流转

1. **输入单元与条件片段**：单个说话轮次（`turn`）可包含多个产生语音的输入单元（`unit`），每个单元通过 `SubmitCondition` 陆续提交多个条件片段（`condition`）进入有界条件队列 `conditionQ`。
2. **自然 `Listen` 收尾（非打断）**：`NaturalListen` 在当前输入单元完成后将交互状态切为 `Listening`、封闭本轮次后续条件片段生成，但**不递增 `epoch`**，也**不丢弃队列中的既有音频**；随后由 `CloseTurn` 在 `conditionQ` 有空位时压入 `turn_end` 标记请求有序收尾。
3. **跨片段状态保留**：TTS 合成产生 `data` 与 `chunk_end` 写入 `acousticQ`；Token2Wav 消费 `TakeChunkEnd` 时**不得清空**重叠区与尾部缓冲区（`buffer`），只有收到 `TakeTurnEnd`（设置 `eosSeen`）才允许冲刷剩余尾音。
4. **滑动窗口与最终冲刷**：缓冲区达到 `Chunk + Lookahead` 时由 `EmitWindow` 切出 `Chunk` 个有效 token 构成常规 PCM 块，保留 `Lookahead` 个重叠 token；收到 `eosSeen` 后由 `FlushTail` 将剩余全部 token 打包为唯一带有 `final = TRUE` 标记的尾窗口。
5. **打断延迟丢弃**：发生 `Interrupt` 时递增 `epoch`，立即清空尚在合成流水线中的逻辑队列；故意保留已经在 `pcmQ` 中的旧块，由消费端 `PlayCurrent` / `DropStale` 核对 `epoch` 并丢弃，验证仅靠清理生产队列并不足以防止旧音频播放。

---

## 2. 检查的安全与活性性质

| 性质名称 | 检查内容 |
|---|---|
| `BoundedQueues` | `conditionQ`、`acousticQ`、`pcmQ` 与内部 `buffer` 均严格服从容量上限 |
| `BoundaryIdentity` | 队列内项目归属当前 `turn` 与当前 `epoch`；`unit/part` 严格有序；`turn_end` 只位于队尾；`Listening` 时无开放中的输入单元 |
| `StreamConservation` | 已成窗输出的 token + 内部重叠缓冲 + 尚在 `acousticQ` 中的 token，拼接后严格等于当前已合成的总 token 序列 |
| `CoverageAndFlush` | 全部输出窗口连续覆盖且无重复；自然结束的轮次必有且仅有一个 `final` 尾窗口完整覆盖剩余尾部 |
| `PlaybackSafety` | PCM 按窗口序号依次交付，且每个交付块生成时的 `epoch` 必须等于交付当刻的 `epoch` |
| 4 项活性性质 | 每个轮次最终完成或取消；自然 `Listen` 最终触发当前轮次关闭；已完成音频最终交付或取消；有限工作负载最终全部排空 |

---

## 3. 配置与规模说明

| 配置文件 | 覆盖重点 | 核心参数 |
|---|---|---|
| [StreamingBoundaries.cfg](../specs/StreamingBoundaries.cfg) | 双轮次切换、单单元多条件片段、取消后旧 PCM 拦截 | 2 turns，每 turn 1 unit，每 unit 最多 2 condition 片段 |
| [StreamingBoundaries.MultiUnit.cfg](../specs/StreamingBoundaries.MultiUnit.cfg) | 同轮次多输入单元、跨边界 token 守恒 | 1 turn，最多 2 units，每 unit 最多 2 condition 片段 |

两组配置均采用 `Chunk = 2, Lookahead = 1` 验证窗口重叠与尾部冲刷的逻辑正确性；`llama.cpp-omni` 中的 `25 + 3` 是真实声学采样参数实例，二者覆盖规则一致。使用 TLC `2.19` 穷举两组配置的全可达状态（分别生成 17,361 和 15,631 个状态，distinct 状态为 7,816 和 4,113）均无违例，且三项破坏性故障注入（`TakeChunkEnd` 误清 buffer、`PlayCurrent` 移除 epoch 守卫、`FlushTail` 遗漏末位 token）均如期找到反例。
