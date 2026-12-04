# macOS 原生 duplex A/B

比较同一 MiniCPM-o 模型的**两条完整调用路径**，不是比较 GEMM、token/s，也不是对回答内容打分。A 用锁定上游的公开 session API、原生 encoder/LLM/TTS/T2W 线程与 `audio_output_cb`；B 是本项目的 `omni_audio_run --session`。两个 worker 都由同一 Python 调用方启动，不计入不同 GUI、Swift、网络或声卡的成本。上游已有 `perf-duplex.cpp` 提供了 push/result/PCM 的测量方式，但其 CLI 没有音频专用模式、匹配全部采样设置或定时打断的选项；这里仅替换客户端，不修改 A 库。

从仓库根目录在项目 devShell 中执行（构建 B 见主 README）：

```sh
bash verification/duplex-ab/build-stock.sh ../llama.cpp-omni build/ab-stock
args=(--stock build/ab-stock/stock-client --staged build/native/omni_audio_run
      --upstream ../llama.cpp-omni --model "$MODEL")
python3 verification/duplex-ab/run.py "${args[@]}" --rounds 1 --units 8 --output build/ab-smoke
python3 verification/duplex-ab/run.py "${args[@]}" --output build/ab-full
python3 verification/duplex-ab/summarize.py build/ab-full build/ab-results.json
python3 verification/duplex-ab/run.py "${args[@]}" --units 8 --prefix --output build/ab-prefix
```

每个会话启动新进程，以 `ready` 为时钟原点。从第 1 秒开始每秒释放一帧，重复五次“两段 16 kHz WAV + 十秒静音”。生产时钟不等推理完成；A 直接 `push_frame`，B 要等 `awaiting_input`。两组均保留各自实际的文件写入。无打断和在第 3.75/6.75 秒发起打断的场景分别比较，每组每边五次，轮换先后。校准组发现上游在第 13.75/37.75 秒已不发声，故正式打断组选用共同发声区间；校准和 8 秒冒烟不纳入统计。

- `first_pcm_s` 是第一个输入就绪到**调用方收到音频通知**；A 的通知来自 PCM 回调，B 在 PCM 通过提交点并刷新可读 WAV 后通知。1 秒进帧等待不计入。不要把 LLM 决策当语音。
- `decision_p95_s` 是每次运行内的“文件到达 → 调用方看到对应 LLM 决策”，含排队时间。`pending_decisions_peak` 数已释放但未收到决策的单元，含在途单元，不是某个内部队列的深度。B 打断时可能按设计不交付被取消的旧文本；此时从 Runtime 终态核对 admitted/committed，不从 UI 决策数推算丢帧。
- `audio_s` 按实际交付样本数 / 24000。A 的 PCM 回调没有输入 ID 或 epoch，不按索引硬配帧，也不把打断确认后的第一个回调认定为新代次。上游只发送原生 break 信号并通知文本等待者，不在客户端跨线程写 LLM 的非原子轮次字段；不是 HTTP 端点基准。
- `worker_cpu_s` 为子进程全生命周期 user+system CPU 秒，不含 GPU 时间；`host_cpu_s` 为单独记录的共同驱动 CPU。`ri_phys_footprint` 每约 200 ms 采样：`peak_mib` 为全程采样最大值；`steady_mib` 为 ready 后 5 秒到退出的样本中位数，不是独立 GPU 显存或系统总 RAM。
- `remaining_s` 从最后输入就绪到进程 stdout EOF。上游使用默认的 drain（约 3 秒连续空闲确认），B 已知最后一个输入并显式冲刷尾音。这个数字不能解释为最后一个模型 kernel 的运行时间。
- `events.ndjson`、`resources.json`、`debug.log` 和 `result.json` 按运行分目录保存。复核总输出时优先比较时长与 Speak/Listen 记录，工作量不同的组不直接归因于调度提速。

### 本机正式对照（M5，32 GiB，macOS 27.3）

