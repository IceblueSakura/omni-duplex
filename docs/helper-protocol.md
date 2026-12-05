# 常驻 Helper 与内存帧协议

`omni-duplex-helper --stdio` 是 M1 的常驻推理进程。它只通过 [`omni/duplex.h`](../include/omni/duplex.h) 调用内存引擎；既不打开麦克风/扬声器，也不写 WAV 或轨迹。stdin 和 stdout 仅承载下述帧，诊断写 stderr。保留的 [P0 协议](session-protocol.md) 不变，仍是每会话一个进程的录制验证工具。

## C API 边界

- Bundle 与会话句柄由创建它们的线程独占。加载权重、创建会话、KV 清理在该线程同步执行；`od_session_poll` 不等在途推理任务，正常无事件返回 `OD_AGAIN`。一个 poll 最多推进一次控制转移，出队和音频提交仍是不同的转移。
- `od_session_push` 仅接收当前 `OD_INPUT_CREDIT` 的 `unit_seq`、`epoch` 和一秒单声道 PCM16，并复制输入。取消或暂停会撤销未使用许可。CPU 声码器期间最多允许一个前取单元，关闭重叠时只在上一单元结算后给许可。
- `od_session_push_media` 额外接受最多 4 MiB JPEG/PNG 字节，仍只消费一张许可；`od_session_push` 等同于不带图像的调用。`od_bundle_set_vision` 必须在无会话租约时调用。`od_session_set_vision_tier` 遇到在途 `Encode` 返回 `OD_AGAIN`（接受、非重试），在该任务 join/retire 后且下次 Encode 前处理最新请求，并由 `OD_VISION_STATE` 报告结果。查询始终返回实际状态；耗时只计物理切换，不计排队。切换不改 epoch、不清空 KV。
- `OD_AUDIO_PCM` 仅在 `AudioAccepted` 后交付，样本属于独立缓冲；指针和决策正文**借用到下一次成功的 poll 或销毁**，异步接收方须先复制。KV 与 `od_unit_metrics` 字段仅在各自的 `has_kv` / `has_metrics` 为非零时有效；未执行的阶段按 `od_unit_metrics.present` 位掩码省略，绝不填充假 `0`。
- `OD_DECISION` 随 `has_metrics` 交付已完成的前置阶段耗时（`ms_apm`、`ms_vpm?`、`ms_llm_prefill`、`ms_llm_decode`、`pending_units`；若决策为 `OD_LISTEN` 则同步携带 `ms_unit_wall` 与 `rtf`）；发声单元在 Token2Wav 完成后追加发射 `OD_UNIT_METRICS`（附完整 `ms_tts`、`ms_t2w_mel`、`ms_t2w_vocoder`、`ms_unit_wall`、`pending_units`、`rtf`）。
- `OD_CLOSED` 交付前已排空并释放会话对上下文的租约；Bundle 可立即创建下一轮。关闭汇总通过 `has_summary` 与 `summary.present` 标出有效字段。`OD_ABORT` 跳过尾音但仍须确认在途访问结束。`OD_QUARANTINED` 不得析构或复用资源；宿主须终止进程并等退出确认。
- `od_bundle_options.progress_cb` 可选，由 `od_bundle_open` 在调用线程同步报告实际进入的阶段。回调应快速返回；`stage` 字符串仅在本次回调期间借用。
- 旧版 options 前缀与返回旧布局的 ABI 符号仍受支持；新头文件中的 `od_default_*_options()` 调用返回扩展结构的 `_v2` 符号。

## 帧格式（v1）

每帧为 `length:u32le` + `kind:u8` + `payload`；`length` 包含 kind，不含自身。控制负载最多 65,536 字节，stdin 帧长度最多 `1 + 28 + 32000 + 4 MiB`，stdout 帧长度最多 1 MiB；读取边界可切在任意字节。坏长度或断管终止进程，不能当作正常关闭。

| kind | 负载 |
|---|---|
| `1` | UTF-8 JSON 对象，`v:1`，控制命令用 `op`，返回用 `event` |
| `2` | stdin，`generation:u64le`、`unit_seq:u64le`、`epoch:u64le`、`flags:u32le`，随后恰好 16,000 个 PCM16LE 样本（`flags & 1` 强制 Listen），剩余字节是可选 JPEG/PNG（最多 4 MiB；空尾部仍是原 PCM 帧） |
| `3` | stdout，同前三个 `u64le`，后接 `final:u32le`（0/1）和非空 24 kHz 单声道 PCM16LE；帧数由长度推导 |

