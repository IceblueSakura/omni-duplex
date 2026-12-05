# 构建与验证记录

本文汇总 `omni-duplex` 在 **macOS（Apple Silicon，主开发平台）** 与 **Linux（x86_64，初始基线平台）** 的构建、测试、TLA+ 轨迹重放、模型检查与 CMake 安装消费验证结果及可复现命令。

> **结论边界**：第 2、3 节是历史控制内核基线；第 5 节是真实推理、流式音频及 CoreAudio 设备路径的验证，不覆盖 CoreML、声学回声消除或自动插话检测。

---

## 1. 复现验证命令

如使用项目自带的 Nix Flake + `direnv` 环境（推荐），进入目录并执行 `direnv allow` 后，所有编译器包装、CMake、Python 3、OpenJDK 21 与固定版本 `tla2tools.jar`（`TLA2TOOLS_JAR`）均自动就绪；无需手动下载依赖。

```bash
# 1. Debug / Release / ASan+UBSan 构建与 CTest
cmake --preset debug   && cmake --build --preset debug --parallel   && ctest --preset debug -V
cmake --preset release && cmake --build --preset release --parallel && ctest --preset release -V

cmake --preset asan && cmake --build --preset asan --parallel
ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --preset asan -V

# 2. ThreadSanitizer 构建与 CTest
cmake -S . -B build/tsan -DCMAKE_BUILD_TYPE=Debug -DOMNI_SANITIZER=thread -DBUILD_TESTING=ON
cmake --build build/tsan --parallel
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build/tsan --output-on-failure -V

# 3. 全部 11 个 C++ 真实场景轨迹 -> TLA+ 严格重放（Debug 与 Release）
python3 scripts/verify_cpp_traces.py --binary build/debug/omni_runtime_demo   --output verification/cpp-current/debug
python3 scripts/verify_cpp_traces.py --binary build/release/omni_runtime_demo --output verification/cpp-current/release

# 4. TLA+ 模型检查与故障注入自检
python3 formal/scripts/check_models.py --mutations --output verification/cpp-current/formal-models
```

---

## 2. 本机 macOS 验证结果（`aarch64-darwin`）

- **环境**：Apple M5（32 GiB 统一内存）、macOS 27.3、Apple Clang `21.0.0`、CMake `4.5.0`、Ninja `1.13.2`、Python `3.14.10`、OpenJDK `21.0.13.1`、TLC `2.19`（`v1.7.4`，JAR SHA-256 `936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`）。

| 验证项 | 实测结果 | 说明 |
|---|---|---|
| `debug` 构建与测试 | 0 告警；2/2 CTest；26/26 内部测试（1,320 检查） | `runtime_protocol` 17/17（1,073 检查）+ `backend_adapter` 9/9（247 检查） |
| `release`（`NDEBUG`）构建与测试 | 0 告警；2/2 CTest；26/26 内部测试（1,320 always-on 检查） | 校验不依赖会在 Release 下消失的 `assert` |
| `asan`（ASan + UBSan） | 0 告警；关闭 LSan 后 2/2 CTest（26/26）通过 | 实测开启 `detect_leaks=1` 报错 `AddressSanitizer: detect_leaks is not supported on this platform.`，泄漏扫描未在 macOS arm64 完成 |
| `tsan`（`OMNI_SANITIZER=thread`） | 0 告警；0 数据竞争；2/2 CTest（26/26）通过 | 补齐了此前未运行的 ThreadSanitizer 验证 |
| Debug C++ → TLA+ 重放 | 11/11 通过（239 transitions，250 snapshots） | 严格校验每步完整快照与终态谓词 |
| Release C++ → TLA+ 重放 | 11/11 通过（239 transitions，250 snapshots） | 与本机 Debug、Linux Debug 的 11 份 `trace.ndjson` **逐字节完全一致** |
| TLA+ 模型与故障注入自检 | 17/17 通过 | 8 组正常模型（状态数与记录完全吻合）+ 9 项定向故障注入均命中目标反例 |
| CMake 安装导出与独立消费方 | 通过（退出码 0） | `cmake --install build/release` + 编译运行 [install-consumer](../verification/install-consumer/CMakeLists.txt) |

---

## 3. 历史 Linux x86_64 基线（摘要）

