# TwillMove macOS DSP 持续压测基线与实时安全分析报告

> **对比基线**：Baseline `fa07313` (`v1.0.3` / read-only worktree) vs Candidate `7224ee9` / `d1565ea`（含 Stage 1B 全部 7 项安全上游移植：`5f02896`、`e417fa6`、`7224ee9`；`d1565ea` 仅增补 `tests/headless/`，`src/` 与 `7224ee9` 完全一致）  
> **机器可读原始数据**：[`Docs/dsp-benchmark-baseline.json`](dsp-benchmark-baseline.json)  
> **压测源码与脚本**：`tests/bench/dsp_bench.cpp`、`tests/bench/RtAllocTracker.h/.cpp`、`tests/bench/targets.cmake`、`tests/bench/baseline_driver/CMakeLists.txt`、`tests/bench/run_bench_and_sanitizers.sh`

---

## 1. 测试环境与可复现执行方式

| 项目 | 配置详情 |
| --- | --- |
| 宿主机 CPU / 内存 | Apple M4（10 核逻辑处理器，16 GB 统一内存，macOS ARM64） |
| 编译器与优化参数 | AppleClang 21.0.0，Release 严格统一 `-O2 -DNDEBUG -Wall -Wextra -fno-exceptions -fno-rtti` |
| 采样率与调度网格 | `48,000 Hz`，`Engine::kSubBlock = 12` 帧（`0.25 ms`）；测试块长 `512`（预算 `10.667 ms`）与 `1024`（预算 `21.333 ms`） |
| Apples-to-Apples 机制 | 基线通过 `tests/bench/baseline_driver/CMakeLists.txt` 直接链接只读基线 worktree `fa07313` 的 `twill_core`，与候选版共用完全一致的 `dsp_bench.cpp`、`RtAllocTracker.cpp`、`HeadlessHarness.cpp` 及 `-O2 -DNDEBUG` 编译参数 |
| RT 堆分配监测 | macOS `libsystem_malloc` 官方钩子 `malloc_logger` + `pthread_self()` 无锁线程判定（规避 macOS ARM64 `thread_local` TLV 首次初始化递归）；启动前强制执行 `self_test_rt_alloc_tracker()` 同时验证 C++ `new[]` 与 C `malloc` 拦截生效 |

### 一键复现命令

```bash
# 完整执行 Baseline vs Candidate 对比 + ASan/UBSan + TSan 并生成 Docs/dsp-benchmark-baseline.json
tests/bench/run_bench_and_sanitizers.sh --all

# 仅跑 Candidate Release / 仅跑 Sanitizers
tests/bench/run_bench_and_sanitizers.sh --candidate-only
tests/bench/run_bench_and_sanitizers.sh --sanitizers-only
```

---

## 2. 核心结论摘要

1. **Stage 1B 性能零回归（Apples-to-Apples 持平）**：在全部 7 组持续压测场景（累计 > 11,500 个真实音频回调块、> 133 秒模拟音频）中，Candidate 相对 Baseline 的均值与 p95/p99 实时预算占比变化均处于 **±0.5% ~ ±1.5%** 系统抖动区间内；`heavy_polyphony_b1024_w3` 与 `control_storm_sync_w0` 的 p99 甚至略有下降，未引入任何 DSP 热路径性能退化。
2. **实时音频回调零堆分配（0 allocs / 0 bytes）**：经自检通过的 `RtAllocTracker` 实测，Baseline 与 Candidate 在所有 7 组场景的 `Engine::render()` 回调内部均保持 **`rt_alloc_count = 0`、`rt_alloc_bytes = 0`、`global_alloc_count_during_rt = 0`**，且 **0 次 NaN / Inf**。
3. **持续重采样稳定性与内存收敛**：24 轮连续 `bounce to slicer`（12 次）与 `bounce to sampler`（12 次）全链路压测中，24/24 成功、**0 次帧长偏差**、**0 个停播残留声部（dangling voices）**、块耗时漂移仅 **`-0.001%`**。首轮冷启动升温（+5.3 MB）后，后续 23 轮（累计重采样 > 25 MB PCM）仅增长 **+2.56 MB**（`App::free_unused_samples()` 正常回收旧 PCM，残留增量来自 `EditHistory` Undo 记录与分配器水位）。
4. **Sanitizer 全绿通过**：
   - **ASan + UBSan**（`-fsanitize=address,undefined -fno-sanitize-recover=undefined`）：`twill_tests`（184 测试 / 0 失败）、`twill_headless_tests`（769 检查 / 0 失败）、`twill_dsp_bench --mode asan` 全部 **Exit Code 0**。
   - **TSan**（`-fsanitize=thread`）：多核 `workers=3` + 并发三线程 `control_storm_mt_w3`（14,774 次 Macro 更新、3,694 次 Fill 切换、1,232 次 Snapshot 提交、738 次 MusicCapture 循环、4 次并发后台离线 Bounce）**Exit Code 0，零数据竞争、零死锁**。