原版 checkout `7bee43349f06c1ba979b1e36fb2a3e914ae24ab0`；两套独立 Release 构建均为 Metal / CoreML OFF，LLM Q4_K_M、参考音色相同，`n_ctx=4096`、`n_predict=32`、seed 42、CPU 线程参数 4、GPU layers 99、初始强制 Listen=0、关闭滑窗。Token2Wav 日志均为 MTL0、vocoder 为 CPU。B 是当前 staged 工作树（含 hidden-state 释放及打断先于诊断 I/O 的修复），并非另一个推理库。下表不含冒烟；每格是各组无打断 5 次的中位数，方括号为运行间最小/最大值。完整配对数据见 [results-m5.json](results-m5.json)。

| 指标 | A：上游原生会话 | B：当前核心 |
|---|---:|---:|
| 创建进程 → ready（s） | 2.039 [1.980, 2.062] | 1.728 [1.680, 1.738] |
| 首个输入可用 → 首段 PCM（s） | 1.968 [1.961, 1.977] | 2.011 [2.001, 2.078] |
| 同一起点 → 已交付 4.84 s PCM（s） | 6.049 [6.036, 6.070] | 6.317 [6.242, 6.492] |
| 输入 → LLM 决策，每轮 P95（s） | 0.399 [0.398, 0.405] | 2.263 [2.093, 2.588] |
| 等待决策的单元峰值（含在途） | 1 | 3 |
| Speak 次数 / 交付语音（s） | 7 / 6.60 | 43 / 43.20 |
| 子进程生命周期 CPU 秒 | 12.40 [12.02, 13.24] | 64.38 [63.64, 64.86] |
| 稳态物理占用（MiB） | 3,178 [3,176, 3,179] | 3,654 [3,653, 3,657] |
| 进帧期间采样峰值（MiB） | 3,218 [3,216, 3,223] | 3,666 [3,666, 3,858] |
| 包括加载的全程采样峰值（MiB） | 5,702 [5,360, 7,928] | 3,666 [3,666, 3,858] |

五对的前 6 帧文本和决策均一致，之后输出分歧。A 跑的是 fused prefill 和多线程流水线，B 逐阶段同步、保留事务和完整轨迹；这是路径对照而非单变量实验。上游日志直接显示，第四个 LLM decode 从 `12:37:22.212` 持续到 `.576`，前一窗口的 T2W 在 `.293` 完成；B 要等待当前输入全部阶段才接纳下一个输入。上游的全程内存采样峰值五次均落在 ready **之前**，不能解释为运行态需要 5.7 GiB；同理 B 的高总 CPU 秒也不能解释为等量推理慢五倍。

**等交付量补测（独立 5 对）。** 继续定速释放前 6 个输入，但不向 worker 提交第 7 个，直到取得全部 6 个决策和 116,160 帧 PCM。五对逐帧文本与决策均一致；不要求 PCM 字节一致。CPU 取 `proc_pid_rusage` 从 ready 到该交付点的 user+system 差值，用 Mach timebase 换算为秒，不含加载。A/B 的 CPU 中位数分别为 **7.41 [7.14, 7.91] / 7.28 [7.24, 7.62] 秒**，范围重叠。首个输入就绪到交付的墙钟为 **6.046 [6.034, 6.064] / 6.375 [6.358, 6.502] 秒**；交付点 footprint 为 **3,214 / 3,655 MiB**。见[逐对记录](prefix-m5.json)。

**打断结果需区分帧失败和进程崩溃。** B 五次均正常关闭、账本结算 60 个输入，两次打断后没有旧 epoch 的 PCM 交付。10 次确认的中位数 4.74 ms（0.66–7.62），确认到新代次首个 PCM 中位数 1.55 s（1.53–1.56）。A 按上游 profiler 的严格验收规则，五次均在第一次确认之后未通过；后四次记录的 exit 4 是测量客户端主动结束，首轮未保留退出码。失败不计性能分，也不是五次引擎崩溃。另一次不计时诊断仅改变客户端处理失败帧的策略：`wait_next_frame` 取到了第 4 帧，但 `ok=false`；继续投料后收到了 59 次正常决策、1 次失败结果、两次打断确认，工作进程正常退出。A 回调没有代次标签，不能证明确认后的实际 PCM 是否属于新轮次。本对照没有测扬声器静音或原版 HTTP/WS 的恢复策略。

### 分清 prefill 差异与设备调度

