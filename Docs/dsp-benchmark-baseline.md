# TwillMove macOS DSP 持续压测基线与实时安全分析报告

> **对比基线**：Baseline `fa07313` (`v1.0.3`, 自动创建并销毁的临时只读 `git worktree`) vs Candidate `e10b901`（`chore/sync-0.9.6-to-0.11.0-and-dsp-harness` `HEAD`，含 Stage 1B 全部 7 项安全上游移植 + Round 2 审查修复 `fab6590`、`05511a1`、`e10b901`）  
> **机器可读原始数据**：[`Docs/dsp-benchmark-baseline.json`](dsp-benchmark-baseline.json)（`candidate` / `asan_ubsan` / `tsan` 三者均精确对齐 `e10b901`）  
> **压测源码与脚本**：`tests/bench/dsp_bench.cpp`、`tests/bench/RtAllocTracker.h/.cpp`、`tests/bench/targets.cmake`、`tests/bench/baseline_driver/CMakeLists.txt`、`tests/bench/run_bench_and_sanitizers.sh`

---

## 1. 测试环境与可复现执行方式

| 项目 | 配置详情 |
| --- | --- |
| 宿主机 CPU / 内存 | Apple M4（10 核逻辑处理器，16 GB 统一内存，macOS ARM64，空闲 P 核状态） |
| 编译器与优化参数 | AppleClang 21.0.0，Release 严格统一 `-O2 -DNDEBUG -Wall -Wextra -fno-exceptions -fno-rtti` |
| 采样率与调度网格 | `48,000 Hz`，`Engine::kSubBlock = 12` 帧（`0.25 ms`）；测试块长 `512`（预算 `10.667 ms`）与 `1024`（预算 `21.333 ms`） |
| Apples-to-Apples 机制 | 脚本默认基于 `TWILL_BASELINE_REF=fa07313` 通过 `mktemp -d` 自动创建临时只读 `git worktree`（退出时 `trap` 自动清理，零个人路径硬编码），经 `tests/bench/baseline_driver/CMakeLists.txt` 与候选版使用完全一致的 `dsp_bench.cpp`、`RtAllocTracker.cpp`、`HeadlessHarness.cpp` 及 `-O2 -DNDEBUG` 参数编译并连续执行 |
| RT 堆分配监测 | macOS `libsystem_malloc` 官方钩子 `malloc_logger` + `pthread_self()` 无锁线程判定（规避 macOS ARM64 `thread_local` TLV 首次初始化递归）；通过 `NonRtThreadGuard` 精准排除并发 UI/后台线程，使**音频回调线程与全部 `Engine::worker_main` 辅助线程**在全部场景下均受严格 0 分配门禁；启动前强制执行 `self_test_rt_alloc_tracker()` 验证 C++ `new[]`、C `malloc`、C `calloc`（`MALLOC_LOG_TYPE_CLEARED = 64u`）及 `NonRtThreadGuard` 排除均生效 |

### 一键复现命令

```bash
# 完整执行 Baseline (fa07313) vs Candidate (HEAD) 对比 + ASan/UBSan + TSan 并生成 Docs/dsp-benchmark-baseline.json
tests/bench/run_bench_and_sanitizers.sh --all

# 仅跑 Candidate Release / 仅跑 Sanitizers（可选设置 TWILL_BASELINE_REF 或 TWILL_BASELINE_SRC）
tests/bench/run_bench_and_sanitizers.sh --candidate-only
tests/bench/run_bench_and_sanitizers.sh --sanitizers-only
```

---

## 2. 核心结论摘要