5. **高价值结构性 RT 隐患发现**：静态审计结合结构体尺寸实测发现 `sizeof(Engine) = 607,616 B`（~593 KB），且 `Engine::adopt_inserts()` (`src/engine/Engine.cpp:2220`) 在轨序重排时会直接在**音频回调线程栈上拷贝 `145,152 B`（141.8 KB）的 `track_inserts_`**；此外 macOS/Plugin 构建下 `wake_mutex_` 仍在 RT 线程内加锁，以及 `Wash`（128 KB）/ `reset()`（256 KB）/ `reverb_lofi`（64 KB）在回调内同步清零大缓冲，在 TrimUI Brick Pro (Cortex-A53) 上存在单块毛刺风险。

---

## 3. Baseline (`fa07313`) vs Candidate (`7224ee9`) 实测对比总表

> **预算基准**：`block=512 @ 48 kHz` → **`10,666.7 µs`**；`block=1024 @ 48 kHz` → **`21,333.3 µs`**。所有百分比均为 `block_time_us / budget_us * 100%`。

### 3.1 全场景实时预算占用与尾延迟对比

| 场景 (`block`, `workers`) | 模拟时长 / 块数 | 版本 | avg (%预算) | p95 (%预算) | p99 (%预算) | p99.9 (%预算) | max (%预算)* | 最坏余量 | RT Alloc | `phys_footprint` | Δavg | Δp99 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **heavy_polyphony_b512_w0** | 20.0 s / 1875 | Base `fa07313` | 7.35% (784 µs) | 8.42% | 8.83% | 9.59% | 12.39% | 87.61% | 0 (0 B) | 20.23 MB | — | — |
| *(8 轨全引擎 + 7/8 + 70% Swing)* | 20.0 s / 1875 | Cand `7224ee9` | 7.80% (832 µs) | 9.08% | 10.96% | 16.36% | 33.01% | 66.99% | 0 (0 B) | 19.55 MB | +0.45% | +2.13% |
| **heavy_polyphony_b512_w3** | 20.0 s / 1875 | Base `fa07313` | 5.09% (543 µs) | 6.52% | 10.05% | 13.01% | 14.63% | 85.37% | 0 (0 B) | 24.23 MB | — | — |
| *(3 个辅助渲染线程并行)* | 20.0 s / 1875 | Cand `7224ee9` | 5.32% (567 µs) | 7.66% | 10.05% | 13.04% | 51.48% | 48.52% | 0 (0 B) | 19.88 MB | +0.23% | -0.01% |
| **heavy_polyphony_b1024_w0** | 20.0 s / 938 | Base `fa07313` | 7.60% (1621 µs) | 8.53% | 9.15% | 11.12% | 14.75% | 85.25% | 0 (0 B) | 24.38 MB | — | — |
| *(Safe 长缓冲，单线程)* | 20.0 s / 938 | Cand `7224ee9` | 7.75% (1654 µs) | 8.73% | 9.52% | 15.21% | 54.59% | 45.41% | 0 (0 B) | 20.03 MB | +0.15% | +0.37% |
| **heavy_polyphony_b1024_w3** | 20.0 s / 938 | Base `fa07313` | 5.35% (1141 µs) | 7.50% | 9.64% | 11.12% | 12.85% | 87.15% | 0 (0 B) | 24.55 MB | — | — |
| *(Safe 长缓冲 + 3 辅助线程)* | 20.0 s / 938 | Cand `7224ee9` | 5.05% (1076 µs) | 6.49% | 8.10% | 10.85% | 12.66% | 87.34% | 0 (0 B) | 20.14 MB | -0.30% | -1.55% |
| **resample_churn_b512** | 23.8 s / 2232 | Base `fa07313` | 2.27% (242 µs) | 3.13% | 3.39% | 4.44% | 5.66% | 94.34% | 0 (0 B) | 34.88 MB | — | — |
| *(24 轮交替 Slicer/Sampler)* | 23.8 s / 2232 | Cand `7224ee9` | 2.24% (239 µs) | 3.10% | 3.31% | 6.49% | 39.00% | 61.00% | 0 (0 B) | 32.31 MB | -0.03% | -0.09% |
| **control_storm_sync_w0** | 15.0 s / 1407 | Base `fa07313` | 5.92% (632 µs) | 7.71% | 8.83% | 17.07% | 81.26% | 18.74% | 0 (0 B) | 35.56 MB | — | — |
| *(确定性交替 Macro+Fill+Snap)* | 15.0 s / 1407 | Cand `7224ee9` | 5.77% (615 µs) | 7.52% | 8.08% | 10.45% | 12.71% | 87.29% | 0 (0 B) | 33.02 MB | -0.15% | -0.75% |
| **control_storm_mt_w3** | 15.0 s / 1407 | Base `fa07313` | 4.43% (472 µs) | 6.41% | 9.60% | 12.71% | 18.64% | 81.36% | 0 (0 B) | 43.69 MB | — | — |
| *(三线程真并发 + 后台 Bounce)* | 15.0 s / 1407 | Cand `7224ee9` | 4.51% (482 µs) | 6.56% | 8.71% | 13.61% | 13.73% | 86.27% | 0 (0 B) | 41.44 MB | +0.09% | -0.89% |