**三路数值对照。** 同一参考音色，两秒公共语音 + 十秒静音。A 使用原生 fused prefill；A′ 保留同一份诊断库、权重、种子和上游线程，仅强制走 `duplex_do_prefill_one` 这个已有的 split fallback；B 使用 staged 的 `<unit>` token 与音频 embedding 分段 prefill。三路都记录进入采样器之前的 logits、采出的 token 及 hidden；不把写张量时测到的时间当作性能数据。[本机数值与 trace 摘要](prefill-metal-m5.json)。

| 边界 | A 与 B | A′ 与 B |
|---|---|---|
| APM 输出（参考音色 + 12 个输入） | 13/13 逐字节相同 | 13/13 逐字节相同 |
| 首次采样前的 151,748 个 logits | 最大绝对差 0.10118，RMS 0.02435 | 相同；前 48 次抓取的 logits、hidden 也均逐字节相同 |
| 采样及面向调用方的结果 | 第 32 个采样 token 开始不同（1773 / 31235）；第 7 个输入首次出现文字差异 | 全部 60 个采样 token、12 个输入的决定和文本相同 |

这把该用例的 LLM 输出分歧定位到了 **prefill 方式**；尚未分别消融「预先解量化 `<unit>` embedding」和「一次而非两次 forward」的贡献，也不判哪条路径文本更好。额外完整 60 帧运行中，A′ 与已有 B 基线逐帧文字、Speak/Listen **60/60 相同**；交付时长仍有差异（A′ 44.56 s，B 43.20 s）。声学层需单独对齐：同一首个发声条件块，A′ 传入 `generate_audio_tokens_local` 的条件长度为 3、B 为 2；stock duplex 调用者已追加 `audio_bos_embed`，而被调函数内部还会追加。先核对条件张量、声学 token 与尾窗，不要直接在 B 补一个 BOS 或从时长推断听感。

复现（macOS / 项目 devShell，独立空输出目录；先完成上面的两套 Ninja 构建，配置 `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`）：

```sh
python3 verification/duplex-ab/build-probe.py --stock build/ab-stock --staged build/native --output build/probe-libs
python3 verification/duplex-ab/compare-prefill.py "${args[@]}" --libs build/probe-libs --output build/probe-run
```

探针只对复制出的 TU 重编译，并复用对应构建的对象和链接选项；`DYLD_LIBRARY_PATH` 仅为子进程选诊断库。张量仅留在本地试验目录，不能用私有麦克风数据作为公开 fixture。

**Metal/CPU 重叠另测。** 对两个未插探针的 worker 各录一次 `Metal System Trace`：两个 WAV 接四个静音单元全部预先可用，A 通过 stdin 给六次 `next`，B 直接使用文件 `--stream` 路径，不播放。按目标 PID 对 `metal-gpu-intervals` 表的 `Active` 区间取并集，与同一 trace 中栈含 `voc_hg2_runner_eval_stream` 的 CPU 采样点相交。A 有 **574/915** 个点重合，B 为 **0/947**。这是 CPU 声码器运行时是否有同一进程 GPU 工作的直接证据，不是 GPU 占用率或可以省下的毫秒数；两实现末尾冲刷也不同。对 `xctrace export --toc`、`--xpath` 导出的 `metal-gpu-intervals` 与 `time-profile` 三个 XML，运行 `python3 verification/duplex-ab/metal-overlap.py TOC.xml GPU.xml CPU.xml` 可复核。

**分段计时。** 对未插探针的 B 单独设置 `OMNI_T2W_PROFILE=2`：10 个普通完整窗口（28 个输入 token，交付 24,000 帧，排除首短块与末尾 flush）的中位数为 Token2Mel **174.1 ms**、CPU HiFi-GAN **172.2 ms**、整窗 **346.6 ms**。

### 只改变调度：CPU 声码器与下一帧 APM

