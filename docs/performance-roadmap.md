# 性能与内存优化清单（第二阶段）

> **阶段策略声明（2026-12-05 收敛）**：本仓已**停止独立并行性能调优**。以下优化项仅在 [`../minicpm-macos`](../../minicpm-macos/README.md) 完成 `F0-1` 实机接入并投入 **16 GiB+ MacBook / 32 GiB M5 基准**日常使用后，由 App 真实体感与 `⌘I` / `⌥⌘P` 性能面板观测到的首要痛点按需拉动。当前引擎侧 `F0-2`、`F0-3`、`F1-1a` 与 `F1-1b`（`1a2346e`）均已就位，并内置了 7 阶段 `OD_UNIT_METRICS`（含 `vision_frame`）、`closed.summary_metrics` 与动态 `footprint_bytes` 观测能力，可直接支撑后续真实桌面数据剖析与 A/B 回归。

---

## 1. 当前性能基准快照（已实测）

- **测试平台与模型**：Apple M5（32 GiB Unified Memory）/ macOS / Metal 4 / MiniCPM-o 4.5 Q4_K_M。
- **基线版本**：`f0f86d5`（第一轮 Apple Silicon 深度优化）+ `f184984`（Plan B 采样与 7 阶段逐单元遥测），详见 [M5 对照验证](../verification/duplex-ab/README.md) 与 [构建与验证记录](verification.md)。

### 1.1 核心指标对比（优化前 vs 当前）

| 指标 | 优化前基线 | 当前实测（`f0f86d5` + `f184984`） | 结果说明 |
| :--- | :--- | :--- | :--- |
| **常驻 `ModelBundle` 二次建会话**（`second_ready_ms`） | `499.4–554 ms`<br>（M1 Finder 测得 `502.8 ms`） | `3.59–3.99 ms`（`omni_bundle_probe`）<br>`4.6–5.2 ms`（Helper 协议） | **约 100× 提速**，已稳定低于 `<500 ms` 门禁 |
| **首次 `create_session -> session_ready`**（Bundle 已常驻） | — | `449–457 ms` | 冷进程到就绪：原生上游 `2.039 s` vs staged 优化前 `1.728 s` |
| **10 分钟 610 单元 1s 定速节拍**（`long-kv.py --overlap-encode`） | `decision_p95_s = 1.162 s`<br>`dropped_turns = 30` | `decision_p95_s = 0.300 s`<br>`pcm_own_p95_s = 0.925 s`<br>`follows_1s_p95 = true` | **通过 `<1.0 s` 实时节拍门禁**；匹配负载 Units 1–6 的 `LLM+TTS+T2W` 总耗时 `801.6–925.7 ms` |
| **首音延迟**（`first_pcm_s`） | `~2.01 s` | `~1.80 s`（`1.798 s`） | `-0.21 s`；单元内 `LLM -> TTS -> T2W` 仍为串行，是下一阶段核心降延迟突破口 |
| **内存占用**（RSS / 峰值 Footprint） | 峰值 `3,987.8 MiB` | 纯音频稳态 `~3.61–3.66 GiB`<br>T2W FP16 峰值 `3,744.6 MiB` | 开启 Token2Mel 运行时 FP16 降低峰值 **`-243.2 MiB`**；开启 F16 视觉 overview 约 `~4.88 GiB` |

### 1.2 各阶段实测热点与已完成项