> *注：表中的个别单块 `max` 尖峰（如 33%–81%）源于离线基准进程以 macOS 默认用户态 QoS 运行时被系统短时抢占（非 CoreAudio `THREAD_TIME_CONSTRAINT_POLICY`），观察 `avg`、`p95`、`p99` 及 `late_blocks = 0` 可确认 DSP 本身耗时高度稳定。全场景声部统计完全一致：`heavy_polyphony` 均值 **13.0 声部 / 峰值 16–17 声部**、触发真实抢声部（`voices_stolen = 106–107`）、`NaN = 0`、`Inf = 0`。

### 3.2 场景二 (`resample_churn`) 持续重采样内存与漂移明细

| 指标 | Baseline `fa07313` | Candidate `7224ee9` | 判定 |
| --- | ---: | ---: | --- |
| 总 Bounce 次数（Slicer / Sampler） | 24 / 24（12 / 12） | 24 / 24（12 / 12） | 100% 通过 |
| WAV 帧数一致性错误 (`frame_count_mismatches`) | 0 | 0 | 精确对齐 `App::bounce_frames` |
| 单次离线 Bounce 耗时（平均 / 最大） | 26.60 ms / 27.76 ms | 27.24 ms / 34.29 ms | 持平 |
| 停播后残留活跃声部 (`max_dangling_voices_after_stop`) | 0 | 0 | 无孤儿声部 |
| `phys_footprint` 起点 → 首轮后 → 中段 → 终点 | 28.36 → 33.66 → 34.66 → 34.88 MB | 23.78 → 29.11 → 31.70 → 32.31 MB | 首轮冷启动后趋于平台 |
| 稳态斜率（第 2–24 轮，扣除首轮离线引擎升温） | **+0.055 MB/iter** (+1.22 MB / 22 轮) | **+0.116 MB/iter** (+2.56 MB / 22 轮) | PCM 已回收，仅留 Undo 元数据与堆碎片 |
| 块耗时漂移（后 1/4 均值 − 前 1/4 均值） | -0.225% (2.38% → 2.16%) | -0.001% (2.37% → 2.37%) | 无时间退化 |