1. **Stage 1B + Round 2 性能零回归（Apples-to-Apples 极高一致性）**：在空闲 Apple M4 P 核上连续执行全部 7 组持续压测场景（累计 > 11,500 个真实音频回调块、> 133 秒模拟音频），Candidate (`e10b901`) 相对 Baseline (`fa07313`) 的均值实时预算占比差值仅 **`+0.06% ~ +0.14%`**（单块约 `6–18 µs`），处于热频与系统测量噪声范围，无任何 DSP 性能回归。
2. **实时音频线程与全部 Worker 线程零堆分配（0 allocs / 0 bytes）**：经自检通过的 `RtAllocTracker` + `NonRtThreadGuard` 实测，Baseline 与 Candidate 在全部 7 组场景的 `Engine::render()` 回调及 `Engine::worker_main` 并行渲染期间均保持 **`rt_alloc_count = 0`、`global_alloc_count_during_rt = 0`、`rt_alloc_bytes = 0`**（所有场景均已严格接入 `failures` 门禁），且 **0 次 NaN / Inf**。
3. **持续重采样稳定性与内存收敛**：24 轮连续 `bounce to slicer`（12 次）与 `bounce to sampler`（12 次）全链路压测中，24/24 成功、**0 次帧长偏差**、**0 个停播残留声部（dangling voices）**、块耗时漂移仅 **`-0.030%`**。首轮冷启动升温（23.86 → 29.16 MB）后，后续 22 轮（累计重采样 > 25 MB PCM）稳态增长斜率仅 **`+0.041 MB/iter`**（`App::free_unused_samples()` 正常回收旧 PCM，残留增量来自 `EditHistory` Undo 元数据）。
4. **Sanitizer 全绿通过（全部针对 `e10b901`）**：
   - **ASan + UBSan**（`-fsanitize=address,undefined -fno-sanitize-recover=undefined`）：`twill_tests`（184 测试 / 0 失败）、`twill_headless_tests`（896 检查 / 0 失败）、`twill_dsp_bench --mode asan` 全部 **Exit Code 0**。
   - **TSan**（`-fsanitize=thread`）：多核 `workers=3` + 并发三线程 `control_storm_mt_w3`（7,858 次 Macro 更新、1,965 次 Fill 切换、655 次 Snapshot 提交、393 次 MusicCapture 循环、3 次并发后台离线 Bounce）**Exit Code 0，零数据竞争、零死锁**。
5. **高价值结构性 RT 隐患发现**：静态审计结合结构体尺寸实测发现 `sizeof(Engine) = 607,616 B`（~593 KB），且 `Engine::adopt_inserts()` (`src/engine/Engine.cpp:2221`) 在轨序重排时会直接在**音频回调线程栈上拷贝 `145,152 B`（141.8 KB）的 `track_inserts_`**；此外 macOS/Plugin 构建下 `wake_mutex_` 仍在 RT 线程内加锁，以及 `Wash`（128 KB）/ `reset()`（256 KB）/ `reverb_lofi`（64 KB）在回调内同步清零大缓冲，在 TrimUI Brick Pro (Cortex-A53) 上存在单块毛刺风险。

---

## 3. Baseline (`fa07313`) vs Candidate (`e10b901`) 实测对比总表

> **预算基准**：`block=512 @ 48 kHz` → **`10,666.7 µs`**；`block=1024 @ 48 kHz` → **`21,333.3 µs`**。所有百分比均为 `block_time_us / budget_us * 100%`。

### 3.1 全场景实时预算占用与尾延迟对比

