# 常驻 Helper 与内存帧协议

`omni-duplex-helper --stdio` 是 M1 的常驻推理进程。它只通过 [`omni/duplex.h`](../include/omni/duplex.h) 调用内存引擎；既不打开麦克风/扬声器，也不写 WAV 或轨迹。stdin 和 stdout 仅承载下述帧，诊断写 stderr。保留的 [P0 协议](session-protocol.md) 不变，仍是每会话一个进程的录制验证工具。

## C API 边界

- Bundle 与会话句柄由创建它们的线程独占。加载权重、创建会话、KV 清理在该线程同步执行；`od_session_poll` 不等在途推理任务，正常无事件返回 `OD_AGAIN`。一个 poll 最多推进一次控制转移，出队和音频提交仍是不同的转移。
- `od_session_push` 仅接收当前 `OD_INPUT_CREDIT` 的 `unit_seq`、`epoch` 和一秒单声道 PCM16，并复制输入。取消或暂停会撤销未使用许可。CPU 声码器期间最多允许一个前取单元，关闭重叠时只在上一单元结算后给许可。
- `od_session_push_media` 额外接受最多 4 MiB JPEG/PNG 字节，仍只消费一张许可；`od_session_push` 等同于不带图像的调用。`od_bundle_set_vision` 必须在无会话租约时调用。`od_session_set_vision_tier`、`od_session_set_vision_policy`、`od_session_set_pressure` 遇到在途 `Encode` 返回 `OD_AGAIN`（接受、非重试）；各字段的最新请求在该任务 join/retire 后且下次 Encode 前一并生效。`OD_VISION_STATE` 带已应用快照 `event.vision`，`od_session_vision_detail` 查询已应用的用户意图、实际档位、VPM 驻留和压力；旧 `od_session_vision_state` 仍查询实际档位/驻留。耗时只计物理切换，不计排队。视觉切换不改 epoch、不清空 KV；临界压力触发的常规暂停另按暂停契约更新 epoch。
- 用 `od_default_media_unit()` 初始化 `od_media_unit`，再调用 `od_session_push_unit`。PCM、JPEG/PNG 与 `user_text` 可独立省略，但至少有一项非空；音频如有则为一秒 PCM16，文本按字面解释为无 NUL 的 UTF-8。函数接纳时复制数据，仍只消费同一张 `OD_INPUT_CREDIT`。纯图单元需要有效视觉档位，不受该档的抽帧跳过影响。
- `OD_AUDIO_PCM` 仅在 `AudioAccepted` 后交付，样本属于独立缓冲；指针和决策正文**借用到下一次成功的 poll 或销毁**，异步接收方须先复制。KV 与 `od_unit_metrics` 字段仅在各自的 `has_kv` / `has_metrics` 为非零时有效；未执行的阶段按 `od_unit_metrics.present` 位掩码省略，绝不填充假 `0`。
- `OD_DECISION` 随 `has_metrics` 交付已完成的前置阶段耗时（`ms_apm?`、`ms_vpm?`、`ms_llm_prefill`、`ms_llm_decode`）与 `pending_units`；若决策为 `OD_LISTEN` 则同步携带 `ms_unit_wall` 与 `rtf`。没有 PCM 就不执行 APM，纯文本或纯图单元省略 `ms_apm`。发声单元在 Token2Wav 完成后追加发射 `OD_UNIT_METRICS`（附 `ms_tts`、`ms_t2w_mel`、`ms_t2w_vocoder`、`ms_unit_wall`、`pending_units`、`rtf`）。
- `OD_CLOSED` 交付前已排空并释放会话对上下文的租约；Bundle 可立即创建下一轮。关闭汇总通过 `has_summary` 与 `summary.present` 标出有效字段。`OD_ABORT` 跳过尾音但仍须确认在途访问结束。`OD_QUARANTINED` 不得析构或复用资源；宿主须终止进程并等退出确认。
- `od_bundle_options.progress_cb` 可选，由 `od_bundle_open` 在调用线程同步报告实际进入的阶段。回调应快速返回；`stage` 字符串仅在本次回调期间借用。
- 用 `od_default_voice_profile()` 初始化 `od_voice_profile`（`struct_size == sizeof(od_voice_profile)`），再在空闲 Bundle 上同步调用 `od_bundle_set_voice`。填绝对 WAV 路径 `reference_audio_path`；可二选一填写绝对 `prompt_cache_path` 或 `prompt_bundle_dir`，两者均为 `NULL` 时使用 Bundle 的 `token2wav-gguf/prompt_cache.gguf`。有会话租约返回 `OD_BLOCKED`，参数无效返回 `OD_INVALID_ARGUMENT`，准备失败返回 `OD_ERROR`。失败保留原音色、APM 快照、Token2Wav prompt 来源及已缓存 LLM 前缀。成功时可选的 `out_transition_ms` 返回实测墙钟耗时，同一文件指纹重发返回 `0`。不改动既有 C ABI 布局或符号。
- v1/v2 options 布局和工厂符号不变。视觉策略使用独立的 `od_default_vision_policy()` / `od_vision_policy`。`OD_METRIC_VISION_FRAME`、`OD_METRIC_VISION_SLICES` 各自置位时，`od_unit_metrics.vision_frame`、`vision_slices` 分别有效；两者使用原有对齐空隙，`od_event` 及其已发布字段的布局保持不变。