- **APM & System Prefix KV Snapshot**：双通道快照消除每次重启重算，贡献 `second_ready_ms` 从 `~500 ms` 降至 `~4–5 ms`。
- **LLM**：融合 prefill + 延迟 `[end_token, </unit>]` + `sample_duplex_token_only`；典型单单元耗时：Listen 约 `~164 ms`，Speak（3–6 token）约 `~245–420 ms`。
- **TTS**：Accelerate `cblas_sgemv` + `partial_sort` + 跳过冗余 prefill/EOS，每个 Speak 单元实测节省 `~61 ms`。
- **Token2Wav（当前最大单一耗时段，正常窗口总计 `~346.6 ms -> ~272 ms`）**：
  - **Token2Mel（Metal FP16）**：开启运行时 FP16（`OMNI_T2W_FP16=1`）+ 常驻 Flow Graph + `std::shared_ptr` 共享 `prompt_cache.gguf`，消除 `~270–280 ms` 尖峰并使 p50 从 `168.24 ms` 降至 **`161.61 ms`**（音质 `rms_ratio = 0.9990`, `log_stft_cos_mean = 0.99586`）。
  - **HiFi-GAN Vocoder（CPU 8 线程 + AMX/BLAS）**：开启 `OMNI_VOC_BLAS=1` 后 p50 **`170.0 -> 109.9 ms`**，p95 **`204.8 -> 120.6 ms`**（波形 Pearson `corr = 0.99999991`, SNR `67.4 dB`）。
- **VPM 视觉按需与自适应策略实测（`F1-1a` + `F1-1b`，M5 1-slice F16 overview）**：
  - 按需加载约 **`244–278 ms`**（`+0.95–1.05 GiB`），安全边界卸载仅 **`3.8–4.9 ms`** 并即刻回收 **`~1.05–1.08 GiB`**（含无图闲置自动卸载 `3.76 ms / -1.08 GiB`、透明重载 `264 ms / +1.05 GiB`、压力 `serious` 卸载 `4.88 ms / -1.08 GiB`）；
  - 干净负载下单帧编码 `ms_vpm` 中位数约 **`260–289 ms`**；纯 Listen 1 fps 单元墙钟约 **`501 ms`（RTF `0.50`）**；`throttled`（1 帧/3s）含发声单元中位 **`966 ms`（RTF `0.97`）**；持续 `full` 1 fps 9 单元开启 `overlap_encode=1` 后总耗时 **`7,889 ms -> 7,158 ms`**（`-9.3%`），但单发声+带图单元自身墙钟仍约 **`1,100–1,231 ms`**（发声期自动降频可减少带图发声单元占比，若需发声单帧稳定 `< 1.0 s` 仍依赖 `P1-1` 量化或 `P0-1` 流式流水线）。

### 1.3 已实测排除的负优化 / 已知陷阱（切勿盲目复启）

1. **`GGML_METAL_TENSOR_DISABLE=1`**：在 FP16 Token2Mel 上实测反而回退 **`+9.0 ms`**，必须保持关闭。
2. **完整 DiT 直接编译 Core ML ANE**：在 `verification/duplex-ab/README.md` 实测中触发 `ANECCompile() FAILED (11)`（ANE 实际活跃间隔 `0/25`），完全回落到 CPU 执行（`155.7 ms`），且额外增加 **`+780 MiB` 内存占用与 `3.70 s` 冷启动**，因此保持关闭。注：该实验同时证明**单 DiT block 拆解可无错编译到 ANE**，可作为后续逐块分片实验参考。

---

## 2. 分优先级性能优化清单

> **严格区分依据**：下文所有“当前耗时/内存”均为 M5 实测基线；所有“预期收益”均属工程估算或待验证假设，最终以同负载 A/B 对照及回归门禁为准。

### P0：大幅压缩首音延迟与 Token2Wav 最大耗时段

#### `P0-1`：M1.5 单元内流式流水线（`LLM -> ConditionChunk -> TTS -> T2W`）
- **实测痛点**：当前虽然单元间可有限重叠，但单个 Speak 单元内部仍严格串行——必须等待 LLM 完整生成全部文本 token（`245–420 ms`）后才启动 TTS，再全量进入 Token2Wav，直接推高 `first_pcm_s ≈ 1.80 s`。
- **优化方案**：
  1. 依托独立后的引擎内核（不依赖旧 `omni.cpp` `tts_thread_info->queue`），在 LLM 吐出满足首块切片门限的文本与隐状态（ConditionChunk）后即流式送入 TTS 与 Token2Wav 首窗口（对齐 [StreamingBoundaries.tla](../formal/specs/StreamingBoundaries.tla)）。
  2. 重点权衡首块切片阈值对语调自然度、打断回滚边界（衔接 `F0-2` 的 `KvInterleave`）与首音时间的影响。