同一个 Release worker，加或不加 `--overlap-encode`。CPU 声码器进入实际 graph compute 时才允许接纳已经可用的下一帧；下一帧的 LLM 不会越过上一帧的输出提交。一次只增加一个 Encode job，播放、模型、采样和 epoch 语义均不变。参见[后端契约](../../docs/backend-contract.md#1-单控制线程所有权)及[会话协议](../../docs/session-protocol.md#进程协议-v1)。默认仍为串行。

```sh
python3 verification/duplex-ab/overlap.py --staged build/native/omni_audio_run \
  --upstream ../llama.cpp-omni --model "$MODEL" --output build/overlap-ab
```

每侧 5 次，先后交替。同一时钟发布 24 个一秒单元，无声卡、无 profiler；每对要求文本、决策、音频通知范围和最终 WAV **逐字节不变**。`encode_during_t2w` 是控制轨迹交叠计数；物理重叠另用上节的 Metal/CPU 方法核对。打断与收尾由 `scripts/verify_session_host.py` 独立验证。

**M5 实测。** 5 对均通过逐字节 WAV 核对，每边每次交付 576,000 帧，开启后每次有 21 个 Encode 提前启动。下表中括号为跨运行最小/最大值；[逐对数据](overlap-m5.json)。

| 指标 | 串行 | 重叠 |
|---|---:|---:|
| 首 PCM（s） | 1.991 [1.983, 2.019] | 1.996 [1.988, 2.006] |
| 输入 → PCM P95（s） | 2.158 [2.137, 2.294] | 1.573 [1.385, 1.611] |
| 输入 → LLM 决策 P95（s） | 1.574 [1.570, 1.716] | 0.984 [0.815, 1.019] |
| 等待决策的单元峰值（含在途） | 2 [2, 2] | 1 [1, 2] |
| 生命周期 CPU 秒 | 36.71 [36.27, 37.08] | 36.97 [36.18, 37.45] |

单独录制同一 worker 的六个已就绪输入，两次输出均为 127,680 帧且 WAV 相同；同进程 GPU 活动与 CPU 声码器的采样交点从 **0/936** 增至 **73/938**。首音不受下一帧加速，收益主要来自流式积压减少。生命周期 CPU 与峰值内存没有可辨的改善，未测耗电。两在途时 `finish` 会保留预取输入；`interrupt` 会抑制旧 PCM、按新代次提交后续语音；Swift 的活动超时仍生效。

### 生产账本与 turn 级滑窗：10 分钟定速投料

```sh
python3 verification/duplex-ab/long-kv.py --staged build/native/omni_audio_run \
  --upstream ../llama.cpp-omni --model "$MODEL" --output build/long-kv
```

默认每秒释放 1 个公开 fixture，共 610 个单元，启用 APM/声码器重叠。通过保留 WAV 交付的 P0 文件会话驱动生产滚动账本，不录制全量 TLC 快照、不使用声卡。`summary.json` 记录系统保留长度、真实淘汰点、决策 P95 和等待决策峰值；测试检查所有输入按序结算、WAV 匹配、真实整轮裁剪及 KV 降至低水位。P95 目标是否达成单独报告，不把这项文件投料当作 Finder / AEC / 音频路由验收。

**M5 单次长测（2026-12-04）。** 610 个输入全部按序结算，交付 224 秒语音；系统前缀 82 token 保持不变，9 次裁剪降至低水位，共淘汰 30 个完整轮次、376 个单元。定速释放抖动最大 7.5 ms，决策 P95 **1.162 s（未过 1 s 目标）**、待决策峰值 2，末单元释放后 0.418 s 关闭。93 个超过 1 s 的决策都紧跟前一输入的 T2W，只有 5 个恰好是整轮裁剪点。本次证据可将下一次性能诊断聚焦到上一单元发声期间的准入与阶段交接，不能单凭相关性把时延归因给某个 kernel。

### 文件视觉输入：同一句话，换图是否改变回答？

用 macOS `say`（Tingting）生成一次“画面是什么颜色？”，分成 2 个一秒的 16 kHz 单声道单元，再接 6 个静音单元。每秒投递一次，第二单元可附 448×448 全红或全蓝 PNG，其余单元无图。A 通过原生 `OmniDuplexFrame.img_fname` 投递；B 用 `--input WAV --image PNG`。两侧都使用官方视觉 GGUF、单 overview、相同参考音色、seed 和采样设置；B 仍使用分段 prefill，**未**强制模型开口或修改提示词。该用例用可判定的颜色测试视觉条件，不衡量复杂画面理解能力。

```sh
# macOS，重新构建上节的 stock-client 与当前 staged worker 后
python3 verification/duplex-ab/vision-pair.py "${args[@]}" --output build/ab-vision
```

**M5 实测（每格一个 8 秒会话，并非长期视频基准）：** 两个引擎无图都答“画面是绿色的”（无画面时的猜测），红图均答“画面是红色的”，蓝图均答“画面是蓝色的”。六场均产生非静音 PCM。每个附图会话仅编码一次图像，无图的 B 与本次改动前相同输入的 8 个决定/文本和整个 WAV 字节一致。

| 输入 | 上游 / B 首 PCM，自第一个输入可用起（s） | B 输入 → 对应 PCM P95（s） | B 稳态物理占用（MiB） |
|---|---:|---:|---:|
| 无图 | 2.09 / 2.14 | 1.14 | 3,614 |
| 红图 | 2.20 / 2.48 | 1.54 | 4,879 |
| 蓝图 | 2.22 / 2.51 | 1.56 | 4,879 |

最终六场等待决策的输入峰值（含在途）均为 1。上游 PCM 回调没有输入 ID，因此不报告按输入归属的 PCM P95。附图时回复和语音长度也变了，不能把端到端差值都算作 VPM 耗时；此处 B 的 APM/VPM 依次执行，未开跨输入 overlap。另一个绑定时机对照：红图只放在问题的**第一秒**时，两侧均完成 8 次 Listen、没有语音；这是合法结果，不是丢图的证据。**不要用“有图却没讲话”判协议失败，也不要用“有回答”代替识色验证。** [逐场数据](vision-pair-m5.json)。

另经实际 Swift `SessionSupervisor` 验证：损坏的 PNG 在 Encode 阶段报错，会话隔离并以 `outcome=failed` 结束，交付 0 帧；同一宿主随后启动新会话，正确回答红色并交付 55,680 帧可读 PCM。故障和重启后的正常 Runtime 轨迹均通过 TLC 重放。

### ANE 候选：只替换 Token2Mel 的 DiT estimator

锁定上游已提供 `--t2w-coreml` 的 DiT 接口；保留 GGUF encoder、五步 Euler/CFG 和 HiFi-GAN。首个实验用 **独立的 stock 会话**，不混入 staged 的重叠开关或不同 prefill。已核对 [官方 GGUF 清单](https://huggingface.co/openbmb/MiniCPM-o-4_5-gguf/tree/47eeee5b877167846601d816a192f9a2ee62fc25) 没有 DiT Core ML 包，故用同一模型的官方 PyTorch 权重自行导出。定长 ABI 通过验证，上游真实 Q4_K_M 会话执行了 DiT `predict`，没有回退 GGUF。不是替换权重、模拟 ANE 或空跑编译。

**复现导出与验证。** `FLOW_PT` 取 [官方固定版本的 `assets/token2wav/flow.pt` 与 `flow.yaml`](https://huggingface.co/openbmb/MiniCPM-o-4_5/tree/503e754207c94da6bb26850b4469f367c9ea3582/assets/token2wav)（`flow.pt` SHA-256 `15ccff24256ff61537c7f8b51e025116b83405f3fb017b54b008fc97da115446`）。`DIT_PY` 为 [minicpmo-utils 1.0.7 sdist](https://pypi.org/project/minicpmo-utils/1.0.7/#files) 中 `src/stepaudio2/cosyvoice2/flow/decoder_dit.py`，仅复用 estimator 实现。独立 Python 3.12 环境实测 Torch 2.9.0、Core ML Tools 9.0、einops 0.8.1；这些不是 worker 的依赖。将 `OUT` 和 `STOCK_COREML_BUILD` 设为不同的新目录：

```sh
mkdir "$OUT"
python3 verification/duplex-ab/export-dit.py "$FLOW_PT" "$DIT_PY" "$OUT/dit.mlpackage"
xcrun coremlcompiler compile "$OUT/dit.mlpackage" "$OUT"
DIT_MLMODELC="$OUT/dit.mlmodelc"
xcrun swiftc verification/duplex-ab/dit-preflight.swift -o build/dit-preflight
build/dit-preflight "$DIT_MLMODELC" # 检查固定形状、数据类型和首选设备；不是执行 trace

SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" ENABLE_COREML=ON \
  bash verification/duplex-ab/build-stock.sh ../llama.cpp-omni "$STOCK_COREML_BUILD"
python3 verification/duplex-ab/dit-ab.py --stock "$STOCK_COREML_BUILD/stock-client" \
  --dit "$DIT_MLMODELC" --model "$MODEL" --upstream ../llama.cpp-omni --output "$OUT/dit-ab"
```

用一个新目录编译，避免上游加载器复用同名旧 `.mlmodelc`；本实验生成的模型要求 macOS 15+。上游的 `llama-omni-test-t2w-dit-ane` / `llama-omni-test-t2w-ane-end2end` 也构建验证了入口，但它们还要求固定的真实逐步参考向量（上游所引用的导出/向量脚本没有入库）。`dit-ab.py` 用真实会话给出文本和交付帧数的工作量校验，不等于逐步数值或盲听验收。

每个普通窗口要预测 5 次，桥接的 FP32 attention 输出每次 75 MiB，合计 **375 MiB/窗的主机目标写入量**（源码计算，不是实测总线流量）。`OMNI_T2W_DIT_PROF=1` 在独立诊断跑中可以拆分 `predict` 与输出回写。`CPUAndNeuralEngine` 配置和 `MLComputePlan` 首选设备都不证明实际执行位置；用 `Core ML` trace 的预测与 ANE 硬件轨确认实际落点。

**M5 实测：Core ML 路径可运行；不能认定在 ANE 执行。** 首选计划列出 968 个 ANE 操作，但真实会话的 Cold trace 报 `MILCompilerForANE ... ANECCompile() FAILED (11)`。随后 25 次 Core ML 预测成功；导出的模型活动表没有可归因于本模型的预测记录，硬件区间也不足以归因。相同模型包的 CPU-only 诊断对照，单步 `predict` 中位数约 23.6 ms，`CPUAndNeuralEngine` 配置约 25.0 ms、输出回写约 1.5 ms（每侧一次会话，35 次调用）。这些证据不支持宣称 ANE 已接管。

以下是 5 对交替运行的**路径对照**，每个会话 8 个定速输入，7 次交付共 6.60 秒，决定、文本和输出帧数相同；不是同一波形或音质证明。普通窗口 P50 在每个会话先取 5 窗的中位数。括号为运行间范围；[逐对数据](dit-coreml-m5.json)。

| 指标 | Metal/GGUF | Core ML（请求 ANE） |
|---|---:|---:|
| Token2Mel 普通窗（ms） | 172.5 [172.2, 175.7] | 155.7 [151.8, 156.5] |
| 整个 T2W 普通窗（ms） | 350.0 [345.8, 357.1] | 332.7 [326.2, 350.7] |
| 首 PCM，不含加载（s） | 1.972 [1.951, 1.998] | 1.998 [1.967, 2.092] |
| warm 新进程到 ready（s） | 2.231 [2.131, 2.365] | 3.701 [3.541, 3.824] |
| 稳态物理占用（MiB） | 3,212 [3,212, 3,215] | 3,992 [3,991, 3,993] |

现阶段不替换默认 Metal 路径。Core ML 的稳定收益只出现在 Token2Mel 这一段，未转化成可见的首音改善，启动和内存反而增加。下一步先缩小 ANE 编译失败的模型边界、取得能归因到实际推理的硬件证据，再做固定真实张量的数值、听感、跨窗和尾部验收。能耗未测：本机无提权运行的 `powermetrics` 返回 `powermetrics must be invoked as the superuser`，CPU 秒不能代替焦耳数。

#### ANE 编译边界：固定真实张量

从同一公开 WAV 会话采集第 0、6 次预测（零基）的 8 个输入及 3 个 Core ML CPU-only 输出。有效 attention 历史分别为 302、358 帧；第二组已有非零 Euler timestep。C++ 抓取与 Python 在同包 CPU-only 上重放逐字节一致。Torch FP32 的融合与显式 attention 对这两组全部输出的相对 RMS 差不超过 **8.0×10⁻⁷**；两个 FP16 Core ML 导出在 CPU-only 上的相对 RMS 差不超过 **9.3×10⁻⁴**。这验证改写没有换权重或丢输入，不是整段语音等价证明。

| DiT 图 | `CPUAndNeuralEngine` 观测 | 预测与 ANE 硬件区间相交 |
|---|---|---:|
| 16 blocks，600 cache，融合 SDPA | `ANECCompile() FAILED (11)`；`live input tensor … not used in network` | 0/25 |
| 16 blocks，600 cache，显式 matmul/softmax | 同一上层失败；编译服务报 `Dim order` / `MirInfo` 传播失败 | 0/25 |
| 16 blocks，384 cache，融合 SDPA | 只去掉全屏蔽尾部，两个 CPU-only 向量与裁剪后的原参考一致；仍报原来的 `live input tensor` 错误 | 0/25 |
| 1 block，600 cache，融合 SDPA | 仍报 `live input tensor` 错误 | 0/25 |
| 1 block，600 cache，显式 matmul/softmax | **未记录编译失败；硬件表记录了该模型名的 `AneInference Load: cached`** | 0/25 |

CPU-only 负对照为 0/25。全深度的展开版确有 32 个 matmul、16 个 softmax、无 `scaledDotProductAttention`，所以不是导出器把消融重新融合掉。384-cache 请求 ANE 的配置虽返回 25 次结果，数值门槛 `max|Δ|≤0.07` **未通过**（最大 0.133），未降低门槛或重计。单 block 是保留真实首层权重、输入/输出投影的编译探针，不等价于 16 层语音模型。命名加载不等于预测执行，硬件轨也不是完整的进程归因；本轮没有确认任何 DiT 预测落到 ANE。下一步以单 block 展开版作为设备测量的起点，取得预测期间可归因的硬件信号，再增加 block 数，而不是直接改默认后端或继续盲调 cache 宽度。[逐张量与 trace 摘要](dit-boundary-m5.json)。

复核入口（使用上节同一套 `STOCK_COREML_BUILD`、官方模型包及 Python 环境）：

1. `python3 verification/duplex-ab/build-dit-probe.py --stock "$STOCK_COREML_BUILD" --output "$OUT/probe"` 生成独立 dylib。在运行 `stock-client` 的子进程环境中仅为诊断设置 `DYLD_LIBRARY_PATH="$OUT/probe"`、`OMNI_DIT_CAPTURE`（已存在空目录）、`OMNI_T2W_DIT_COMPUTE_UNITS=cpu`、`AB_DIT_MODEL="$DIT_MLMODELC"`；在上节公共测试 WAV 两帧后追加四帧静音，逐帧给 `next`。采集数据只留本地，不采集或提交私有麦克风内容。
2. 在同一导出命令加 `--attention decomposed` 生成全深度展开版，编译后用 `dit-numerics.py --checkpoint "$FLOW_PT" --implementation "$DIT_PY" --vectors "$OMNI_DIT_CAPTURE" --fused "$DIT_MLMODELC" --decomposed "$MATH_MLMODELC" --report "$OUT/numerics.json"` 回放。`--cache-frames 384` 和 `--blocks 1` 仅用于独立 `llama-omni-test-t2w-dit-ane`，**不兼容生产会话的固定 16×600 缓冲**。前者须将 attention 输入/参考输出及掩码沿时间截到 384/440（确认被截输入全部为 `-10000` mask）；后者取头两个 CFG batch/cache 项，用对应单层 Torch FP32 输出作参考，不能拿 16 层输出作比较。
3. 不设置 `OMNI_DIT_CAPTURE`，用诊断 dylib 对固定向量运行 `llama-omni-test-t2w-dit-ane --mlpkg MODEL.mlmodelc --vec-dir VECTORS/6 --repeat 25`，分别请求 CPU 和 CPU+ANE。用 `xctrace record --template 'Core ML' --instrument 'Points of Interest'` 记录；导出 `--toc`、`os-signpost` 和 `ane-hw-intervals`，用 `dit-trace.py TOC SIGNPOST_XML HW_XML` 检查进程内预测区间和硬件标签。重复导出的 signpost 按同一 PID、ID、类型及时刻去重。诊断记录不作为速度或功耗基准。