| 场景 (`block`, `workers`) | 模拟时长 / 块数 | 版本 | avg (%预算) | p95 (%预算) | p99 (%预算) | p99.9 (%预算) | max (%预算) | 最坏余量 | RT/Global Alloc | `phys_footprint` | Δavg | Δp99 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **heavy_polyphony_b512_w0** | 20.0 s / 1875 | Base `fa07313` | 2.37% (253 µs) | 2.68% | 2.82% | 3.07% | 3.12% | 96.88% | 0 / 0 | 19.50 MB | — | — |
| *(8 轨全引擎 + 7/8 + 70% Swing)* | 20.0 s / 1875 | Cand `e10b901` | 2.43% (259 µs) | 2.72% | 2.83% | 2.99% | 3.03% | 96.97% | 0 / 0 | 19.50 MB | +0.06% | +0.01% |
| **heavy_polyphony_b512_w3** | 20.0 s / 1875 | Base `fa07313` | 1.59% (170 µs) | 1.83% | 2.49% | 4.34% | 5.05% | 94.95% | 0 / 0 | 19.81 MB | — | — |
| *(3 个辅助渲染线程并行)* | 20.0 s / 1875 | Cand `e10b901` | 1.70% (181 µs) | 2.14% | 3.54% | 4.93% | 5.62% | 94.38% | 0 / 0 | 19.84 MB | +0.11% | +1.05% |
| **heavy_polyphony_b1024_w0** | 20.0 s / 938 | Base `fa07313` | 2.37% (506 µs) | 2.63% | 2.78% | 2.89% | 3.02% | 96.98% | 0 / 0 | 19.95 MB | — | — |
| *(Safe 长缓冲，单线程)* | 20.0 s / 938 | Cand `e10b901` | 2.46% (524 µs) | 2.73% | 2.90% | 3.68% | 4.55% | 95.45% | 0 / 0 | 19.92 MB | +0.08% | +0.12% |
| **heavy_polyphony_b1024_w3** | 20.0 s / 938 | Base `fa07313` | 1.57% (336 µs) | 1.75% | 2.60% | 3.93% | 4.18% | 95.82% | 0 / 0 | 20.06 MB | — | — |
| *(Safe 长缓冲 + 3 辅助线程)* | 20.0 s / 938 | Cand `e10b901` | 1.67% (355 µs) | 2.00% | 3.03% | 3.95% | 4.04% | 95.96% | 0 / 0 | 20.06 MB | +0.09% | +0.43% |
| **resample_churn_b512** | 23.8 s / 2232 | Base `fa07313` | 0.58% (62 µs) | 0.79% | 0.83% | 0.87% | 0.91% | 99.09% | 0 / 0 | 30.36 MB | — | — |
| *(24 轮交替 Slicer/Sampler)* | 23.8 s / 2232 | Cand `e10b901` | 0.65% (69 µs) | 0.86% | 0.90% | 0.96% | 1.07% | 98.93% | 0 / 0 | 30.72 MB | +0.07% | +0.07% |
| **control_storm_sync_w0** | 15.0 s / 1407 | Base `fa07313` | 1.82% (194 µs) | 2.33% | 2.47% | 3.21% | 3.35% | 96.65% | 0 / 0 | 31.06 MB | — | — |
| *(确定性交替 Macro+Fill+Snap)* | 15.0 s / 1407 | Cand `e10b901` | 1.90% (203 µs) | 2.42% | 2.56% | 3.15% | 3.61% | 96.39% | 0 / 0 | 31.39 MB | +0.08% | +0.09% |
| **control_storm_mt_w3** | 15.0 s / 1407 | Base `fa07313` | 1.65% (176 µs) | 2.32% | 3.34% | 3.85% | 5.10% | 94.90% | 0 / 0 | 39.92 MB | — | — |
| *(三线程真并发 + 后台 Bounce)* | 15.0 s / 1407 | Cand `e10b901` | 1.80% (192 µs) | 2.87% | 3.40% | 4.52% | 4.91% | 95.09% | 0 / 0 | 40.25 MB | +0.14% | +0.06% |

> 说明：全场景声部统计严格对齐——`heavy_polyphony` 均值 **13.0 声部 / 峰值 16–17 声部**、真实抢声部 `voices_stolen = 106–107`、`late_blocks = 0`、`NaN = 0`、`Inf = 0`。`workers=3` 在 `b512` 与 `b1024` 下将均值负载稳定降低 **30%–33%**，但因 macOS 使用 `wake_mutex_` 唤醒，其 `p99.9`/`max` 尾延迟略高于 `w=0`（约 `4–5.6%` vs `3.0–4.5%`）。

### 3.2 场景二 (`resample_churn`) 持续重采样内存与漂移明细

| 指标 | Baseline `fa07313` | Candidate `e10b901` | 判定 |
| --- | ---: | ---: | --- |
| 总 Bounce 次数（Slicer / Sampler） | 24 / 24（12 / 12） | 24 / 24（12 / 12） | 100% 通过 |
| WAV 帧数一致性错误 (`frame_count_mismatches`) | 0 | 0 | 精确对齐 `App::bounce_frames` |
| 单次离线 Bounce 耗时（平均 / 最大） | 8.92 ms / 9.38 ms | 9.03 ms / 9.98 ms | 持平 |
| 停播后残留活跃声部 (`max_dangling_voices_after_stop`) | 0 | 0 | 无孤儿声部 |
| `phys_footprint` 起点 → 首轮后 → 中段 → 终点 | 23.88 → 29.16 → 30.14 → 30.36 MB | 23.86 → 29.16 → 30.17 → 30.72 MB | 首轮升温后迅速收敛 |
| 稳态斜率（第 2–24 轮，扣除首轮离线引擎升温） | **+0.026 MB/iter** (+0.58 MB / 22 轮) | **+0.041 MB/iter** (+0.91 MB / 22 轮) | PCM 已回收，仅留 Undo 元数据 |
| 块耗时漂移（后 1/4 均值 − 前 1/4 均值） | -0.026% (0.59% → 0.56%) | -0.030% (0.66% → 0.63%) | 无时间退化 |