## 帧格式（v1）

每帧为 `length:u32le` + `kind:u8` + `payload`；`length` 包含 kind，不含自身。控制负载最多 65,536 字节；stdin 的 `kind=4` 帧长度最多 `1 + 44 + 32000 + 4 MiB + 8192`，其他 kind 沿用原上限 `1 + 28 + 32000 + 4 MiB`；stdout 帧长度最多 1 MiB。读取可在任意字节处分段。外层长度越界或断管终止进程，不能当作正常关闭。

| kind | 负载 |
|---|---|
| `1` | UTF-8 JSON 对象，`v:1`，控制命令用 `op`，返回用 `event` |
| `2` | stdin，`generation:u64le`、`unit_seq:u64le`、`epoch:u64le`、`flags:u32le`，随后恰好 16,000 个 PCM16LE 样本（`flags & 1` 强制 Listen），剩余字节是可选 JPEG/PNG（最多 4 MiB；空尾部仍是原 PCM 帧） |
| `3` | stdout，同前三个 `u64le`，后接 `final:u32le`（0/1）和非空 24 kHz 单声道 PCM16LE；帧数由长度推导 |
| `4` | stdin，可选音频、JPEG/PNG 和用户文本；负载见下表 |

`generation` 是 Helper 在成功创建会话后分配的进程内递增 ID，不可跨进程使用。同一进程内 `unit_seq` 和 `epoch` 会在新会话重新开始，故**不能只用两者匹配输入**。宿主还必须用进程身份隔离重启前的旧帧。

### `kind=4`：多模态输入单元

偏移从 payload 起点计，不含外层 `length` 或 `kind`。固定头为 44 字节；所有整数均为小端序。

| 字节偏移 | 字段 | 约束 |
|---|---|---|
| `0..7` | `generation:u64le` | 当前会话 ID |
| `8..15` | `unit_seq:u64le` | 当前输入许可的单元序号 |
| `16..23` | `epoch:u64le` | 当前输入许可的 epoch |
| `24..27` | `flags:u32le` | 仅支持 bit 0（`OD_FORCE_LISTEN`） |
| `28..31` | `max_slice_nums:u32le` | `0..9`；`0`/`1` 只编码 overview，`2..9` 限制 overview 以外的切片数 |
| `32..35` | `pcm_frames:u32le` | `0` 或 `16000` |
| `36..39` | `image_size:u32le` | `0..4194304`，单位为字节 |
| `40..43` | `text_size:u32le` | `0..8192`，单位为 UTF-8 字节 |

头后依次为 16 kHz 单声道 PCM16LE、JPEG/PNG、无 `0x00` 的 UTF-8 文本。长度为零的模态不占字节，至少一项非零。不含外层头的总长度必须恰好为 `44 + 2 * pcm_frames + image_size + text_size`，无额外尾部或文本终止符。无效单元返回 `rejected(op:"push_unit")`。Swift `ResidentHelperHost.pushUnit(pcm16le:imageBytes:maxSliceNums:userText:forceListen:)` 默认 `maxSliceNums=1`，与旧 `pushPCM` / `pushMedia` 共用输入许可；旧接口仍发送 `kind=2`。

## 操作与返回