- **预期收益（估算）**：`first_pcm_s` **预计可再降 `~300–500 ms`**，直接改善“开口体感延迟”。

#### `P0-2`：HiFi-GAN Vocoder 上下文/计算图复用与非 BLAS 算子剖析
- **实测痛点**：当前上游 `voc_hg2_runner_eval_stream`（参见 [staged-token2wav.inc](../integrations/llama-cpp-omni/staged-token2wav.inc) 与 [vocoder_start.hpp](../integrations/llama-cpp-omni/vocoder_start.hpp)）在**每一个**流式窗口都重新分配一块 `2 GiB` 虚拟 `ggml_init` 上下文、重建计算图与调度器内存，然后才计算 `109.9 ms`（p50）/ `120.6 ms`（p95）。
- **优化方案**：
  1. 将 `voc_hg2_runner` 改造为跨窗口常驻计算图与固定缓冲复用模式，消除每次 eval 的图构造与分配抖动。
  2. 对 `hifigan2` 内部未被 AMX/BLAS 加速覆盖的 `snake1d`、1D 转置卷积与激活算子做逐层 profile，对比 NEON/vDSP 向量化、Metal 还是 Core ML 分区在功耗与耗时上的最优解。
- **预期收益（估算）**：消除周期性 p95 尖峰并压低单窗口 `109.9 ms` 基线，同时减少虚拟内存映射 churn。

#### `P0-3`：Token2Mel DiT（Metal `161.61 ms`）深度优化
- **实测痛点**：Token2Mel 在 Metal FP16 下占正常窗口总耗时约 60%，且 5 步 Euler CFG 目前以 `B=2` 批处理运行完整 DiT 层栈。
- **优化方案**：
  1. **Metal 侧微架构优化**：检查 DiT 内 RoPE、LayerNorm、SiLU/GELU 与小尺寸张量调度开销，评估定制融合 Metal kernel 或 `ggml` graph 批合并。
  2. **算法步数 A/B 评估**：借助 `OD_UNIT_METRICS` 与现有客观声学指标（`rms_ratio`、`log_stft_cos_mean`）+ 盲听评测，验证 Euler `4-step` 相对 `5-step` 在质量无明显退化下的耗时缩减。
  3. **全深度分片 ANE 探针**（探索性）：验证把全深度 DiT 按 block 切分为多个轻量 Core ML 子模块以绕开完整图 `ANECCompile() FAILED (11)`，评估跨子模块数据搬运与内存开销是否合算。
- **预期收益（估算）**：若 4-step 或 Metal 融合成立，Token2Mel 窗口预计可降 `~20–35 ms`；若分片 ANE 成立且内存受控，可把部分 Token2Mel 压力卸载出 GPU，留更多 GPU 周期给 LLM/VPM。

---

### P1：内存大幅压缩与深度流水重叠（支撑 M2 视觉与 iOS）

#### `P1-1`：F16 子模块权重离线量化（Token2Wav / TTS / APM / VPM）
- **实测痛点**：当前除 LLM 主干为 Q4_K_M 外，其余模块体积均按 F16/F32 加载：`audio` 约 630 MB（F16）、`tts` 约 1.1 GB（F16）、`vision` 约 1.1 GB（F16）、`token2wav` 约 876 MB（磁盘 F32 运行时转 FP16）。加载全功能（含视觉）时占用达 **`~4.88 GiB`**，制约 16 GiB Mac 多任务与 8 GiB iOS 真机运行。
- **优化方案**：
  1. `token2wav`（DiT + Encoder + HiFi-GAN）离线转原生 FP16 / Q8_0 GGUF，免除启动期运行时转换和双份暂存峰值。
  2. 分别评测 `tts`、`audio`（APM）、`vision`（VPM）在 Q8_0 / Q6_K / Q4_K 混合量化下的 WER、说话人相似度、声学 STFT 一致性与 OCR/场景理解回归。
  3. 引入按量化等级验证的资产清单后缀策略，确保与 `model-files.hpp` 严格兼容校验。