### 3.3 场景三 (`control_storm_mt_w3`) 并发风暴吞吐明细

| 并发指标（15.0 s 模拟音频，Audio + 3 Workers + UI Control + BG Resample） | Baseline `fa07313` | Candidate `e10b901` |
| --- | ---: | ---: |
| `set_performance_macro`（全 7 滤镜/FX + Group Mute + Solo） | 1,066 次 | 1,157 次 |
| `set_performance_axes`（6 轴持续扫频） | 1,066 次 | 1,157 次 |
| 8×3 Fill Scene 行切换（`7/8` 拍 + `70%` Swing） | 267 次 | 290 次 |
| `Snapshot` 实时构建提交 + `collect_garbage()` | 89 次 | 97 次 |
| `MusicCapture` 录制启停回收循环 | 53 次 | 58 次 |
| 并发后台离线重采样 + `encode_wav16` 完成次数 | 14 次 | 15 次 |
| Fill 漏音 (`fill_missed_notes`) / 超时块 (`late_blocks`) / `NaN` / RT 分配 | 0 / 0 / 0 / 0 | 0 / 0 / 0 / 0 |

---

## 4. 避免 “Mac M4 假绿” 陷阱：TrimUI Brick Pro (Cortex-A53) 性能映射与安全红线

> [!WARNING]
> **切勿将空闲 Mac M4 P 核上的 `2.4%` 预算占比直接解读为“掌机余量 40 倍”！这正是典型的高端桌面机“假绿”陷阱。**

| 硬件维度 | 测试机：Apple M4（P 核） | 目标掌机：TrimUI Brick Pro (Allwinner A133P) | 差距倍数量级 |
| --- | --- | --- | --- |
| CPU 微架构 | 10 核超标量乱序 ARMv9（P 核 ~4.4 GHz，10-wide） | 4 核顺序双发射 Cortex-A53（~1.6–1.8 GHz，2-wide） | 单核混合 FP/DSP 约 **15×–25×** |
| L1 / L2 缓存 | 192 KB L1I + 128 KB L1D / 16 MB L2 | 32 KB L1 / 512 KB 共享 L2 | L2 仅 **1/32** |
| 内存带宽 | ~120 GB/s LPDDR5X | ~3–5 GB/s LPDDR3/4 | 带宽仅 **1/25–1/35** |
| 线程唤醒机制 | `!TWILL_FUTEX_WAKE`（走 `wake_mutex_` + `condvar`） | `TWILL_FUTEX_WAKE=1`（Linux `SYS_futex`） | Linux 掌机无用户态互斥锁 |

### 定量换算与实操建议

1. **为什么空闲 M4 上的 `2.43%` (`w=0`) 在 Cortex-A53 单核上已属中高负载（且降频/E 核场景下即刻逼近红线）**：
   - 按 **15×–25×** 单核折算系数，M4 P 核 `2.43%` 对应 Cortex-A53 单核 **`36%–61%`**（`p99 = 2.83%` 对应 **`42%–71%`**）；若同时叠加屏幕合成、ALSA 中断、SD 卡写入或降频，单核很容易突破 `85%–100%` 爆音阈值。
   - 当宿主机处于多任务竞争或能效核（E 核）调度时（本轮开发期间多任务负载下实测 M4 `heavy_polyphony_b512_w0` 曾升至 `7.8%`），对应 Cortex-A53 单核已彻底过载。
2. **多核辅助线程 (`workers=3`) 的实际收益与局限**：
   - M4 上 `workers=3` 将 `heavy_polyphony` 均值从 `2.43%` 降至 `1.70%`（`b512`，**-30.0%**）及 `2.46%` 降至 `1.67%`（`b1024`，**-32.1%**）。
   - 受限于非并行的串行段（`Effects::process`、Master EQ/Comp/Limiter、`GroupMixer`、`InsertProcessor`、以及每 12 帧的调度/唤醒开销），在 4 核 A53 上预计可获 **2.2×–2.6×** 加速；掌机 8 轨满载工程仍建议开启 `Safe` 缓冲（`1024` 帧 / `21.33 ms`）以吸收单块缓存驱逐毛刺。