早期 Linux x86_64基线（Debian、GCC `14.2.0`、CMake `3.31.6`、Python `3.12.16`、OpenJDK `21.0.13.1`）上的初始验证已与当前 macOS arm64 结果对齐，包括：Debug/Release 各 `26/26`（1,320 检查）通过、关闭 LSan 后的 ASan+UBSan `26/26` 通过、Debug/Release 各 `11/11` 轨迹（239 transitions，250 snapshots，与 macOS 产出的 `trace.ndjson` 逐字节一致）通过，以及 [install-consumer](../verification/install-consumer/CMakeLists.txt) CMake 安装导出通过。历史原始转储日志已在工作区收敛时清理，均可通过第 1 节命令在任一环境完整复现。

---

## 4. 11 个 C++ 轨迹场景矩阵

所有场景配置为 2 次输入预算、最大 2 路在途任务、1 个 `audio_q` 容量、1 次打断预算、1 次挂起预算并启用故障路径；`slot_reuse` 使用 1 个槽位，其余使用 2 个槽位。每个场景的 `.cfg` 均由对应 C++ `Config` 直接导出：

| 场景 | 验证重点 | 转移步数 | 快照数 | 终态 | 播放接受 / 丢弃 | 终态剩余任务 |
|---|---|---:|---:|---|---|---:|
| `normal` | 双输入完整流水线 | 29 | 30 | `Closed` | 2 / 0 | 0 |
| `normal_reverse` | 并行任务另一种完成顺序 | 29 | 30 | `Closed` | 2 / 0 | 0 |
| `listen` | 两次 LLM `Listen`，不生成语音 | 15 | 16 | `Closed` | 0 / 0 | 0 |
| `interrupt_tts` | `TTS` 在途时打断并等待迟到完成 | 25 | 26 | `Closed` | 1 / 0 | 0 |
| `interrupt_t2w` | `T2W` 在途时打断，拦截旧结果发布 | 20 | 21 | `Closed` | 0 / 0 | 0 |
| `interrupt_render` | 音频出队后、播放提交前打断 | 25 | 26 | `Closed` | 0 / 1 | 0 |
| `suspend` | 打断与保留输入、排空、挂起、恢复 | 32 | 33 | `Closed` | 2 / 0 | 0 |
| `close_in_flight` | `LLM` 在途时主动关闭，禁止提前释放 | 10 | 11 | `Closed` | 0 / 0 | 0 |
| `fault` | `TTS` 在途时上报故障，排空后进入失败 | 14 | 15 | `Failed` | 0 / 0 | 0 |
| `quarantine` | 排空期未知设备任务触发隔离 | 11 | 12 | `Quarantined` | 0 / 0 | 2 |
| `slot_reuse` | 单槽位安全复用，第二次租约编号为 2 | 29 | 30 | `Closed` | 2 / 0 | 0 |

> 严格式轨迹检查以 `TraceNotComplete` 在到达最后一条快照时恰好触发作为“整条日志存在合法模型路径匹配”的结束标志，因此底层 `tlc.log` 中的 exit 12 属于受约束的正常终点；任何安全属性违例、格式错误、超时或仅匹配前缀均会被 [verify_cpp_traces.py](../scripts/verify_cpp_traces.py) 判为失败。

## 5. MiniCPM-o 4.5 真实音频闭环

