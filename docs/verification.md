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

## 3. 历史 Linux x86_64 基线与保留证据

原 Linux x86_64 环境（Debian、GCC `14.2.0`、CMake `3.31.6`、Python `3.12.16`、OpenJDK `21.0.13.1`，见 [environment.json](../verification/environment.json)）的完整原始证据保留在 [verification/](../verification/) 目录：

| 验证项 | Linux 结果 | 原始证据 |
|---|---|---|
| Debug 协议与适配器测试 | 26/26（1,320 检查） | [build-debug.log](../verification/build-debug.log) |
| Release 协议与适配器测试 | 26/26（1,320 检查） | [build-release.log](../verification/build-release.log) |
| ASan + UBSan（初始含 LSan 失败与关闭后复测） | `detect_leaks=1` 受环境 ptrace 限制失败；关闭 LSan 后 26/26 通过 | [build-asan.log](../verification/build-asan.log)、[build-asan-no-lsan.log](../verification/build-asan-no-lsan.log) |
| Debug / Release C++ → TLA+ 重放 | 各 11/11 通过（239 transitions，250 snapshots） | [cpp-debug/results.json](../verification/cpp-debug/results.json)、[cpp-release/results.json](../verification/cpp-release/results.json) |
| CMake 安装与消费方验证 | 通过 | [install-consumer.log](../verification/install-consumer.log) |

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