3. **M4 空闲 P 核压测判定红线（供后续 PR 门禁参考）**：
   - **安全绿区（单核 A53 宽裕）**：M4 P 核 `avg < 2.0%` 且 `p99 < 2.8%`
   - **警戒黄区（A53 需依赖 `workers=3`）**：M4 P 核 `avg 2.0%–3.5%` 或 `p99 2.8%–4.5%`
   - **危险红区（A53 高概率爆音）**：M4 P 核 `avg > 4.0%` 或稳态 `p99 > 5.5%`

---

## 5. 实时音频线程反模式审计与毛刺热点归因（精确 `file:line`）

以下审计基于 `HEAD` (`e10b901`) 全量走查 `src/engine/*`、`src/audio/*`、`src/app/AppBounce.cpp`、`src/app/AppFill.cpp`、`src/app/AppPerformanceMacro.cpp` 并结合 `hotspot_spikes` 实测。

### 5.1 已识别的 RT 反模式与隐患清单

| 严重度 | 类别 | 精确位置 (`HEAD = e10b901`) | 机制与问题说明 | 平台影响 |
| :---: | --- | --- | --- | --- |
| **高** | 回调内互斥锁与条件变量 | `src/engine/Engine.cpp:2082-2086`<br>`src/engine/Engine.cpp:2036-2037`<br>`src/engine/Engine.h:438-439` | `!TWILL_FUTEX_WAKE` 分支下（macOS 全系及启用 `TWILL_PLUGINS` 的构建），每次 `Engine::render()` 入口和每个子块 `wake_sleepers()` 都会加锁 `std::lock_guard<std::mutex> lock(wake_mutex_)` 并调用 `wake_.notify_all()`。若辅助线程持锁进入 `wake_.wait()` (`Engine.cpp:1976,2007`) 时被抢占，将引发 RT 优先级反转。 | macOS & Plugin 构建（Linux 掌机走 `SYS_futex` `Engine.cpp:2034`，无用户态互斥锁，但仍有唤醒系统调用） |
| **高** | 回调内阻塞睡眠 | `src/engine/Engine.cpp:2070`<br>`src/engine/Engine.cpp:3186` | `render_jobs()`（及 `finish_plugin_task()`）等待辅助线程自旋 4000 次后调用 `std::this_thread::sleep_for(20us)`。操作系统 timer slack 通常在 `50–500 µs` 以上，高负载抢占时一次退避即可造成抖动放大。 | 全平台（开启 `workers > 0` 时） |
| **高** | 音频线程巨型栈拷贝 | `src/engine/Engine.cpp:2221`<br>`src/engine/Engine.cpp:2148`<br>`src/engine/InsertProcessor.h:189-203` | `adopt_inserts()` 在轨序变化时执行 `const auto previous = track_inserts_;`。经编译期实测 `sizeof(InsertProcessor) = 9,072 B`（主要因 `Core` 含双缓冲 `mod_buf[2][512]`），16 轨数组达 **`145,152 B`（141.8 KB）** 栈分配 + 同步 `memcpy`！且 `sizeof(Engine) = 607,616 B`（593 KB），本压测已实证在 macOS 512 KB 默认次线程栈上栈分配 `Engine` 会立即触发 **`SIGBUS`**；音频回调若在 512 KB RT 栈运行亦有爆栈与 L1/L2 缓存驱逐风险。 | 全平台（轨序变更快照切换瞬间；A53 512 KB L2 影响更显著） |
| **中** | 回调内同步大块 `memset` | `src/engine/PerformanceMacro.h:160`<br>`src/engine/PerformanceMacro.h:67-68` | 触发 `Wash` 性能效果时，在单个 12 帧（`0.25 ms`）子块内同步清零 `wash_buf_`（`16384×2×4 = 128 KB`）；`PerformanceMacroDsp::reset()` 在 Stop/Locate/切换工程时同步清零 `ring_` + `wash_buf_` 共 **`256 KB`**。 | M4 约 4–15 µs；Brick Pro (Cortex-A53) 驱逐半个 L2 缓存，估计毛刺 `0.2–0.8 ms` |
| **中** | 回调内同步重置混响缓冲 | `src/engine/Effects.cpp:356-360` | 切换 `mix.reverb_lofi` 时在 `Effects::process()` 中同步调用 `init_reverb()`，清零 `clean_mem`（`64 KB`）或 `lofi_mem`（`32 KB`）。 | 全平台（仅切换 Clean/Lo-Fi 瞬间触发） |
| **中** | 回调内大块磁带拷贝 | `src/audio/TapeDeck.h:41,283-286` | `OverdubCopy` 状态每次回调执行 `kCopyPerCallback = 16384` 立体声浮点帧 = **`128 KB`** `std::memcpy`。 | Brick Pro 上叠加满载 8 轨可能拉高单块耗时 `0.2–0.5 ms` |
| **低** | 回调内时钟读取与无条件 MIDI Anchor | `src/engine/Engine.cpp:2076,2091,2603`<br>`src/engine/Engine.cpp:1996,2000` | 每次回调读 `steady_clock::now()` 3 次（含无 MIDI Out 轨时仍无条件写入 `MidiEvent::Anchor`），辅助线程自旋等待期间在循环内高频调用 `steady_clock::now()`。 | 低开销（ARM64 走用户态计数器/vDSO），但在 Cortex-A53 上可精简 |
| **低** | UI 电平表非原子 RMW | `src/engine/Engine.cpp:2096-2097`<br>`src/engine/Engine.cpp:3028-3032` | `load_peak_` / `track_peak_` / `group_peak_` / `master_peak_` 采用 `if (v > x.load()) x.store(v)`，与 UI 线程 `exchange(0)` 并发时可能偶发丢失一次峰值复位（非内存安全缺陷，TSan 视为良性原子操作）。 | 仅 UI 表头显示精度，无音频风险 |
| **低** | `HalfTime` 环形缓冲读指针前瞻（既有行为） | `src/engine/PerformanceMacro.h:204-213` | `HalfTime` 双窗交叉淡入的第二个读指针 `p1 = half_read_ + half_len_/2` 在重置到 `base_write - 1` 后会前瞻读取 `half_len_/2` 帧的历史环旧内容（环长 `16384` 内安全取模，无越界崩溃，但首次切入/重置时可能短暂混入上一周期残余音频）。 | 仅音频听感细节，无内存越界风险 |

