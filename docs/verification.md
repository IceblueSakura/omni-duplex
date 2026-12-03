# 构建与验证记录

本文汇总 `omni-duplex` 在 **macOS（Apple Silicon，主开发平台）** 与 **Linux（x86_64，初始基线平台）** 的构建、测试、TLA+ 轨迹重放、模型检查与 CMake 安装消费验证结果及可复现命令。

> **结论边界**：以下验证覆盖 C++20 控制内核与测试替身 `ManualBackend` 的有限路径、接口边界与并发消毒检查；真实推理后端、Metal/CoreML 完成栅栏与 CoreAudio 实时回调在接入后另行验证。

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

# 4. 全部 17 项 TLA+ 模型检查与故障注入自检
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