- **预期收益（估算）**：预计降低稳态内存 **`~1.0–1.5 GiB`**，同步缩短冷加载磁盘 I/O 与 Apple Silicon 统一内存带宽压力。

#### `P1-2`：进一步扩大异步流水线重叠面
- **实测痛点**：`F1-1a` 已验证 `libomni_duplex` 下 `overlap_encode=1` 可与视觉安全共存（APM+VPM Encode 与 CPU HiFi-GAN 声码器并行，9 单元总墙钟 `7,889 ms -> 7,158 ms`），但当前重叠窗口仍仅限于 CPU HiFi-GAN 阶段（10 分钟音频 trace 中仅出现 `73/938` 个 Metal/CPU 重叠点），且旧调试 CLI `run.cpp` 仍禁止 `--overlap-encode` 与视觉并用。
- **优化方案**：
  1. 在 `omni::Runtime` 既有的 `slot_lease`、`epoch` 与单线程原子提交保护下，评估将重叠面扩展到更通用的 `Token2Wav` 与下一单元 `Encode(APM/VPM)` 及受租约门控的 `Prefill` 衔接。
  2. 结合 `P1-1` 量化进一步压低发声期 `1 fps` 单单元尾延迟。
- **预期收益（估算）**：进一步缩短发声期间持续 `1 fps` 的端到端墙钟并提升多模态吞吐余量。