### 5.2 隔离热点探针实测 (`hotspot_spikes`, M4 Release `-O2`, 512 帧 = 10,667 µs)

| 探针项 | 代码定位 (`HEAD`) | Baseline 中位 / 最大 (µs) | Candidate 中位 / 最大 (µs) | 相对稳态倍率 | 解读 |
| --- | --- | ---: | ---: | ---: | --- |
| `steady_block_512_w0` | `Engine.cpp:2521` | 264.4 / 290.8 | 275.1 / 302.8 | 1.00× | 8 轨满载稳态基线（~2.58% M4 P 核预算） |
| `wash_fx_engage_128kb_zero` | `PerformanceMacro.h:160` | 261.5 / 288.3 | 268.6 / 339.8 | 0.98× | M4 120 GB/s 带宽掩盖了 128 KB 清零，A53 上放大 ~25–35× |
| `reverb_lofi_toggle_64kb_init` | `Effects.cpp:358` | 257.0 / 274.9 | 260.6 / 284.1 | 0.95× | M4 上被 16 MB L2 吸收，A53 512 KB L2 上会驱逐热点音色缓存 |
| `track_reorder_adopt_inserts_stack_copy` | `Engine.cpp:2221` | 273.5 / 299.0 | 283.5 / 349.1 | **1.03×** | 即使在 M4 上仍测出稳定 **+8–9 µs** 中位增量与 **+46 µs** 峰值增量（141.8 KB 栈拷贝），A53 上预计 **+0.5–1.0 ms** |
| `project_switch_macro_reset_256kb_zero` | `PerformanceMacro.h:68` | 73.4 / 123.2 | 81.2 / 130.7 | 0.29× | 切换工程同时释放旧音色声部故总耗时较低，但其中含 256 KB 同步清零 |