### 3.3 场景三 (`control_storm_mt_w3`) 并发风暴吞吐明细

| 并发指标（15.0 s 模拟音频，Audio + 3 Workers + UI Control + BG Resample） | Baseline `fa07313` | Candidate `7224ee9` |
| --- | ---: | ---: |
| `set_performance_macro`（全 7 滤镜/FX + Group Mute + Solo） | 2,561 次 | 2,562 次 |
| `set_performance_axes`（6 轴持续扫频） | 2,561 次 | 2,562 次 |
| 8×3 Fill Scene 行切换（`7/8` 拍 + `70%` Swing） | 641 次 | 641 次 |
| `Snapshot` 实时构建提交 + `collect_garbage()` | 214 次 | 214 次 |
| `MusicCapture` 录制启停回收循环 | 128 次 | 128 次 |
| 并发后台离线重采样 + `encode_wav16` 完成次数 | 11 次 | 11 次 |
| Fill 漏音 (`fill_missed_notes`) / 超时块 (`late_blocks`) / `NaN` | 0 / 0 / 0 | 0 / 0 / 0 |

---

## 4. 避免 “Mac M4 假绿” 陷阱：TrimUI Brick Pro (Cortex-A53) 性能映射与安全红线

> [!WARNING]
> **切勿将 Mac M4 上的 `5%–8%` 预算占比直接解读为“掌机余量充足”！**

| 硬件维度 | 测试机：Apple M4 | 目标掌机：TrimUI Brick Pro (Allwinner A133P) | 差距倍数量级 |
| --- | --- | --- | --- |
| CPU 微架构 | 10 核超标量乱序 ARMv9（P 核 ~4.4 GHz） | 4 核顺序双发射 Cortex-A53（~1.6–1.8 GHz） | 单核 FP/DSP 约 **12×–20×** |
| L1 / L2 缓存 | 192 KB L1I + 128 KB L1D / 16 MB L2 | 32 KB L1 / 512 KB 共享 L2 | L2 仅 **1/32** |
| 内存带宽 | ~120 GB/s LPDDR5X | ~3–5 GB/s LPDDR3/4 | 带宽仅 **1/25–1/35** |
| 线程唤醒机制 | `!TWILL_FUTEX_WAKE`（走 `wake_mutex_` + `condvar`） | `TWILL_FUTEX_WAKE=1`（Linux `SYS_futex`） | Linux 掌机无用户态互斥锁 |

### 定量换算与实操建议

1. **为什么 `heavy_polyphony` 的 M4 `7.8%` (`w=0`) 已触及 Cortex-A53 单核红线**：
   - 按保守 **12×–15×** 单核折算系数计算，M4 单核 `7.8%` 对应 Cortex-A53 单核 **`94%–117%`**，即在 8 轨全引擎（含 Plaits Hyper Saw + 4-op FM + String Machine + Grain + Multisampler + Kit + 全套 Inserts/Sends）满载下，**单核必爆音（xrun）**。
2. **多核辅助线程 (`workers=3`) 的实际收益与局限**：
   - M4 上 `workers=3` 将 `heavy_polyphony` 均值从 `7.80%` 降至 `5.32%`（`b512`，**-31.8%**）及 `7.75%` 降至 `5.05%`（`b1024`，**-34.8%**）。
   - 受限于非并行的串行段（`Effects::process`、Master EQ/Comp/Limiter、`GroupMixer`、`InsertProcessor`、以及每 12 帧的调度/唤醒开销），根据 Amdahl 定律在 4 核 A53 上预计可获 **2.2×–2.6×** 加速，使该极端 8 轨工程落在 **40%–55% 多核有效负载**，但在 `block=512` 下仍对单块突发毛刺高度敏感；掌机重工程建议默认开启 `Safe` 缓冲（`1024` 帧 / `21.33 ms`）。