`generation` 是 Helper 在成功创建会话后分配的进程内递增 ID，不可跨进程使用。同一进程内 `unit_seq` 和 `epoch` 会在新会话重新开始，故**不能只用两者匹配输入**。宿主还必须用进程身份隔离重启前的旧帧。

## 操作与返回

1. 进程发 `hello` 声明 PCM 规格。`load_bundle` 接收 `model_directory_bookmark`（临时 Base64 bookmark）与 `model_filename`（所选目录内的单个文件名），或开发验证用的绝对 `model_path`；两种方式互斥。两者都需要绝对 `reference_audio_path`，App 可指向自己的内置预设音色。其余 GGUF 从模型目录的标准布局解析。可选 `n_ctx`、`n_gpu_layers`、`n_threads`、`token2wav_device`。每次实际进入阶段时发 `bundle_loading(stage,progress?)`：音频加载顺序为 `validating` → `llm` → `tts` → `apm` → `token2wav`（含声音 prompt cache 初始化）→ `warming_up`（参考音色编码和缓存准备）。`progress` 是阶段入口处已完成的阶段比例（`0..1`，非文件字节比例或剩余时间估算；不可用则省略）。成功发 `bundle_ready`；未成功则 `rejected`，不保留半加载 bundle，也不发送尚未开始的阶段。
2. `create_session` 接收非空 `session_id`，可选 `system_prompt`、`startup_listen`、配对的 `kv_high_water` / `kv_low_water`、布尔 `overlap_encode`，以及会话调参项 `listen_prob_scale`（`[0, 8]`，默认 `1.0`）、`max_new_speak_tokens_per_chunk`（`1..32`，默认 `26`）、`llm_temperature`（`[0, 2]`，默认 `0.8`）和 `tts_temperature`（`[0, 2]`，默认 `0.8`）。建立 KV 后发 `session_ready`（含 generation 与 `kv`），随后 `input_credit(next_unit_seq,epoch,prefetch)`。未收到许可不要发送 PCM。若提前发出的许可尚未使用、上一单元已排空，`input_idle` 用同一序号报告空闲，不是第二张许可。
3. `interrupt`、`suspend`、`resume`、`force_listen_on`、`force_listen_off`、`update_runtime_params(listen_prob_scale)`、`finish`、`abort` 都需当前 `generation`。`interrupted` 表示新代次；`suspended` 只在已排空后发出，包含保留的 KV；`resumed` 之后才给新许可。`force_listen(enabled,epoch)` 确认持续 Listen 的开关；从关切到开时，先发 `interrupted`。更新开口倾向只影响之后的 LLM 任务。`decision` 与 `stage` 都带 `unit_seq`、`epoch`，旧文本不会以新代次发送；`decision` 与发声结束后的 `unit_metrics` 按真值/省略原则附带 `metrics`（仅输出实测字段：`ms_apm`、`ms_vpm`、`ms_llm_prefill`、`ms_llm_decode`、`ms_tts`、`ms_t2w_mel`、`ms_t2w_vocoder`、`ms_unit_wall`、`pending_units`、`rtf`）。
4. `closed` 返回真实 `admitted`、`committed`、`aborted` 与 `summary_metrics`，此后可以不重载权重直接创建下一轮。仅在无会话时允许 `unload_bundle`（返回 `bundle_unloaded`）或 `shutdown`（发 `bye` 后退出）。`faulted(life:"quarantined")` 后 Helper 失败退出；上层仍须等待 reaped，不凭事件或管道 EOF 重开。
5. `get_status` 不需要 `generation`，也不改变会话状态、输入许可或看门狗；有无 Bundle 或会话均可查询。返回 `status(bundle_loaded,session_active,generation,vision_loaded,footprint_bytes?)`。`session_active` 表示仍有会话句柄（包括暂停与排空），此时还返回 `vision_tier`、`vision_stride`；`generation` 为最近分配的会话 ID，从未创建时为 `0`。同步加载期间的查询和其他命令一样在加载结束后处理。
6. `ack_playback(generation,unit_seq,epoch,played_frames)` 报告该输出单元实际播放的累计单声道样本帧数（24 kHz，不是字节数或已入播放队列的帧数）。四个字段都是无符号整数；成功返回 `playback_acked`，原样返回四个字段。活动、暂停排空和暂停时均可发，不消耗输入许可、不改变会话阶段或看门狗。相同值可重发；推进播放头时不能跳过同 epoch 内较早的、已交付但未完全确认的 KV 窗口内单元。帧数不得倒退或超过已交付值，也不得引用未交付、已淘汰或被打断的输出身份，否则返回 `rejected`。请在 `interrupt` 或切换到 `force_listen_on` **之前**发送最后的确认。暂停本身不撤销已交付 PCM 的确认资格。Swift 宿主会填入当前 generation，调用者应丢弃来自旧会话或旧 Helper 进程的播放回调。

