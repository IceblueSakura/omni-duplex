# Omni Duplex Runtime

**Omni Duplex Runtime** 是全双工多模态语音/视频交互系统的控制协议内核与形式化规约仓库，面向 [`llama.cpp-omni`](https://github.com/tc-mb/llama.cpp-omni)（MiniCPM-o 4.5 等模型）的底层运行调度需求而设计。

项目当前已落地 **C++20 控制状态机（`omni::runtime`）**、**确定性测试后端（`ManualBackend`）**、**三份可执行的 TLA+ 协议规约**和 C++ 轨迹校验。可选的 `omni_audio_run` 已接通 MiniCPM-o 4.5 真实推理：从 WAV 或 macOS 麦克风采集输入，按协议驱动 Encode / LLM / TTS / Token2Wav，将通过播放提交点的 PCM 写入 WAV 或送到 CoreAudio。

---

## 控制结构与核心设计

`omni::Runtime` 由单一控制线程串行拥有。外部事件提交后，内核先检查前置条件，在私有候选副本上执行状态转移并完成 14 项安全检查，再通过一次 `noexcept swap` 原子提交状态，并返回需要外部执行的 `Effect` 列表。状态机内部不直接调用后端、不分配设备显存，也不做文件或音频 I/O。

```mermaid
flowchart LR
    E["外部事件 / 后端完成通知"] --> R["Runtime::apply（单控制线程）"]
    R --> V["前置条件检查 + 14 项安全校验"]
    V -- "通过：noexcept swap" --> S["提交新 Snapshot"]
    V -- "拒绝：状态不变" --> X["Blocked / Invalid / WrongThread"]
    S --> F["输出 Effect 列表"]
    F --> B["BackendPort / 音频播放层"]
    B --> E
    S -. "NDJSON 快照" .-> T["TLA+ 轨迹校验（TLC）"]
```

状态被刻意拆分为三个彼此独立的维度，避免“用户打断”与“设备资源释放”混为一谈：

| 状态维度 | 记录内容 | 关键规则 |
|---|---|---|
| 生命周期（`life`） | 当前会话是否可接纳输入、调度计算或正在收尾 | `Uninit` → `Active` ⇄ `Draining` → `Suspended`；关闭经过 `Closing`，终态为 `Closed` / `Failed` / `Quarantined` |
| 输入记录表（`input`） | 已接纳输入处理到哪一步 | `Queued → Encoding → Encoded → LLM → Done`（关闭或故障可结算为 `Aborted`）；打断不会抹掉已接纳输入 |
| 输出代次与槽位租约（`epoch` / `slot_lease` / `jobs`） | 输出是否有效，以及设备任务是否仍在引用资源 | 打断只递增输出代次 `epoch` 并使旧输出失效；槽位即使标记为 `Retiring`，也必须等 `jobs` 引用归零后才能回收 |

---

## 文档导航

| 文档 | 内容说明 |
|---|---|
| [需求与会话契约](docs/requirements-and-duplex-session.md) | `omni-duplex` × `minicpm-macos` × `minicpm-design` 2026-12-05 收敛基线、三层解耦演进、M1 验收门与 App 反馈闭环 |
| [架构总览](docs/architecture.md) | 为什么需要显式控制内核、四个典型并发竞态问题、七大核心标识分工与单线程原子提交模型 |
| [三方协议对齐](docs/protocol-alignment.md) | C++20 内核、三份 TLA+ 规约与 `llama.cpp-omni`（`7bee433`）在流式边界、打断、资源回收和 KV 重放上的逐项对齐 |
| [后端接入契约](docs/backend-contract.md) | `BackendPort` 实现要求、任务身份校验、提交/完成语义、故障上报顺序、数据所有权与隔离态边界 |
| [代码与规约映射](docs/spec-mapping.md) | C++ 事件、5 类 `Effect`、快照序列化格式与 `OmniDuplexRuntime.tla` 的映射 |
| [macOS 宿主与会话接口](docs/session-protocol.md) | Swift 宿主控制独立推理进程、提前结束的尾音、限时强关、重启和无界面验收 |
| [常驻 Helper 与内存帧协议](docs/helper-protocol.md) | `libomni_duplex` 内存 C API、v1 二进制帧、`ResidentHelperHost` 与沙盒目录 bookmark 授权 |
| [构建与验证记录](docs/verification.md) | macOS（Apple Clang + Metal 宿主机）与历史 Linux 基线上的测试、TLA+ 重放与 M5 验证结果 |
| [Omni 全功能补齐清单](docs/feature-roadmap.md) | 第一阶段（优先）：对照 MiniCPM-o / Omni 全功能的差距分析与分阶段功能完善清单（P0–P2） |
| [性能与内存优化清单](docs/performance-roadmap.md) | 第二阶段（功能补齐后）：Apple M5 实测性能基线、已排除负优化与分优先级性能优化清单（P0–P2） |
| [形式化规约说明](formal/README.md) | 三份 TLA+ 规约（主运行时、KV 交错恢复、流式边界）、故障注入自检与独立运行方式 |

---

## 快速开始

### 方式一：使用 Nix Flake + `direnv`（推荐）

仓库根目录已提供 [flake.nix](flake.nix) 与 [.envrc](.envrc)，在 macOS（保留 Apple Clang 与 Xcode SDK）和 Linux 上自动准备 CMake、Ninja、GNU Make、`clang-tools`、Python 3、OpenJDK 21 及固定版本的 `tla2tools.jar`（通过 `TLA2TOOLS_JAR` 导出）：

```bash
direnv allow
```

授权后进入目录即可直接构建、测试与执行 TLA+ 校验，无需手动下载 Java 或 TLC JAR。

### 方式二：手动配置 CMake

纯 C++ 构建与测试仅需支持 C++20 的编译器和 CMake 3.20+：

```bash
cmake --preset debug
cmake --build --preset debug --parallel
ctest --preset debug --output-on-failure

# 运行单个场景并导出每步完整快照
./build/debug/omni_runtime_demo \
  --scenario interrupt_render \
  --trace build/traces/interrupt_render.ndjson
```

同样提供 `release`、`asan` 与 `tsan` 预设。如需在无 Nix 环境下单独运行 TLA+ 校验，可先下载固定版本的 TLC 工具包：

```bash
python3 formal/scripts/download_tlc.py
```

在 macOS 上可运行脱离模型权重的 Swift 宿主协议单元测试：

```bash
swift test --package-path macos/SessionHost --scratch-path build/session-host
```

### 运行完整验证

```bash
# 1. C++ -> TLA+ 严格轨迹重放（默认运行全部 11 个场景）
python3 scripts/verify_cpp_traces.py \
  --binary build/debug/omni_runtime_demo \
  --output verification/cpp-current/debug

# 2. TLA+ 规约模型检查与故障注入自检
python3 formal/scripts/check_models.py \
  --mutations \
  --output verification/cpp-current/formal-models
```

### 真实后端（可选）

准备 [`llama.cpp-omni` 锁定提交 `7bee433`](formal/docs/upstream-contracts.md) 和完整的 MiniCPM-o 4.5 GGUF 目录（LLM、`audio/`、`tts/`、`token2wav-gguf/`）。以下命令在项目 devShell 中运行；输出路径应不存在。

```bash
UPSTREAM="$PWD/../llama.cpp-omni"
MODEL="$PWD/../models/MiniCPM-o-4_5-gguf/MiniCPM-o-4_5-Q4_K_M.gguf"
cmake --preset native
cmake --build --preset native --parallel
ctest --preset native --output-on-failure

# 覆盖打断、损坏输入和跨输入流式合成；全部回放到 TLC。
# 另验证默认不写文件、同一权重包连续创建内存 PCM 会话。
python3 scripts/verify_native_audio.py --upstream "$UPSTREAM" --model "$MODEL" \
  --bundle-probe build/native/omni_bundle_probe --output build/native/audio-smoke

# macOS 实时会话：打印 audio_ready=CoreAudio 后，对麦克风说话。
build/native/omni_audio_run --model "$MODEL" \
  --reference "$UPSTREAM/tools/omni/assets/default_ref_audio/default_ref_audio.wav" \
  --mic 15
```

`--mic N` 采集最多 `N` 个一秒单元，默认前三个单元让模型进入监听；测试短句可加 `--startup-listen 0`。建议用耳机，当前没有回声消除，也不会自动把人声检测当成打断。对启动时打印的 PID 执行 `kill -USR1 <pid>` 可打断尚未送入设备的语音；`Ctrl-C` 停止采集并结束当前已接纳的输入。若系统提示，请授予运行终端麦克风访问权限。

文件模式可重复传 `--input`；要让模型看到某一秒的画面，在该 `--input` 后加 `--image frame.png`（单张全图，需要同一模型目录下的 `vision/` 权重；不是摄像头采集）。`--stream` 开启跨输入语音续接，`--play` 把接受的 PCM 送往 macOS 默认输出。默认不写录制文件，也不在诊断日志中打印决策正文。显式传入 `--debug-record-dir NEW_DIR` 才记录 `runtime.ndjson`、`runtime.cfg` 和已接受的 `reply.wav`（无接受音频时不创建 WAV）；麦克风原始 PCM 不落盘。后台默认一次只处理一个阶段，采集和输出各自连续运行，所有设备队列有界。

给指定文件单元加 `--force-listen`（紧随其 `--input FILE`），可在模型端强制该单元进入 Listen，不采样生成。该标记不主动打断已经打开的语音轮次。默认不录制的 CLI 使用[滚动账本](docs/architecture.md#31-有限与滚动账本)和 turn 级 KV 窗口；两项水位可用 `--kv-high-water N --kv-low-water N` 同时指定。录制模式保留有限控制轨迹；要同时观测新 KV 窗口，请显式传入水位参数。

---

## C++ 核心接口与接入概览

公开头文件位于 [include/omni/](include/omni/)，核心控制面仅包含 4 个操作：

```cpp
omni::Runtime runtime(config);
auto result = runtime.apply(omni::events::InitSystem{});
auto snapshot = runtime.snapshot();
auto permitted = runtime.enabled_events();
auto validation = runtime.validate();
```

- `apply()` 返回 `Applied`、`Stuttered`、`Blocked`、`Invalid`、`WrongThread` 或 `InvariantViolation`。只有 `Applied` 会更新状态并产生外部 `Effect`；其余返回均保持原状态不变。
- `enabled_events()` 用于查询当前协议前置条件允许哪些事件，**不能**把列出的 `Complete*` 当作任务已经完成；真实完成事件必须来自后端在完成全部异步计算与内存同步后的真实通知。

调用层需要消费以下五类 `Effect`：

| `Effect` | 外部调用层职责 |
|---|---|
| `SubmitJob` | 按完整 `JobToken` 提交后端任务；不能静默丢弃或重复提交同一物理任务 |
| `JobRetired` | 确认对应任务的安全完成事件已被内核接纳，可清理适配器侧记录 |
| `CancelEpoch` | 通知外部将旧输出代次标为取消；**不可据此立即释放仍在运行中的设备资源** |
| `AudioAccepted` | 音频播放提交点放行，可将 PCM 块交给后续音频播放层 |
| `AudioDropped` | 丢弃在出队后、播放提交前因打断或关闭而失效的音频描述符 |

### 作为 CMake 依赖库集成

项目支持通过 `add_subdirectory(...)` 直接引入，或安装后以 `find_package` 使用：

```bash
cmake --install build/release --prefix /your/install/prefix
```

```cmake
find_package(omni_runtime 0.1 CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE omni::runtime)
```

---

## 目录结构

| 路径 | 职责 |
|---|---|
| [include/omni/](include/omni/)、[src/](src/) | C++20 控制内核、快照序列化、`libomni_duplex` C ABI 头文件与手动测试后端 |
| [cmake/](cmake/) | `llama.cpp-omni` 锁定拉取、精简源码 overlay 锚点与 macOS Helper 重签打包脚本 |
| [integrations/](integrations/) | 原生引擎适配器 `libomni_duplex`、`engine`/`duplex-api`/overlay `.inc` 与 `omni_audio_run` CLI |
| [macos/](macos/) | 常驻沙盒 `omni-duplex-helper`、Swift `OmniSessionHost` 包及 XCTest 单元测试 |
| [examples/](examples/)、[tests/](tests/) | 11 个协议场景演示驱动、`runtime_tests`、`adapter_tests`、fixture 与 C ABI 探针 |
| [docs/](docs/) | 架构、协议对齐、后端契约、Helper 帧协议、规约映射与验证文档 |
| [formal/](formal/) | 3 份 TLA+ 规约、配置矩阵、严格轨迹校验脚本与静态模型检查基线 |
| [scripts/](scripts/) | C++、原生音频、常驻 Helper 与定速会话的自动化验证脚本 |
| [verification/](verification/) | 独立安装消费方测试（`install-consumer/`）与 M5 原生 A/B 对照基线（`duplex-ab/`） |

---

## 当前状态与后续路线

> **策略切换（2026-12-05）**：本仓预集成里程碑（`F0-2`、`F0-3`、`F1-1a`、`F1-1b`）已全部落地并完成实机复验（`1a2346e`），**`omni-duplex` 已停止独立并行开发**，后续能力补齐与性能优化改为由独立产品仓 [`../minicpm-macos`](../minicpm-macos/README.md) 接入后的真实桌面体验反馈按需拉动。

- **已就绪（预集成基线 `1a2346e`）**：
  - 单会话控制状态机（含有限验证模式与生产滚动账本）、`ManualBackend` 测试替身、C++ → TLA+ 严格重放（11 场景全绿）；
  - **M1 引擎解耦与沙盒进程架构**：独立编译 `libomni_duplex`（[include/omni/duplex.h](include/omni/duplex.h)）、纯内存 `ModelBundle` + `DuplexSession`、turn 级滑窗 KV、真实 `Suspend / Resume`、per-unit `force_listen`、`overlap_encode`、macOS 常驻沙盒 Helper（[omni-duplex-helper](macos/Helper/main.cpp)）与强类型 [`ResidentHelperHost`](macos/SessionHost/Sources/OmniSessionHost/ResidentHelperHost.swift) / [`ResidentHelperProtocol`](macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift)；
  - **`F0-2` 因果 KV 回滚**：`ack_playback` 上行播放前沿确认 + [KvInterleave.tla](formal/specs/KvInterleave.tla) 因果裁剪/重放（18 项 TLA+ 模型/变异校验 + 轨迹重放全绿）；
  - **`F0-3` 真实遥测闭环**：逐单元 7 阶段 `UnitMetrics`（含 `vision_frame`）、`closed.summary_metrics`、动态 `footprint_bytes`、`get_status` 与 6 阶段 `bundle_loading`；
  - **`F1-1a` + `F1-1b` 视觉与压力控制**：内存级 JPEG/PNG 推流（Helper `kind=2`）、安全屏障保护的 VPM 按需加载（`~244–278 ms`）/卸载（`~3.8–4.9 ms` 回收 `~1.05–1.08 GiB`）、`VisionPolicy`（发声期自动降频 + 闲置自动卸载）与 4 档热/电量压力阶梯（[`SystemPressureMonitor`](macos/SessionHost/Sources/OmniSessionHost/SystemPressureMonitor.swift) + `L1VisionIndicator`）；
  - **Apple Silicon 性能优化已合入主线**：APM KV 快照 + LLM system 前缀缓存（Helper 二次会话 `~4.6–5.2 ms` 就绪）、Token2Mel Metal FP16 常驻图与共享 `prompt_cache.gguf`、LLM 融合 prefill 与延迟写 KV、TTS `Accelerate` `cblas_sgemv`、CPU HiFi-GAN BLAS/AMX 调度器，610 单元 10 分钟长会话实测跟上 `1s` 实时节拍（`~3.57–3.66 GiB` 纯音频 / `~4.88 GiB` 含视觉）。
- **下一步推进（App 接入与反馈驱动，停止闭门堆功能）**：
  1. **`F0-1`：`../minicpm-macos` 实机接入闭环**：将 `minicpm-macos` 的 `vendor/omni-duplex` 子模块从 `30ef7e4` 推进至 `1a2346e`，在 `App/MiniCPM/Adapter/OmniDuplexAdapter.swift` 与 `Packages/MiniCPMMacMedia`（`AVAudioEngine + VoiceProcessingIO` AEC、CoreAudio `L3` 路由监听、普通双轨录播 `I9`、临时对话物理旁路 `I5`、后续 `ScreenCaptureKit`/相机）跑通 M1 门 1–6，并把真实性能/内存面板（`⌘I` / `⌥⌘P`）作为日常诊断入口。
  2. **按真实 App 反馈拉动其余项（`F1-2`–`F2-3` 与 `P0–P2`）**：`minicpm-macos` 面向 16 GiB+（32 GiB M5 基准）定位多模型按需分工个人助手（`MiniCPM5` / `MiniCPM-V` / `MiniCPM-o`），所有需求均先登记在 [`../minicpm-macos/docs/integration-and-roadmap.md`](../minicpm-macos/docs/integration-and-roadmap.md) 的需求反馈台账，再按真实阻塞与优先级定向调整 `omni-duplex`（详见 [需求与会话契约](docs/requirements-and-duplex-session.md)、[Omni 全功能补齐清单](docs/feature-roadmap.md) 与 [性能与内存优化清单](docs/performance-roadmap.md)）。