按 [README 的真实后端命令](../README.md#真实后端可选) 构建并运行 [verify_native_audio.py](../scripts/verify_native_audio.py)。本机 Apple Silicon 用 `llama.cpp-omni` `7bee433`、MiniCPM-o 4.5 Q4_K_M、GGML Metal（Token2Wav 日志确认 `MTL0`，vocoder 使用 CPU）。验收输入是上游两段音频样例加三段 1 秒静音，打断组和正常组使用相同输入。

| 场景 | 播放接受的输入 ID | WAV 帧数（24 kHz 单声道 PCM16） | 终态 |
|---|---|---:|---|
| 正常 | 2、3、4、5 | 114,240 | `Closed`，无在途任务 |
| T2W 完成通知接收前打断 | 3、4、5；2 完成但未发布 | 82,560 | `Closed`，无在途任务 |
| 音频出队后、提交前打断 | 3、4、5；2 在 `CommitRender` 丢弃 | 82,560 | `Closed`，无在途任务 |
| 损坏 WAV | 无 | 无文件 | `Quarantined`，未伪造 Encode 完成 |
| 流式续接（脚本加 `--play`） | 2、3、4、5；多个非 final 窗口、一次尾部冲刷 | 102,720（全数提交 CoreAudio） | `Closed`，无在途任务 |
| 流式 T2W 打断 | 3、4、5；2 未发布，新代次从音色缓存重启 | 77,760 | `Closed`，无在途任务 |

六条运行轨迹均由 TLC 严格重放。打断用例验证事件交错和 PCM 拦截，不假定打断的物理瞬间 GPU 正在执行 kernel。重新装载音色流状态后，不要求后续 PCM 与未发生打断的会话逐字节相同。损坏输入验证适配器的保守隔离，而非真实 GPU 设备故障。

使用 `--mic 10 --startup-listen 0` 进行声学闭环验证：CoreAudio 打印 `audio_ready` 后，通过扬声器播放同一套两段 WAV 样例。最终版本实测接纳 10 个麦克风输入单元，生成的 62,400 帧与 CoreAudio 接收帧数一致，85 条完整快照通过 TLC 回放。另一次 42 输入单元的文件会话在第 41 单元收到模型 EOS 并冲刷，在第 42 单元进入 Listen；其 536 条完整快照用 `formal/scripts/check_trace.py --java-heap-mib 2048` 通过校验。`ListenWithTail` 和无 PCM 完成的组合由 C++ 定向用例和 Runtime 模型检查覆盖。

## 6. App 接入前的 P0：进程隔离、提前 EOF、打断与重开

按[会话协议的无界面验收命令](session-protocol.md#无界面验收)运行。每组测试在同一个 Swift `SessionSupervisor` 下顺序启动多个子进程，从事件公布的偏移直接读取 WAV 数据；不打开麦克风或扬声器。

| 检查 | 本机结果 |
|---|---|
| 可控后端（17 个会话） | 在 Encode、LLM、TTS、T2W 和播放提交前分别收到 `finish` / `interrupt`。正常结束只冲刷一次，打断后能接纳下一帧。另覆盖加载超时、活动任务不返回、结束超时、直接强关、意外死亡、输入无效、拒绝旧会话命令与重开。强杀不会写出假的完成/关闭快照。 |
| 真实后端：提前结束 | 接纳两个 WAV 输入后才发送 `finish`。只额外发出一个输出尾标记，无第三条媒体输入或额外 LLM 运算；42,240 帧，32 条快照严格重放。 |
| 真实后端：在途打断 | 第三个输入实际发生 `StartT2w → UserInterrupt → CompleteT2w`，该块没有交付；第四个输入在新代次正常发声，提前收尾。67,200 帧，56 条快照严格重放。 |
| 真实后端：放弃旧尾音与故障恢复 | 打断后立即结束未冲刷被取消的轮次。损坏 WAV 使子进程进入 `Quarantined`，保留其 Encode 引用；不完整配置单独报告启动失败。宿主随后用新会话 ID 再次启动并干净结束。 |

默认 CTest 2/2、既有 11 条协议轨迹、既有 6 条真实 CLI 轨迹均通过；受 EOF 动作影响的 4 组 Runtime 模型检查和 4 项已有变异检查通过。本节不验证 Finder 启动、App 沙盒、权限提示或签名分发，也不把卡住的模拟任务当作一次真实 GPU 挂死。

## 7. 端侧 60 秒定速基线与设备对照

同一台 M5 / 32 GiB，原生 Release worker；定速组和内存分配归因组分开运行。下列是一次基线，不是实时保证或修复前后提速比较。

```bash
# 先按 docs/session-protocol.md 构建 worker 和 Swift 宿主；使用新的输出目录。
nix develop --command python3 scripts/measure_paced_audio.py --upstream ../llama.cpp-omni \
  --model "$MODEL" --output build/paced-baseline
```

生产者按单调时钟每秒放入一个已备妥的 WAV 单元，而非等待推理完成才计时；每 12 秒重复“两秒上游语音 + 十秒静音”，共五轮。在两个不同输入的 T2W 阶段发起打断。`metrics.json` 保存队列、时延和每秒 `proc_pid_rusage` 采样；`events.ndjson` 保存宿主接收时间。PCM 就绪取可读取 WAV 范围的 `audio` 事件，不是声学播放时间。

| 指标 | 本次结果 |
|---|---|
| 输入、队列、收尾 | 60/60 提交；41 个音频块、964,800 帧。生产者最晚偏离定时点 2.3 ms。待发送峰值 2 个一秒单元（不含正在处理的单元）；最长等待发送 1.889 s，最后一个 <1 ms，最后投料后 0.772 s 关闭。661 条快照通过 TLC。 |
| 首个回复与逐块延迟 | 首个输入备妥至首 PCM 2.019 s（对应输入 2）；以各有声块自己的输入备妥为起点，到该块 PCM 的中位数 2.046 s，P95 2.810 s。开始 Encode 到该块 PCM 中位数 1.032 s。 |
| 内存 | 物理占用 `ri_phys_footprint`（MiB）：ready 3,606、每秒采样峰值 3,754；10–20 s 和 50–60 s 窗口中位数分别为 3,655 和 3,665。RSS 含模型映射，不能与物理占用相加，也不能凭一分钟曲线排除所有泄漏。 |

**两处修复的单独证据。** 锁定上游 duplex 采样返回的 hidden state 现在在生成的适配层源码中由 RAII 释放，不改上游 checkout。对同一真实 worker 使用 `MallocStackLogging=1` 和 `malloc_history PID -allBySize`，只计 `duplex_do_decode → … → eval_tokens_with_hidden → malloc` 的直接分配：加载后、2/5 个输入后，修复前分别有 0/5/22 个活动块（末次 450,560 字节），修复后三次均为 0；收尾后的 127,680 帧 WAV 逐字节相同。打断的设备调用现早于完整 trace 写入；fixture 在设备调用时记录文件偏移，核对该偏移的**下一条**快照才是 `UserInterrupt`。真实默认输出设备上，首块接受后立即打断：WAV 接受 97,920 帧，实际提交给 AudioQueue 的有效 PCM 为 77,760 帧，正好等于新代次全部输出。宿主收到确认耗时 6.3 ms，不代表扬声器已静音。

**麦克风验收仍受启动环境限制。** 此次默认设备是内置麦克风和扬声器。在远程 SSH 启动环境播放固定语音，Swift 宿主 / 直接 CLI 分别收到 960,960 / 160,960 个采集帧，但两组 `mic_peak` 均为 0，未产出回复。TCC 把请求归于 `com.apple.sshd-keygen-wrapper`，CoreAudio 同时报告麦克风传感器 `Denied`。这不是“环境噪声被模型忽略”，也不能把全 Listen 的轨迹通过当作声学成功。复验时从已获麦克风授权的本地终端启动，至少核对非零输入峰值、模型实际回复和 CoreAudio 提交帧数。

与未修改 `llama.cpp-omni` 的同机资源、首音、积压及打断对照，见[原生 duplex A/B 报告、逐次结果与复现命令](../verification/duplex-ab/README.md)。

---

## 8. M1 内存接口、常驻沙盒 Helper 与 Apple Silicon 优化复验

在脱离 `omni.cpp` 旧队列并引入 [omni/duplex.h](../include/omni/duplex.h)、常驻 Helper 与 Apple Silicon 性能优化后（基线自 commit `f0f86d5` 起），新增独立验证入口：

- **Swift 宿主单元测试（无模型依赖）**：运行 `swift test --package-path macos/SessionHost --scratch-path build/session-host`，通过 mock 二进制帧 Helper 覆盖完整会话闭环、客户端前置守卫、`suspend/resume` 晚到音频丢弃、`prefetch + input_idle` 挂起看门狗、错代次强杀以及超时后 reap-before-restart。
- **常驻 Helper 与二进制 PCM 协议回归**：运行 [verify_duplex_helper.py](../scripts/verify_duplex_helper.py)，验证同一常驻 `omni-duplex-helper` 连续两轮内存 PCM 会话决策与帧数一致、第二轮免权重重载且约 `~4–5 ms` 就绪、零录制文件及挂起进程超时回收（详细命令见 [helper-protocol.md](helper-protocol.md#开发构建与复验)）。
- **C ABI 与长会话稳态**：[duplex_c_api.c](../tests/duplex_c_api.c)（`omni_c_api_probe`）验证纯 C11 调用方的双轮复用、挂起退避与 `abort` 收敛；[model_bundle.cpp](../tests/model_bundle.cpp)（`omni_bundle_probe`）验证同 Bundle 多轮 KV 重置与自定义 system prompt 隔离。