1. 进程发 `hello` 声明 PCM 规格。`load_bundle` 接收 `model_directory_bookmark`（临时 Base64 bookmark）与 `model_filename`（所选目录内的单个文件名），或开发验证用的绝对 `model_path`；两种方式互斥。两者都需要绝对 `reference_audio_path`，App 可指向自己的内置预设音色。其余 GGUF 从模型目录的标准布局解析。可选 `n_ctx`、`n_gpu_layers`、`n_threads`、`token2wav_device`。每次实际进入阶段时发 `bundle_loading(stage,progress?)`：音频加载顺序为 `validating` → `llm` → `tts` → `apm` → `token2wav`（含声音 prompt cache 初始化）→ `warming_up`（参考音色编码和缓存准备）。`progress` 是阶段入口处已完成的阶段比例（`0..1`，非文件字节比例或剩余时间估算；不可用则省略）。成功发 `bundle_ready`；未成功则 `rejected`，不保留半加载 bundle，也不发送尚未开始的阶段。
2. `create_session` 接收非空 `session_id`，可选 `system_prompt`、`startup_listen`、配对的 `kv_high_water` / `kv_low_water`、布尔 `overlap_encode`，以及会话调参项 `listen_prob_scale`（`[0, 8]`，默认 `1.0`）、`max_new_speak_tokens_per_chunk`（`1..32`，默认 `26`）、`llm_temperature`（`[0, 2]`，默认 `0.8`）和 `tts_temperature`（`[0, 2]`，默认 `0.8`）。建立 KV 后发 `session_ready`（含 generation 与 `kv`），随后 `input_credit(next_unit_seq,epoch,prefetch)`。未收到许可不要发送任何输入单元。若提前发出的许可尚未使用、上一单元已排空，`input_idle` 用同一序号报告空闲，不是第二张许可。
3. `interrupt`、`suspend`、`resume`、`force_listen_on`、`force_listen_off`、`update_runtime_params(listen_prob_scale)`、`finish`、`abort` 都需当前 `generation`。`interrupted` 表示新代次；`suspended` 只在已排空后发出，包含保留的 KV；`resumed` 之后才给新许可。`force_listen(enabled,epoch)` 确认持续 Listen 的开关；从关切到开时，先发 `interrupted`。更新开口倾向只影响之后的 LLM 任务。`decision` 与 `stage` 都带 `unit_seq`、`epoch`，旧文本不会以新代次发送；`decision` 与发声结束后的 `unit_metrics` 按 `od_unit_metrics.present` 附带有效 `metrics`，缺失的字段不补 `0`。
4. `closed` 返回真实 `admitted`、`committed`、`aborted` 与 `summary_metrics`，此后可以不重载权重直接创建下一轮。仅在无会话时允许 `unload_bundle`（返回 `bundle_unloaded`）或 `shutdown`（发 `bye` 后退出）。`faulted(life:"quarantined")` 后 Helper 失败退出；上层仍须等待 reaped，不凭事件或管道 EOF 重开。
5. `get_status` 不需要 `generation`，也不改变会话状态、输入许可或看门狗；有无 Bundle 或会话均可查询。返回 `status(bundle_loaded,session_active,generation,vision_loaded,footprint_bytes?)`。`session_active` 表示仍有会话句柄（包括暂停与排空），此时还返回下文的视觉状态字段，且保留 `vision_tier`、`vision_stride` 旧别名；`generation` 为最近分配的会话 ID，从未创建时为 `0`。同步加载期间的查询和其他命令一样在加载结束后处理。
6. `ack_playback(generation,unit_seq,epoch,played_frames)` 报告该输出单元实际播放的累计单声道样本帧数（24 kHz，不是字节数或已入播放队列的帧数）。四个字段都是无符号整数；成功返回 `playback_acked`，原样返回四个字段。活动、暂停排空和暂停时均可发，不消耗输入许可、不改变会话阶段或看门狗。相同值可重发；推进播放头时不能跳过同 epoch 内较早的、已交付但未完全确认的 KV 窗口内单元。帧数不得倒退或超过已交付值，也不得引用未交付、已淘汰或被打断的输出身份，否则返回 `rejected`。请在 `interrupt` 或切换到 `force_listen_on` **之前**发送最后的确认。暂停本身不撤销已交付 PCM 的确认资格。Swift 宿主会填入当前 generation，调用者应丢弃来自旧会话或旧 Helper 进程的播放回调。

打断时，已完整确认的单元保留原输出；部分确认的单元保留 `floor(文本 token 数 × played_frames / 已交付帧数)` 个文本 token，并补轮次结束标记。结果为零时只保留原始用户输入和 Listen 结束标记。帧比例是文本前缀的近似，不是逐词对齐；只按 PCM 包的输出单元归属计数，尚在声码流水线缓冲且未交付 PCM 的单元不能确认。`audio_pcm.final` 是轮次结束标记，不是单元确认的前提；当前每个单元最多交付一个 PCM 包。