打断时，已完整确认的单元保留原输出；部分确认的单元保留 `floor(文本 token 数 × played_frames / 已交付帧数)` 个文本 token，并补轮次结束标记。结果为零时只保留原始用户输入和 Listen 结束标记。帧比例是文本前缀的近似，不是逐词对齐；只按 PCM 包的输出单元归属计数，尚在声码流水线缓冲且未交付 PCM 的单元不能确认。`audio_pcm.final` 是轮次结束标记，不是单元确认的前提；当前每个单元最多交付一个 PCM 包。

### 视觉（可选）

- `load_bundle(enable_vision: true)` 在 `apm` 和 `token2wav` 之间加载并报告 `vpm`；默认 `false`，不要求有视觉权重。`set_vision(enabled: bool)` 只接受已加载的空闲 Bundle，不附带 `generation`。会话结束后当前 VPM 权重可继续驻留，直到闲时卸载或创建纯音频会话。
- `create_session(vision_tier?, vision_stride?)` 的默认档为 `audio_only`；`set_vision_tier(generation,tier,stride?)` 可在会话中显式切换。`full` 编码每张图（有效 stride `1`）；`throttled` 从第一张图锚定，每 `stride` 个输入单元取一帧（`2..30`，默认 `3`；无图的单元仍计节拍）；`audio_only` 不编码图像并卸载 VPM（有效 stride `0`）。同档同 stride 重发不重置节拍。只使用单张 overview；无图、跳帧或纯音频时不输出 `ms_vpm`。`suspend` 仍是独立的排空/暂停操作，不隐式切换档位。
- 两种 `set_vision*` 都返回 `vision_state(vision_loaded,ms_transition?,footprint_bytes?)`。会话事件另带 `generation`、`session_id`、`tier`、`stride`。若须等待 `Encode`，先返回旧的实际状态和 `pending: true`；完成时再返回一次实际状态并重新采样内存（失败另发 `rejected`）。只有真实加载或卸载才有 `ms_transition`。
- Swift 的 `pushMedia(pcm16le:imageBytes:)`、`setVision(enabled:)`、`setVisionTier(_:stride:)` 对应上述操作；原 `pushPCM` 与纯音频 JSON 不变。

`kv` 包含 `kv_used`、`kv_capacity`、`kv_system_preserved`、`dropped_turns`、`dropped_units`，以及三个从 `0` 开始的无符号累计字段：`kv_revision`（每次回滚或滑窗淘汰递增）、`rolled_back_units`（改写了助手输出的单元数）、`rolled_back_tokens`（移除的助手文本 token 数，不含控制标记）。打断会先关闭旧 writer 的提交资格，等待 worker 退出后截断 KV 并依序重新 prefill 所有受影响的保留输入与输出。`interrupted` 若在排空前发出则省略 `kv`；后续 KV 样本才反映恢复后的状态。滑窗也从保留系统前缀重算幸存单元，不移位复用已受淘汰上下文影响的 KV 行。

验证分层：`ctest --preset native -R kv_interleave` 检查无模型账本、部分播放和写入屏障；设置 `TLA2TOOLS_JAR` 后，用 `python3 tests/check_kv_interleave_trace.py build/native/omni_kv_interleave_tests` 把整事件的 C++ 轨迹重放到 `KvInterleave` 的两组配置中。TLC 不建模 token 或音频数值；实际 prefill 与协议另由真实权重探针 `omni_c_api_probe` 和 `scripts/verify_duplex_helper.py` 验证。