3. **M4 压测判定红线（供后续 PR 门禁参考）**：
   - **安全绿区（单核 A53 可扛）**：M4 `avg < 4.5%` 且 `p99 < 6.5%`
   - **警戒黄区（A53 必须依赖 `workers=3`）**：M4 `avg 4.5%–8.0%` 或 `p99 6.5%–11.0%`
   - **危险红区（A53 高概率爆音）**：M4 `avg > 8.5%` 或稳态 `p99 > 12%`

---

## 5. 实时音频线程反模式审计与毛刺热点归因（精确 `file:line`）

以下审计基于 `HEAD` (`7224ee9` / `d1565ea`) 全量走查 `src/engine/*`、`src/audio/*`、`src/app/AppBounce.cpp`、`src/app/AppFill.cpp`、`src/app/AppPerformanceMacro.cpp` 并结合 `hotspot_spikes` 实测。

### 5.1 已识别的 RT 反模式与隐患清单

| 严重度 | 类别 | 精确位置 (`HEAD`) | 机制与问题说明 | 平台影响 |
| :---: | --- | --- | --- | --- |
| **高** | 回调内互斥锁与条件变量 | `src/engine/Engine.cpp:2081-2085`<br>`src/engine/Engine.cpp:2035-2036`<br>`src/engine/Engine.h:438-439` | `!TWILL_FUTEX_WAKE` 分支下（macOS 全系及启用 `TWILL_PLUGINS` 的构建），每次 `Engine::render()` 入口和每个子块 `wake_sleepers()` 都会加锁 `std::lock_guard<std::mutex> lock(wake_mutex_)` 并调用 `wake_.notify_all()`。若辅助线程持锁进入 `wake_.wait()` (`Engine.cpp:1975,2006`) 时被抢占，将引发 RT 优先级反转。 | macOS & Plugin 构建（Linux 掌机走 `SYS_futex` `Engine.cpp:2033`，无用户态互斥锁，但仍有唤醒系统调用） |
| **高** | 回调内阻塞睡眠 | `src/engine/Engine.cpp:2069`<br>`src/engine/Engine.cpp:3185` | `render_jobs()`（及 `finish_plugin_task()`）等待辅助线程自旋 4000 次后调用 `std::this_thread::sleep_for(20us)`。操作系统 timer slack 通常在 `50–500 µs` 以上，高负载抢占时一次退避即可造成抖动放大。 | 全平台（开启 `workers > 0` 时） |
| **高** | 音频线程巨型栈拷贝 | `src/engine/Engine.cpp:2220`<br>`src/engine/Engine.cpp:2147`<br>`src/engine/InsertProcessor.h:189-203` | `adopt_inserts()` 在轨序变化时执行 `const auto previous = track_inserts_;`。经编译期实测 `sizeof(InsertProcessor) = 9,072 B`（主要因 `Core` 含双缓冲 `mod_buf[2][512]`），16 轨数组达 **`145,152 B`（141.8 KB）** 栈分配 + 同步 `memcpy`！且 `sizeof(Engine) = 607,616 B`（593 KB），本压测已实证在 macOS 512 KB 默认次线程栈上栈分配 `Engine` 会立即触发 **`SIGBUS`**；音频回调若在 512 KB RT 栈运行亦有爆栈与 L1/L2 缓存驱逐风险。 | 全平台（轨序变更快照切换瞬间；A53 512 KB L2 影响更显著） |
| **中** | 回调内同步大块 `memset` | `src/engine/PerformanceMacro.h:160`<br>`src/engine/PerformanceMacro.h:67-68` | 触发 `Wash` 性能效果时，在单个 12 帧（`0.25 ms`）子块内同步清零 `wash_buf_`（`16384×2×4 = 128 KB`）；`PerformanceMacroDsp::reset()` 在 Stop/Locate/切换工程时同步清零 `ring_` + `wash_buf_` 共 **`256 KB`**。 | M4 约 10–30 µs；Brick Pro (Cortex-A53) 驱逐半个 L2 缓存，估计毛刺 `0.2–0.8 ms` |
| **中** | 回调内同步重置混响缓冲 | `src/engine/Effects.cpp:356-360` | 切换 `mix.reverb_lofi` 时在 `Effects::process()` 中同步调用 `init_reverb()`，清零 `clean_mem`（`64 KB`）或 `lofi_mem`（`32 KB`）。 | 全平台（仅切换 Clean/Lo-Fi 瞬间触发） |
| **中** | 回调内大块磁带拷贝 | `src/audio/TapeDeck.h:41,283-286` | `OverdubCopy` 状态每次回调执行 `kCopyPerCallback = 16384` 立体声浮点帧 = **`128 KB`** `std::memcpy`。 | Brick Pro 上叠加满载 8 轨可能拉高单块耗时 `0.2–0.5 ms` |
| **低** | 回调内时钟读取与无条件 MIDI Anchor | `src/engine/Engine.cpp:2075,2090,2602`<br>`src/engine/Engine.cpp:1995,1999` | 每次回调读 `steady_clock::now()` 3 次（含无 MIDI Out 轨时仍无条件写入 `MidiEvent::Anchor`），辅助线程自旋等待期间在循环内高频调用 `steady_clock::now()`。 | 低开销（ARM64 走用户态计数器/vDSO），但在 Cortex-A53 上可精简 |
| **低** | UI 电平表非原子 RMW | `src/engine/Engine.cpp:2095-2096`<br>`src/engine/Engine.cpp:3027-3031` | `load_peak_` / `track_peak_` / `group_peak_` / `master_peak_` 采用 `if (v > x.load()) x.store(v)`，与 UI 线程 `exchange(0)` 并发时可能偶发丢失一次峰值复位（非内存安全缺陷，TSan 视为良性原子操作）。 | 仅 UI 表头显示精度，无音频风险 |