### 参考音色（E2 / F1-2）

- `set_voice(reference_audio_path,prompt_cache_path?,prompt_bundle_dir?)` 只接受已加载的空闲 Bundle，不附带 `generation`。成功返回 `voice_state(reference_audio_path,prompt_source,ms_transition?,footprint_bytes?)`；`prompt_source` 为 `default`、`prompt_cache` 或 `prompt_bundle`。同一文件指纹重发不带 `ms_transition`；失败返回 `rejected`。Swift 使用 `setVoice(_:)` 和 `Event.voiceDetail`，不新增 `ControlEvent` case。需确认切换成功时，应等待 `voice_state` 再创建会话。
- WAV 为 APM 提供参考嵌入和流式快照，Token2Wav 使用配套的 GGUF 或预先准备的 PromptBundle（`spk_f32.bin`、`prompt_tokens_i32.bin`、`prompt_mel_btc_f32.bin`）。仅更换 WAV 不会从 WAV 生成新的 Token2Wav prompt，省略覆盖项仍使用 Bundle 默认 prompt。
- 切换与四项 LRU 只在内存中操作，不重载权重，不写缓存文件。文件需由 Helper 可读；绝对路径不授予沙盒访问权。会话可重新读取 GGUF，使用期间不要删除或覆盖该文件。PromptBundle 模式要求 `T2W_EXPORT_CACHE_DIR` 未设置或为空，以禁用锁定上游的文件导出。

### 视觉（可选）

- `load_bundle(enable_vision: true)` 在 `apm` 和 `token2wav` 之间加载并报告 `vpm`；默认 `false`，不要求有视觉权重。`set_vision(enabled: bool)` 只接受已加载的空闲 Bundle，不附带 `generation`。会话结束后当前 VPM 权重可继续驻留，直到闲时卸载或创建纯音频会话。
- `create_session(vision_tier?, vision_stride?)` 的默认档为 `audio_only`；`set_vision_tier(generation,tier,stride?)` 更新用户请求。实际生效的 `full` 编码每张图（stride `1`）；`throttled` 从第一张图锚定，每 `stride` 个输入单元取一帧（`2..30`，默认 `3`；无图的单元仍计节拍，已接纳的纯图单元不跳过）；`audio_only` 不编码图像并卸载 VPM（stride `0`）。同档同 stride 重发不重置节拍。`kind=2` 沿用单张 overview，`kind=4` 可按单元选择高清多切片。
- `set_vision_policy(generation,auto_throttle_while_speaking?,throttled_stride?,idle_unload_units?)` 替换本会话策略，省略项用默认值 `false`、`3`、`0`。布尔值必须是 JSON bool；步长为 `2..30`，闲置阈值为无符号 32 位整数。启用发声降频时，`Speak` / `ListenWithTail` 之后的 `full` 降为 `throttled`（`speak_throttle`），闭轮 `Listen` 或打断后恢复（`speak_restore`）。闲置阈值非零时，统计 VPM 驻留期间连续接纳的无图单元；来图即重置，即使该帧最后跳过。达到阈值可卸载（`idle_unload`），后续来图在编码前按需唤醒（`idle_reload`）。两者均不改用户请求。
- `set_pressure(generation,level)` 接受 `nominal`（默认，恢复时为 `pressure_recover`）、`fair`（`pressure_fair`：驻留 VPM 降至不高于 `throttled`，步长取策略步长与请求步长中较大值）、`serious`（`pressure_serious`：仅音频并卸载 VPM）、`critical`（`pressure_critical`：同样卸载，且立即发起正常 `suspend` 排空）。压力优先于闲置，闲置优先于发声降频；`fair` 阻止新增闲置卸载，但不会主动唤醒已经闲置的 VPM，需等下一张图。任何策略都不会升至用户请求之上。`suspended` 可由 Helper 自发发出，不要求先收到宿主的 `suspend`。压力恢复可能重新加载 VPM，但**绝不恢复会话或发输入许可**；退出暂停须显式 `resume`，仍在临界压力时会拒绝该操作。
- `set_vision`、`set_vision_tier`、`set_vision_policy`、`set_pressure` 均返回 `vision_state(vision_loaded,ms_transition?,footprint_bytes?)` 或 `rejected`。会话控制需当前 `generation`，可在活动、暂停排空、暂停期间发送，不消费许可；非临界压力不会撤销许可。会话 `vision_state` 和 `status` 包含 `requested_tier`、`requested_stride`、`effective_tier`、`stride`、`pressure`、`reason`；`tier` 是 `effective_tier` 的兼容别名。自动切换也发送 `vision_state`。若须等待 `Encode`，先返回旧的已应用快照和 `pending: true`，退休时发送最新合并请求的结果（失败另发 `rejected`）。`ms_transition` 仅在 VPM 实际加载/卸载时存在。
- 逐单元 `decision.metrics` 和 `unit_metrics.metrics` 仅在收到图像时包含 `vision_frame`：`encoded`、`skipped_throttled` 或 `skipped_audio_only`。`ms_vpm`、`vision_slices` 仅在实际编码时存在；`vision_slices` 是实际编码块数（overview 加切片），不是请求的 `max_slice_nums`。Swift 以可选 `UnitMetrics.visionSlices` 读取；旧 Helper、无图或跳过编码时为 `nil`。预览开启、VPM 驻留或有效档位非纯音频，都不等于该单元的帧被模型看到。
- Swift 的 `pushMedia(pcm16le:imageBytes:)`、`setVision(enabled:)`、`setVisionTier(_:stride:)`、`setVisionPolicy(_:)`、`setPressure(_:)` 对应上述操作。`Event.visionDetail` 提供扩展类型，不改变原有 `ControlEvent` case 形状；`L1VisionIndicator` 接收 App 的实际预览状态、会话状态和当前单元的帧遥测，不负责采集。切换单元、generation 或 epoch 时应丢弃旧帧状态。`SystemPressureMonitor` 用 Foundation 监听热状态与低电量模式，并去重回调；App 可在存活会话中转发给 `setPressure`，且应在 `session_ready`、`resumed` 时应用当前快照，以覆盖会话不可接收控制期间的变化。GUI 摄像头/屏幕采集仍由 App 负责。