`bundle_ready`、`session_ready`、`unit_metrics`、`resumed`、`closed`、`bundle_unloaded`、`status` 与 `vision_state` 各自在发送前采样当前 Helper 进程的 macOS `task_vm_info.phys_footprint`（`footprint_bytes`，整数，单位为字节）。非 macOS 或查询失败时省略，不复用旧值。

`closed.summary_metrics` 的字段只在有真实计数或测量时发送：

| 字段 | 含义 |
|---|---|
| `total_units` | 已接纳的输入单元数（含中止前已接纳但未完成的单元；不含 EOF 尾音）。 |
| `speak_units`、`listen_units`、`listen_with_tail_units` | 已交付的三类决策计数，互斥；可以为真实的 `0`。 |
| `dropped_turns`、`dropped_units`、`kv_peak_used` | 已观测的累计 KV 淘汰计数和最高实际 KV 使用位置数（包含滑窗淘汰前的采样）；无 KV 采样时省略。 |
| `first_pcm_ms` | 从首次接纳的 PCM push 到首次交付非空 PCM 的单调时钟耗时；从未交付非空 PCM 时省略。 |
| `decision_p50_ms`、`decision_p95_ms` | 从接纳到决策交付的墙钟耗时，按 nearest-rank 计算；无决策时省略。 |
| `unit_total_p50_ms`、`unit_total_p95_ms` | 已完成并实测 `ms_unit_wall` 的样本（包括有计时的 EOF 尾音），按 nearest-rank 计算；无样本时省略。 |

Swift Package 的 `ResidentHelperHost` 在主线程管理常驻进程与输入许可，后台线程读写帧。除了向后兼容的底层字典 `send(_:fields:)` 与 `Event.control([String: Any])`，[ResidentHelperProtocol.swift](../macos/SessionHost/Sources/OmniSessionHost/ResidentHelperProtocol.swift) 还提供强类型接口（含 `SessionSummaryMetrics`、`UnitMetrics`、`ControlEvent`、`Event.decodedControl` 与 `getStatus()`）；缺失的遥测字段解码为 `nil`。独立看门狗在载入、活动、暂停排空和结束时期生效；真实空闲许可、`input_idle` 或 `suspended` 挂起活动计时。写端阻塞或推理悬停时，宿主先发 `SIGKILL`，且在终止与事件管道处理完成前拒绝重开。协议不负责麦克风许可、扬声器静音或通话录制。

## 沙盒模型目录授权