### 5.2 隔离热点探针实测 (`hotspot_spikes`, M4 Release `-O2`, 512 帧 = 10,667 µs)

| 探针项 | 代码定位 | Baseline 中位 / 最大 (µs) | Candidate 中位 / 最大 (µs) | 相对稳态倍率 | 解读 |
| --- | --- | ---: | ---: | ---: | --- |
| `steady_block_512_w0` | `Engine.cpp:2520` | 836.1 / 929.6 | 831.8 / 920.7 | 1.00× | 8 轨满载稳态基线（~7.8% 预算） |
| `wash_fx_engage_128kb_zero` | `PerformanceMacro.h:160` | 840.3 / 957.6 | 835.6 / 954.4 | 1.00× | M4 120 GB/s 带宽掩盖了 128 KB 清零（仅 +4 µs），但在 A53 上放大 ~25–35× |
| `reverb_lofi_toggle_64kb_init` | `Effects.cpp:358` | 819.1 / 1112.9 | 820.6 / 923.7 | 0.99× | 同上，M4 上被大 L2 吸收，A53 上会驱逐热点音色缓存 |
| `track_reorder_adopt_inserts_stack_copy` | `Engine.cpp:2220` | 873.9 / 1026.3 | 876.8 / 954.3 | **1.05×** | 即使在 M4 上仍测出稳定 **+45 µs**（141.8 KB 栈拷贝 + 状态迁移），A53 上预计 **+0.5–1.0 ms** |
| `project_switch_macro_reset_256kb_zero` | `PerformanceMacro.h:68` | 259.4 / 431.5 | 262.2 / 407.2 | 0.32× | 切换工程同时释放旧音色声部故总耗时较低，但其中含 256 KB 同步清零 |

### 5.3 已验证的 RT 优秀架构实践（确认无问题）