`kv` 包含 `kv_used`、`kv_capacity`、`kv_system_preserved`、`dropped_turns`、`dropped_units`，以及三个从 `0` 开始的无符号累计字段：`kv_revision`（每次回滚或滑窗淘汰递增）、`rolled_back_units`（改写了助手输出的单元数）、`rolled_back_tokens`（移除的助手文本 token 数，不含控制标记）。打断会先关闭旧 writer 的提交资格，等待 worker 退出后截断 KV 并依序重新 prefill 所有受影响的保留输入与输出。`interrupted` 若在排空前发出则省略 `kv`；后续 KV 样本才反映恢复后的状态。滑窗也从保留系统前缀重算幸存单元，不移位复用已受淘汰上下文影响的 KV 行。

验证分层：`ctest --preset native -R kv_interleave` 检查无模型账本、部分播放和写入屏障；设置 `TLA2TOOLS_JAR` 后，用 `python3 tests/check_kv_interleave_trace.py build/native/omni_kv_interleave_tests` 把整事件的 C++ 轨迹重放到 `KvInterleave` 的两组配置中。TLC 不建模 token 或音频数值；实际 prefill 与协议另由真实权重探针 `omni_c_api_probe` 和 `scripts/verify_duplex_helper.py` 验证。

`bundle_ready`、`session_ready`、`unit_metrics`、`resumed`、`closed`、`bundle_unloaded`、`status`、`vision_state` 与 `voice_state` 各自在发送前采样当前 Helper 进程的 macOS `task_vm_info.phys_footprint`（`footprint_bytes`，整数，单位为字节）。非 macOS 或查询失败时省略，不复用旧值。

`closed.summary_metrics` 的字段只在有真实计数或测量时发送：

| 字段 | 含义 |
|---|---|
| `total_units` | 已接纳的输入单元数（含中止前已接纳但未完成的单元；不含 EOF 尾音）。 |
| `speak_units`、`listen_units`、`listen_with_tail_units` | 已交付的三类决策计数，互斥；可以为真实的 `0`。 |
| `dropped_turns`、`dropped_units`、`kv_peak_used` | 已观测的累计 KV 淘汰计数和最高实际 KV 使用位置数（包含滑窗淘汰前的采样）；无 KV 采样时省略。 |
| `first_pcm_ms` | 从首次接纳输入单元到首次交付非空 PCM 的单调时钟耗时；从未交付非空 PCM 时省略。 |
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