#### `P1-3`：TTS `generate_audio_tokens_local` 采样器复用与 Host 拷贝去重
- **实测痛点**：上游 [omni.cpp](file:///Users/sakura/workspace/llama.cpp-omni/tools/omni/omni.cpp) `generate_audio_tokens_local` 在每个 TTS chunk 内部重复创建与销毁 `common_sampler`，并存在向 Host 同步拷贝 logits 的冗余开销。
- **优化方案**：将其迁移到会话/线程级常驻复用采样器状态（切换/重置会话时仅清状态而不重复 alloc/free），配合 Plan B 新增的 `tts_temperature` 与 `tts_ms` 埋点验证尾延迟改善。
- **预期收益（估算）**：减少长对话与流式小切片模式下的 CPU 分配开销与 P95 抖动。

#### `P1-4`：长会话滑窗因果重算（`PruneKv`）长尾尖峰优化
- **实测痛点**：`F0-2` 落地 `KvInterleave.tla` 严格因果语义后，打断局部回滚仅重算末尾数个单元耗时极低，但默认 4096 上下文水位下第 290 单元触发整窗滑窗淘汰（丢弃 41 个旧单元、批量重算剩余约 `3319` tokens）时，单次因果重算实测耗时约 **`6.567 s`**（虽低频且仍远优于逐单元重算 `>40 s`，但单次会引起明显停顿）。
- **优化方案**：在保证因果一致前提下，评估更紧的默认滑窗工作水位、跨 turn 异步预构建 / 双缓冲 KV 槽位、或针对长距离系统前缀之后的可配置窗口策略，消除 5 分钟量级滑窗触发时的单次秒级停顿。
- **预期收益（估算）**：将长会话单次滑窗淘汰毛刺从秒级压降至亚秒级或后台无感切换。

---

### P2：IPC 与高频多模态帧传输效率

#### `P2-1`：Helper <-> App 批量序列化与可选零拷贝 IPC
- **实测痛点**：[macos/Helper/main.cpp](../macos/Helper/main.cpp) 目前向标准输出二进制流写 PCM 样本时采用逐样本/逐字节 `append_le` 拼接；M2 接入 `1 fps`（甚至更高分片）图像帧后，管道多次拷贝占比将上升。
- **优化方案**：
  1. 在 arm64 小端宿主上将 PCM 与二进制帧头尾序列化改为固定头部 + 批量 `memcpy`，并清理无谓 `std::vector` 临时扩容。
  2. M2 视频接入后若实测帧传递成为热点，评估采用 POSIX 共享内存环形区 / `IOSurface` / XPC 传递图像缓冲区引用，仅在控制管道传输帧元信息。
- **预期收益（估算）**：降低 Helper 与宿主 App 间的内存拷贝 CPU 占比，避免 1 fps 图像数据阻塞控制通道。

---

## 3. 统一的优化验收门禁与回归准则

任何优化合入主干前，均须**同时通过**以下 4 类验证（以 [verification.md](verification.md) 命令为准）：

1. **协议与内存安全门禁**：`ctest --preset native`（或 `debug` / `asan` / `tsan`）全绿、`omni_c_api_probe` 与 `swift test` 全绿、`verify_cpp_traces.py` 及 `check_models.py --mutations` 零违例。
2. **音频/多模态质量门禁**：[verify_native_audio.py](../scripts/verify_native_audio.py) 10/10 通过；若涉及声学算子或量化改动，额外校验参考样本 `rms_ratio`、`log_stft_cos_mean` 与波形相关性/SNR 不劣于阈值。
3. **实时节拍与首音门禁**：610 单元 10 分钟压力测试（`long-kv.py`）保持 `follows_1s_p95 = true`、无持续积压、无 OOM；首音类改动须同负载对比 `first_pcm_s` 与 `unit_metrics` 7 阶段明细。
4. **内存足迹门禁**：实测报告 `helper_footprint_bytes` 稳态与峰值 `phys_footprint`，任何非功能性优化不得造成峰值显存/内存回退。

---

## 4. 优化追踪 Checklist

| 状态 | 编号 | 优先级 | 优化项 | 关键衡量指标 | 前置功能依赖 |
| :---: | :---: | :---: | :--- | :--- | :--- |
| [ ] | `P0-1` | **P0** | M1.5 单元内流式流水线（`LLM -> ConditionChunk -> TTS -> T2W`） | `first_pcm_s`（当前 `~1.80 s`） | `F0-2`（已完成） |
| [ ] | `P0-2` | **P0** | HiFi-GAN Vocoder 上下文复用与非 BLAS 算子剖析 | `t2w_vocoder_ms`（当前 p50 `109.9 ms`） | 无 |
| [ ] | `P0-3` | **P0** | Token2Mel DiT Metal 融合 / 步数 A/B / 分片 ANE 探索 | `t2w_mel_ms`（当前 p50 `161.61 ms`） | 无 |
| [ ] | `P1-1` | **P1** | F16 子模块权重离线量化（Token2Wav / TTS / APM / VPM） | 稳态/峰值内存（当前 `3.57–4.88 GiB`）与 `ms_vpm` | `F1-1a/b`（已完成；按 App 反馈拉动） |
| [ ] | `P1-2` | **P1** | 扩大异步流水线重叠面（超出 CPU HiFi-GAN 窗口） | 持续 `1 fps` 发声期吞吐与 `follows_1s_p95` | `F1-1a`（已完成） |
| [ ] | `P1-3` | **P1** | TTS `generate_audio_tokens_local` 采样器复用与拷贝去重 | `tts_ms` 均值与 P95 抖动 | 无 |
| [ ] | `P1-4` | **P1** | 长会话滑窗因果重算（`PruneKv`）长尾尖峰优化 | 滑窗触发单次重算耗时（当前 default 水位约 `6.567 s`） | `F0-2`（已完成） |
| [ ] | `P2-1` | **P2** | Helper <-> App 批量 `memcpy` 与 M2 图像帧零拷贝 IPC | Helper/App 帧传输 CPU 与延迟 | `F1-1a`（已完成；按 App 实测拉动） |