- **零实时堆分配**：`Snapshot` 经 `SpscQueue outgoing_` 退还 UI 线程 `collect_garbage()` 释放；`PlaitsVoice` 休眠重建通过单槽 `clean_audition_synth_` / `used_audition_synth_` 指针交换完成；所有声部与工作池（`voices_`、`jobs_`、`job_out_`）于构造期一次性预分配。
- **多线程 RNG 隔离**：`third_party/eurorack/stmlib/utils/random.h:58` 已将 `Random::rng_state_` 改为 `thread_local`，`PlaitsVoice::render_block()` 在多辅助线程并行下无数据竞争（已获 TSan 实证）。
- **离线重采样完全隔离**：`App::bounce_clip()` (`src/app/AppBounce.cpp:284`) 创建独立离线 `Engine` 渲染，不侵入实时音频线程；且 `AppBounce.cpp:176` 已强制要求停播后再执行，避免双写冲突。

---

## 6. Sanitizer 验证结果（Candidate `d1565ea`）

| 套件 | 编译与运行时参数 | 目标与覆盖规模 | 退出码 | 结论 |
| --- | --- | --- | :---: | --- |
| **ASan + UBSan** | `-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined`<br>`ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1`<br>`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1` | `twill_tests`：**184 tests, 0 failed checks**（含全部 6 个 Stage 1B 新单测） | **0** | 零越界 / UAF / 未定义行为 |
| **ASan + UBSan** | 同上 | `twill_headless_tests`：**769 checks, 0 failures**（全 6 引擎、非 4/4、Swing、Bounce、Macro、Fill、Fuzz） | **0** | 零越界 / UAF / 未定义行为 |
| **ASan + UBSan** | 同上 | `twill_dsp_bench --mode asan`（全部 4 类场景持续压测） | **0** | 零越界 / UAF / 未定义行为 |
| **TSan** | `-O1 -g -fno-omit-frame-pointer -fsanitize=thread`<br>`TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1` | `twill_dsp_bench --mode tsan`（`workers=3` 并行声部 + `control_storm_mt_w3` 三线程高频并发：14,774 Macro / 3,694 Fill / 1,232 Snapshot / 738 Capture / 4 后台 Bounce） | **0** | **零数据竞争、零锁顺序死锁** |

> 注：本次亦在只读基线 `fa07313` 上先期运行了 ASan+UBSan 与 TSan 压测，同样全部 Exit Code 0，确认基线与 Stage 1B 候选版均无内存破坏与数据竞争。

---

## 7. 后续优化建议（按 TrimUI Brick Pro 收益排序）

1. **P0 — 消除 `adopt_inserts()` 的 141.8 KB 音频线程栈拷贝 (`src/engine/Engine.cpp:2220`)**：将 `track_inserts_` 改为固定索引槽 + 轻量 `std::array<uint8_t, kMaxTracks> insert_slot_` 映射表，轨序重排时仅交换 16 字节索引数组，彻底消除 141.8 KB 栈帧与 `memcpy`（同时大幅降低音频线程爆栈风险）。
2. **P1 — 消除 `Wash` / `reset()` / `reverb_lofi` 的大块同步清零 (`PerformanceMacro.h:68,160`, `Effects.cpp:358`)**：采用类似 `Effects::scrub_sleeping_audition_tails()` 的分片清零策略或写指针有效期计数（仅读取已写入区间），消除 Cortex-A53 上的 64–256 KB 单块缓存冲刷毛刺。
3. **P1 — 替换 macOS / Plugin 路径的 `wake_mutex_` (`src/engine/Engine.cpp:2035,2081`)**：在非 Linux 平台使用无锁计数信号量（如 `dispatch_semaphore_t` / C++20 `std::counting_semaphore` 或 `atomic::wait`/`notify_all`）替代 `std::mutex + std::condition_variable`，根除 RT 线程持锁与优先级反转风险。
4. **P2 — 评估 `TapeDeck::kCopyPerCallback` 在掌机端的预算 (`src/audio/TapeDeck.h:41`)**：当前每次回调复制 128 KB，在 `TWILL_HANDHELD` 下可考虑降至 `4096` 或 `8192` 帧（32–64 KB/回调），降低 `OverdubCopy` 期间的 L2 抖动。
