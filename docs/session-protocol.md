# macOS 宿主与推理进程（P0）

> [!NOTE]
> 本文记录**现行已验证的 P0 CLI/NDJSON 进程协议**（`omni_audio_run --session`，预声明文件或内置 `--mic` 采样，调试落盘）。面向 App 集成与脱离传统 `llama.cpp` 的目标**纯内存 `ModelBundle / DuplexSession` 契约**（App 拥有硬件音视频 I/O、默认零落盘、权重常驻与 `Suspend / Resume`），见 [需求与会话契约](requirements-and-duplex-session.md)。
> 常驻进程与内存 PCM 的实现和最新验收范围见 [Helper 协议](helper-protocol.md)。

每个会话一个 `omni_audio_run` 子进程。宿主生成 UUID；直到旧进程退出并处理完事件管道，才允许开启下一轮。这样设备任务无法确认完成时，仍然可以隔离资源并退出原进程，而不退出 App。`RuntimeId` 是进程内标识，**不能**用来区分进程重启后的会话。

## 直接用于 App 的接口

本地 Swift Package [`OmniSessionHost`](../macos/SessionHost/) 不链接模型库。App 持有一个 `@MainActor SessionSupervisor`，用绝对 URL 和参数数组启动 worker（不经过 shell），通过回调接收事件。例如：

```swift
import Foundation
import OmniSessionHost

@MainActor func begin(_ host: SessionSupervisor, worker: URL, model: URL,
                      reference: URL, newDirectory: URL, log: FileHandle) throws -> String {
    try host.start(executable: worker, arguments: ["--model", model.path,
        "--reference", reference.path, "--mic", "15", "--debug-record-dir", newDirectory.path], log: log)
}
// host = SessionSupervisor { event in ... }；窗口保留 host。
// try host.send(.interrupt, session: id)  // 当前会话继续
// try host.send(.finish, session: id)     // 不再接纳输入，保留尾音
// try host.send(.abort, session: id)      // 放弃会话，不等待推理或尾音
```

`start` 在创建子进程后返回，不等待模型加载；成功启动后以 `ready` 表示推理及所选设备已就绪。启动可执行文件本身失败时 `start` 抛错；缺模型或设备初始化失败则由已启动的 worker 上报。`log` 用来接收上游诊断，建议传日志文件，不要传无人消费的管道。事件回调应快速返回；音频实际播放可以交给 worker 的 CoreAudio，不必让 UI 从文件实时推流。

## 进程协议 v1

`omni_audio_run --session ID ...` 的 **stdin 为命令、stdout 仅为 NDJSON 事件、stderr 为诊断**。每条消息以 LF 结束，按字节分帧再解码 UTF-8；读取边界不是消息边界。命令最多 4 KiB，宿主允许事件最长 64 KiB。每条 worker 事件都含 `v:1`、`session` 和 `event`，同一进程只有一个事件写入者。

| 操作 | 语义与可观察结果 |
|---|---|
| 启动进程 | 传 `--input FILE`（可重复）或 `--mic N`，以及一个不存在的 `--debug-record-dir DIR`（兼容别名：`--output DIR`）。P0 仍需显式录制目录交付 WAV；独立 CLI 默认不录制。麦克风模式自动采集；文件模式发 `awaiting_input` 后才接受对应的 `next`，便于离线/安静验证。要跨输入续接请用 `--stream`（麦克风默认开启）。 |
| `{"op":"next","session":"ID"}` | 允许处理下一条预声明的文件输入。`stage` 包含 `id/epoch/stage`；`decision` 包含 `id/epoch/decision/text`，旧代次 LLM 完成只归还资源，不再通知 UI 文本。 |
| `{"op":"interrupt","session":"ID"}` | `interrupted.epoch` 为新的代次。此前已接纳的输入仍结算；旧输出不能再通过软件提交点，播放环中待取的旧样本作废，之后可继续输入。回调已取走的块和 OS/硬件缓冲可能仍在播放；此事件不是物理静音确认。 |
| `{"op":"suspend","session":"ID"}` | 仅文件输入。`suspending` 撤销未使用的输入许可、作废旧代次输出；`suspended` 表示已排空设备任务与待提交播放，但保留 LLM KV 与已接纳的编码结果。 |
| `{"op":"resume","session":"ID"}` | 等到 `suspended` 后调用。`resumed` 确认同一会话与代次重新进入 Active；未接纳的文件单元需要等待新的 `awaiting_input`。暂停期间活动看门狗停计时，`finish` / `abort` 仍可用。 |
| `force_listen_on` / `force_listen_off` | Active 中使用。首次开启先按 `interrupt` 递增 `epoch`，然后每个新启动的 LLM 单元都走 Listen；关闭只释放限制，不强迫模型开口，也不再递增代次。`force_listen` 返回 `enabled` 和 `epoch`。 |
| `{"op":"update_runtime_params","session":"ID","listen_prob_scale":1.0}` | Active 中更新 P0 支持的数值范围 `[0, 8]`，默认 `1.0`，越大越倾向 Listen。`runtime_params` 回报实际下发的数值；从下一次启动 LLM 时生效，不重置 KV、不递增代次，也不改正在执行的任务。 |
| `{"op":"finish","session":"ID"}` | `finishing` 后停止接纳新输入，结算已接纳工作，播放已承诺的音频。当前代次仍有未封口的语音时，产生一次 `tail`，经正常 TTS、T2W 和播放提交点冲刷。已结束或已被打断的轮次不补尾音。 |
| 强制放弃 | 是**宿主操作**，不是排队等 worker 响应的命令。宿主对自己持有的子进程发送 `SIGKILL`。stdin 意外 EOF 也不是优雅结束。 |