### 5.3 已验证的 RT 优秀架构实践（确认无问题）

- **零实时堆分配（音频线程 + 全 Worker 线程）**：`Snapshot` 经 `SpscQueue outgoing_` 退还 UI 线程 `collect_garbage()` 释放；`PlaitsVoice` 休眠重建通过单槽 `clean_audition_synth_` / `used_audition_synth_` 指针交换完成；所有声部与工作池（`voices_`、`jobs_`、`job_out_`）于构造期一次性预分配。
- **多线程 RNG 隔离**：`third_party/eurorack/stmlib/utils/random.h:58` 已将 `Random::rng_state_` 改为 `thread_local`，`PlaitsVoice::render_block()` 在多辅助线程并行下无数据竞争（已获 TSan 实证）。
- **离线重采样完全隔离**：`App::bounce_clip()` (`src/app/AppBounce.cpp:284`) 创建独立离线 `Engine` 渲染，不侵入实时音频线程；且 `AppBounce.cpp:176` 已强制要求停播后再执行，避免双写冲突。

---

## 6. Sanitizer 验证结果（Candidate `e10b901`）

| 套件 | 编译与运行时参数 | 目标与覆盖规模 | 退出码 | 结论 |
| --- | --- | --- | :---: | --- |
| **ASan + UBSan** | `-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined`<br>`ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1`<br>`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1` | `twill_tests`：**184 tests, 0 failed checks**（含全部 Stage 1B 与 Round 2 回归单测） | **0** | 零越界 / UAF / 未定义行为 |
| **ASan + UBSan** | 同上 | `twill_headless_tests`：**896 checks, 0 failures**（全 6 引擎、多 worker 真并行、全套非缝隙 click/pop 门禁、非 4/4、Swing、Bounce、Macro、真实 AppFill、Fuzz） | **0** | 零越界 / UAF / 未定义行为 |
| **ASan + UBSan** | 同上 | `twill_dsp_bench --mode asan`（全部 4 类场景持续压测） | **0** | 零越界 / UAF / 未定义行为 |
| **TSan** | `-O1 -g -fno-omit-frame-pointer -fsanitize=thread`<br>`TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1` | `twill_dsp_bench --mode tsan`（`workers=3` 并行声部 + `control_storm_mt_w3` 三线程高频并发：7,858 Macro / 1,965 Fill / 655 Snapshot / 393 Capture / 3 后台 Bounce） | **0** | **零数据竞争、零锁顺序死锁** |

---

## 7. 后续优化建议（按 TrimUI Brick Pro 收益排序）

1. **P0 — 消除 `adopt_inserts()` 的 141.8 KB 音频线程栈拷贝 (`src/engine/Engine.cpp:2221`)**：将 `track_inserts_` 改为固定索引槽 + 轻量 `std::array<uint8_t, kMaxTracks> insert_slot_` 映射表，轨序重排时仅交换 16 字节索引数组，彻底消除 141.8 KB 栈帧与 `memcpy`（同时大幅降低音频线程爆栈风险）。
2. **P1 — 消除 `Wash` / `reset()` / `reverb_lofi` 的大块同步清零 (`PerformanceMacro.h:68,160`, `Effects.cpp:358`)**：采用类似 `Effects::scrub_sleeping_audition_tails()` 的分片清零策略或写指针有效期计数（仅读取已写入区间），消除 Cortex-A53 上的 64–256 KB 单块缓存冲刷毛刺。
3. **P1 — 替换 macOS / Plugin 路径的 `wake_mutex_` (`src/engine/Engine.cpp:2036,2082`)**：在非 Linux 平台使用无锁计数信号量（如 `dispatch_semaphore_t` / C++20 `std::counting_semaphore` 或 `atomic::wait`/`notify_all`）替代 `std::mutex + std::condition_variable`，根除 RT 线程持锁与优先级反转风险。
4. **P2 — 评估 `TapeDeck::kCopyPerCallback` 在掌机端的预算 (`src/audio/TapeDeck.h:41`)**：当前每次回调复制 128 KB，在 `TWILL_HANDHELD` 下可考虑降至 `4096` 或 `8192` 帧（32–64 KB/回调），降低 `OverdubCopy` 期间的 L2 抖动。