App 使用 `app-sandbox` 和 `files.user-selected.read-only` entitlement。用 `NSOpenPanel` 选模型目录后，在 App 仍持有访问权限时创建 `ResidentHelperHost.ModelDirectoryBookmark(selectedDirectory:)`，再调用 `stopAccessingSecurityScopedResource()` 结束 App 自己的授权，最后用 `loadBundle(modelDirectory:modelFilename:referenceAudio:)` 交给 Helper。该 [`URL` bookmark](https://developer.apple.com/documentation/security/accessing-files-from-the-macos-app-sandbox#Share-file-access-between-processes-with-URL-bookmarks) 仅保存在内存，不写入模型配置或日志，也不用于跨 App 重启的持久授权。

Helper 在无交互模式解析 bookmark，拒绝格式错误、无法解析或已过期的 bookmark，不回退到裸路径。成功后显式启动访问，保持到 bundle 销毁；加载失败、卸载或退出时结束访问。绝对路径本身不携带授权。验收应先启动 Helper，再选择目录，并在发送 bookmark 前结束 App 的授权：本机实测 App 仍持有选中目录的授权时，Helper 即使未收到 bookmark，也可能通过裸路径读取，不能用这一状态证明 IPC 授权有效。

## 运行时性能调优环境变量

原生后端默认自动启用以下性能优化，无需额外配置；如需做 A/B 对照或诊断回退，可通过环境开关控制：

- `OMNI_VOC_THREADS`：覆盖 CPU HiFi-GAN 声码器后端的线程数（范围 `1..64`；未设置时使用 `BundleConfig.n_threads`）。
- `OMNI_VOC_BLAS`：设为 `"0"` 时禁用 CPU HiFi-GAN 的 `GGML_BACKEND_DEVICE_TYPE_ACCEL` + BLAS(AMX) 调度器，回退纯 CPU 图计算。
- `OMNI_T2W_FP16`：设为 `"0"` 时禁用 Token2Mel（FlowMatching 与 UpsampleEncoder）在 GPU/Metal 设备端加载期间的运行时 F32 → FP16 权重量化转换。

## 开发构建与复验

```sh
cmake --build build/native --target omni-duplex-helper omni_c_api_probe --parallel
swift build --package-path macos/SessionHost --scratch-path build/session-host
python3 scripts/verify_duplex_helper.py --helper build/native/omni-duplex-helper \
  --swift-host build/session-host/debug/omni-helper-check \
  --upstream ../llama.cpp-omni --model "$MODEL" --output build/helper-smoke
python3 scripts/verify_vision_feasibility.py --helper build/native/omni-duplex-helper \
  --upstream ../llama.cpp-omni --model "$MODEL" --output /tmp/omni-f1-1a-verify

# 生成可搬移的 Contents 相对布局（需要 CMake >=3.21）：
cmake -DHELPER=build/native/omni-duplex-helper -DSTAGE=build/helper-stage \
  -P cmake/stage-macos-helper.cmake
mv build/helper-stage build/helper-relocated
python3 scripts/verify_duplex_helper.py --helper build/helper-relocated/Helpers/omni-duplex-helper \
  --swift-host build/session-host/debug/omni-helper-check \
  --upstream ../llama.cpp-omni --model "$MODEL" --output build/helper-relocated-smoke
```

打包脚本只复制本次构建内的依赖，移除开发路径 RPATH，按 `Helpers/` 与 `Frameworks/` 相对位置加载。测试使用公开 PCM、同进程连续两轮、不需声卡；`--swift-host` 还通过停止测试 Helper 进程来验证看门狗回收。这不是 Finder 启动、App Sandbox 权限或正式签名身份验收。

嵌入沙盒 App 时，给打包脚本传 `-DAPP_HELPER_IDENTIFIER=<App bundle ID>.omni-duplex-helper` 生成签名模板。它按 [Apple 外部构建工具嵌入指南](https://developer.apple.com/documentation/xcode/embedding-a-helper-tool-in-a-sandboxed-app) 只赋予 `app-sandbox`、`inherit` 两项 entitlement，后续由 App 工程用自身身份重签嵌入产物。

可用最小签名 App 复验权限边界。下例使用 `stage-macos-helper.cmake` 的相对布局，整包签名后在仓库之外通过 LaunchServices 打开；`OMNI_SIGN_IDENTITY` 为本机 Apple Development 签名身份，`MODEL_DIR` 为含 `MiniCPM-o-4_5-Q4_K_M.gguf` 的完整本地模型目录：

```sh
CHECK=$(mktemp -d /private/tmp/omni-sandbox-check.XXXXXX)
OMNI_SIGN_IDENTITY="$OMNI_SIGN_IDENTITY" bash scripts/stage_sandbox_check.sh \
  build/native/omni-duplex-helper build/session-host/debug/omni-helper-check \
  ../llama.cpp-omni/tools/omni/assets/default_ref_audio/default_ref_audio.wav \
  "$CHECK/OmniDuplexSandboxCheck.app"
open -n -W --stdout "$CHECK/stdout.log" --stderr "$CHECK/stderr.log" \
  "$CHECK/OmniDuplexSandboxCheck.app" --args "$MODEL_DIR"
grep -Fx 'PASS signed sandbox bookmark check' "$CHECK/stdout.log"
test "$(grep -c 'failed to open GGUF file.*(Operation not permitted)' "$CHECK/stderr.log")" = 4
```

在 `NSOpenPanel` 点 **Select Model Directory**。参数只用于设定面板初始目录及选择前的裸路径对照，不授予访问权。预期 App 能只读访问所选权重；同一 Helper 只在收到有效 bookmark 后才能加载真模型并创建会话。选择前、App 释放权限后、失败加载后和卸载后的四次裸路径打开应均报 `Operation not permitted`。最后一条 `PASS` 还确认 Helper 已正常退出并被回收。此验收只覆盖签名沙盒传权和真模型预填充；正式 App 的 Finder、两次开会话就绪时间、硬件音频与通话留存另验。