**文件视觉输入**：例如 `--input part1.wav --input part2.wav --image frame.png --input silence.wav`。第 2 个 `next` 提交 `part2.wav` 和 `frame.png` 为同一输入 `id=2`；第 1、3 单元没有新图，不重新投影或重复喂上一张图，也不清除已有 LLM 上下文。一个单元最多一张全图（不做高清切片）。图像路径随启动参数预声明，不通过 NDJSON 发送图像字节；已有 `awaiting_input` / `next` / `decision` / `audio` 事件不变。只有声明过图像的会话才加载 `vision/MiniCPM-o-4_5-vision-F16.gguf`。文件不可读、图像损坏或视觉模型初始化失败都会报错，不静默降级成纯音频。当前不支持与 `--mic` 或 `--overlap-encode` 组合。

`render_pending` 是提交前的状态，**不是可播放音频**。只有 `audio` 表示通过软件提交点的音频：对应 `reply.wav` 已写入并刷新，包含 `epoch`、输出 `id`、零基 `offset_frames`、`frames`、`final`。格式为单声道 24 kHz PCM16LE，数据起点为字节 44；该范围在事件到达时即可读取。WAV 是**接受记录**，不是用户已听到的确认。若进程异常退出，不能把未通知的文件尾部当成已交付输出。`runtime.ndjson` 仍是独立的完整协议轨迹，不是 UI 事件流。

有限文件/麦克风预算正常耗尽时，最后一个已知输入直接完成尾部冲刷；提前 EOF 且仍有开放轮次时，`SealSpeech` 使用尚未入账的 `admitted+1` **仅作为尾部输出编号**。它不增加已接纳或已提交的媒体数，不运行 Encode/LLM，不修改 LLM KV；`input[id]` 仍为 `Absent`。同一编号不能再接纳为输入。旧格式的完整快照仍可重放。

实验开关 `--overlap-encode` 下，`awaiting_input` 可以带 `prefetch:true`：允许发送一次 `next`，但上一单元仍在工作，不应取消运算看门狗。若处理完上一单元仍未收到该授权，worker 发 `input_idle`（同一个 `id`，不是第二次授权），此时才暂停运算计时。`next` 不是接纳确认；若 `finish` 到达时尚未接纳，worker 可以不运行该输入。已经发出 `stage:Encode` 的预取输入仍须结算。

`--rolling-ledger` 允许在 P0 的显式 WAV 录制下测试生产账本，不生成 `runtime.ndjson` / `runtime.cfg`。监测滑窗已启用的运行，可从 `decision.kv` 读取真实 KV 水位、系统保留长度与丢弃轮/单元数。`closed` 包含 `admitted`、`committed` 和交付的 `frames`；强制终止不伪造这些结算记录。

### 结束与重启

宿主以 `outcome` 判定会话结束，不用某一行日志、`closed` 消息或 EOF 单独判定成功。`result=closed` 需要协议 `closed` **和**进程退出码 0；worker 的结构化 `error`、非零/信号退出或丢失终态记录都不能变成成功。如果 worker 记录 `Quarantined`，会附错误原因并保留未知任务记录直至进程退出。失去响应或直接被杀的 worker 不承诺产生隔离记录。

默认加载期限 60 秒、一次活动步骤 30 秒、收到宿主 `finish` 起 15 秒；可按会话调整。文件会话空闲等待 `next` 时不计入运算超时。`finish` 的绝对期限不被进度事件续期。超时或 `abort` 的 `outcome.result=forced`，不会合成 `Complete*` 或 `Closed`。若发出强杀后 1 秒仍未确认退出，先发唯一 `unresponsive` 结果，仍拒绝启动另一进程；之后的 `reaped` 才表示已回收。旧会话 ID 的命令和过期计时器不能操作新会话。

## 无界面验收

从仓库根目录、已配置原生后端的 macOS 开发环境运行。输出目录必须是新路径；脚本不采集麦克风。

```bash
swift build --package-path macos/SessionHost --scratch-path build/session-host
cmake -S . -B build/native -DBUILD_TESTING=ON \
  -DOMNI_LLAMA_CPP_OMNI_SOURCE="$PWD/../llama.cpp-omni" -DENABLE_COREML=OFF
cmake --build build/native --target omni_audio_run omni_session_fixture --parallel

# 同一实际 Swift 宿主/worker 控制循环，替换耗时推理和音频设备，不需要权重。
python3 scripts/verify_session_host.py --fixture --worker build/native/omni_session_fixture \
  --output build/p0-fixture

# 真实 MiniCPM-o；与上面的 fixture 一样不需要打开扬声器或麦克风。
python3 scripts/verify_session_host.py --worker build/native/omni_audio_run \
  --upstream ../llama.cpp-omni --model "$MODEL" --output build/p0-real
```

参考客户端 `build/session-host/debug/omni-session-host --help` 支持持续运行，用 stdin 的 `start/next/interrupt/suspend/resume/finish/abort` 驱动多轮会话。`start` 的 `args` 不包含 `--session`（由宿主生成）。保持 stdin 打开直到 `outcome`，再退出或开始下一轮。
