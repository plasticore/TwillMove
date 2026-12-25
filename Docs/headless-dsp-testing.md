# macOS 无头 DSP 测试框架指南 (`twill_headless_tests`)

本文档说明 TwillMove 在 macOS（Apple Silicon）上的**零硬件、零 SDL、确定性无头（Headless）DSP 测试框架**的构建方式、架构设计、覆盖的生产代码路径、扩展方法及失败诊断指标解读。

---

## 1. 一键可复现构建与运行命令

在仓库根目录（`TwillMove-sync`）执行以下单行命令，即可使用独立构建目录 `build/headless-test`（`Ninja` 生成器）构建并运行无头 DSP 测试套件及原有 `twill_tests` 回归套件：

```bash
cmake -S . -B build/headless-test -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build/headless-test --target twill_headless_tests twill_tests && ctest --test-dir build/headless-test --output-on-failure -R "twill_headless_tests|twill_tests"
```

仅运行无头 DSP 测试并打印详细日志：

```bash
cmake --build build/headless-test --target twill_headless_tests && ./build/headless-test/twill_headless_tests
```

> **环境要求**：macOS（Apple Silicon / arm64）、`cmake >= 3.20`、`ninja`、AppleClang（C++17）。无需任何音频接口、MIDI 设备、显示器或 SDL 运行时初始化；测试二进制仅链接 `twill_headless_harness` -> `twill_core`（无 SDL2 链接依赖）。

---

## 2. 架构设计与真实生产代码覆盖路径

### 2.1 分层架构

无头测试框架遵循**“薄驱动、零 Mock 核心生产逻辑”**原则，所有音频合成、调度、重采样、序列化、Bounce、Performance Macro 与 8x3 Fill Scenes 均直接执行真实生产库 `twill_core`：

```text
tests/headless/
├── targets.cmake          # 由根 CMakeLists.txt 自动 include；定义 twill_headless_harness 与 twill_headless_tests
├── HeadlessHarness.h      # 公共头文件（namespace twill::headless），供单元测试与 tests/bench/ 共用
├── HeadlessHarness.cpp    # 静态库 twill_headless_harness 实现（-Wall -Wextra -fno-exceptions -fno-rtti）
└── headless_tests.cpp     # 综合测试套件（0~8 共 9 大测试模块）
```

核心组件（均位于 `twill::headless` 命名空间，已打包为静态库 **`twill_headless_harness`**）：

| 组件 | 职责 | 驱动的真实生产对象 |
|---|---|---|
| `HeadlessPlatform` | 继承 `NullPlatform`；提供 RAII 临时 POSIX 根目录（`mkdtemp` + `portable_root_fd()`）、内存/磁盘双级 `read_file`、嵌入式工厂 WAV 挂载（`kFactoryFiles`）、确定性合成 WAV 与多音区 SFZ 挂载 | `NullPlatform`、`CaptureFile`、`PortableStore`、`FactoryData` |
| `OfflineEngineDriver` | 纯离线渲染驱动；支持可配置块大小（`128/256/512/1024` @ 48 kHz）、辅助线程数（`0..3`，`Engine::start_workers`）、采样与 Multisample 生命周期托管、单块零开销渲染 `render_single_block` 与前后钩子 `before_block/after_block`（供 `tests/bench` 计时与 RT 分配统计复用） | `Engine`、`Snapshot` (`build_snapshot` / `project_session`)、`SampleData` (`decode_sample` / `find_onsets`)、`Multisample` (`read_sfz`) |
| `HeadlessAppSession` | 完整应用会话驱动；组合 `HeadlessPlatform` + `Canvas(1024,768)` + `App(platform, session_prototype=true)`，通过 `step_frame` / `step_input` / `tap` 驱动真实 UI 帧、按键与摇杆输入、以及音频回调 | `App`、`EditHistory`、`AppBounce`、`AppFill`、`AppPerformanceMacro`、`AppPerformanceAxes`、`SessionGrid` |
| `EventRecorder` | 继承 `Engine::Observer` 的**无锁固定容量**音频线程事件记录器（回调内零堆分配），用于精确验证 Swing、非 4/4 小节线、Fill 切入/交接的采样级时序 | `Engine::Observer` (`note_on` / `session_event`) |
| `DspMetrics` / `analyze_stereo` | 离线信号质量分析器：NaN/Inf、Peak/RMS、DC 偏移、静音占比、全局一阶/二阶差分与局部尖峰比、以及接缝处（Slice / Loop / Bounce 边界）瞬态突变与能量包络跳变检测 | 对生产渲染的 float32 立体声缓冲与解码后 `SampleData` 进行实测 |

### 2.2 覆盖的真实生产代码路径与测试矩阵

`tests/headless/headless_tests.cpp` 包含 9 大测试组（0–8）：

- **Test 0 — DSP 分析器自检与对抗变异测试 (`test_dsp_analyzer_adversarial_mutations`)**：
  先用真实 `OfflineEngineDriver` 渲染一段纯净对称信号，再逐一注入 **8 类对抗故障**（单采样 `NaN`、`+Inf/-Inf`、`+0.15` 直流偏置、全零静音、单采样 Click 脉冲、接缝阶跃断层、接缝能量骤降、1 采样帧数偏差），验证分析器对每类故障均可稳定检出。
- **Test 1 — 全引擎模式生命周期与动态热切换 (`test_all_engine_modes_and_clean_switching`)**：
  逐一验证全部 6 种内部发声模式（Plaits Macro Synth 多模型、Sampler Single、Slicer 含瞬态切片、Drum Kit 嵌入式工厂 WAV + Choke 组、Multisampler 真实 SFZ 三音区、Grain），随后在播放态连续热切换 `Macro -> Single -> Slice -> Kit -> Multi -> Grain -> Macro`，并验证 `stop()` 后 `active_voices() == 0`（无残留声部泄漏）。
- **Test 2 — 块大小与多线程辅助渲染确定性 (`test_block_sizes_and_worker_thread_determinism`)**：
  在 6 轨全引擎混音下关闭观测器（`HarnessConfig::enable_observer = false`，避免 `Engine.cpp:2784` 因 `observer_ != nullptr` 跳过并行派发，并断言 `peak_voices >= 4 >= parallel_min`），交叉验证 `block_size ∈ {128, 256, 512, 1024}` × `worker_threads ∈ {0, 1, 2, 3}`：验证同一块大小下 `workers=1/2/3` 与 `workers=0` 在真实 `render_jobs()` 并行派发下**位级完全一致**（`maxDiff == 0.0f`），并验证 `kSubBlock=12` 对齐块大小（`192` vs `768`）跨块一致。
- **Test 3 — Swing 边界值与单轨覆盖 (`test_swing_edge_values_and_per_track_override`)**：
  覆盖 `Off (50%)`、`58%`、`66%`、`75%` × `1/16` 与 `1/8` 网格 + `Track::swing` 单轨覆盖，校验 `ProjectFile` 读写往返一致性，并通过 `EventRecorder` 验证引擎实际触发时间戳与 `swing_tick()` 理论值偏差 `<= kSubBlock (12 采样)`。
- **Test 4 — 非 4/4 拍号读写往返与渲染 (`test_non_4_4_time_signatures_roundtrip_and_render`)**：
  覆盖 `3/4`、`5/4`、`7/8`、`10/8`、`15/16`（含奇数步 Swing 尾步不偏移边界），校验 `save_project`/`load_project` 往返与第二小节第一拍采样级对齐。
- **Test 5 — 确定性离线 Bounce (`test_bounce_to_slicer_and_sampler_real_app`)**：
  经由真实 `App::bounce_clip` -> `render_offline_frames` -> `encode_wav16` -> `publish_recorded_wav` -> `App::load_sample` -> `EditHistory` 完整路径，交叉测试 `bounce to slicer` 与 `bounce to sampler`（覆盖 `4/4@120`、`5/4@135`、`7/8@142.5`、`3/4@90` 的 1/2 小节）：断言帧数与 `App::bounce_frames` **0 采样漂移**、无 NaN/Inf、DC 受控、非静音、切片接缝重播无爆音、单步 Undo 完整回退、重复 Bounce 位级一致（`pcm == first_pcm`）以及落盘重载有效。
- **Test 6 — 受保护定制契约：Performance Macro 与 Performance Axes (`test_performance_macro_contracts`)**：
  - `AppPerformanceMacro` / `PerformanceMacroDsp`：真实 `R2+Y` 按键进入、`HighPass`/`LowPass`/`Stutter`/`TapeStop`/`HalfTime`/`Wash`（含 `R1` 翻页 Bank 1/2）、临时 Group A/B 静音与单轨 Solo、退出后 `performance_macro_busy() == false` 且 `save_project` 与基线**字节级一致**（绝不污染永久混音器状态）；以及 `set_perform_action_recording` 录制与 Undo 干净回退。
  - `PerformanceMapping` / `EnginePerformance`：4 轴映射交换与 Undo/Redo、`performance_value` 越界与 NaN/Inf 钳位、以及 `Macro1 -> LowPass Cutoff` 从 `-1.0` 到 `+1.0` 连续扫描时的**单调频谱亮度响应**与归零复位。
- **Test 7 — 受保护定制契约：8x3 Fill Scenes (`test_fill_scenes_8x3_non44_and_high_swing`)**：
  - **7A (`EngineFill`)**：在 `5/4` 与 `7/8` 非 4/4 拍号叠加 `66%–75%` 高 Swing 下，覆盖 1/2 小节 Fill 行、多轨并行 Fill（不干扰未参与列）、中段切入相位对齐（不回放历史音符）、严格断言当前 `EngineFill::schedule_fill_notes` 直拍调度契约（无 `||` 模糊放水，对应审计报告 D5）、自然结束无缝交回底层 Session 片段（长按不自动重复）、提前松手立即释放并恢复底层轨道、以及 8x3 Fill 布局 `ProjectFile` 往返。
  - **7B (`AppFill` 端到端 UI 编排)**：通过真实 Session `kX` 菜单进入 `Edit Fill Scenes`（`App::open_fill_scenes`），在 `App` 实时 `session_grid_` 上创建 Fill Clip（`kA`）、进入 Fill 钢琴卷帘写入音符、通过 `kX` 菜单调整行长为 2 小节（`7/8`）并 Arm Fill 2、在 Performance Macro 叠加层（`R2+Y` + 按住 `Right`）实时触发并断言 `FillResult::Playing` 与有效音频输出（`rms_total > 0.005`）、以及 `Clear Fill clip` 与 Undo 恢复。
- **Test 8 — 模糊测试与极端边界 (`test_fuzz_and_edge_cases`)**：
  极端 BPM（`20 BPM` 与 `300 BPM` 及播放中 `set_tempo_override` 剧烈跳变）、空 Clip 播放与 Bounce 拒绝不污染状态、零长度/反向区间切片（`start == end`、`start > end`、4 帧极短采样、0 瞬态静音采样、0 长度音符）、连续三跳级联 Bounce（`Tr0 -> Tr1 Slicer -> Tr2 Sampler -> Tr3 Slicer`）、以及 2 个 helper 线程下 7/8 + 72% Swing 同时高频切换 8x3 Fill 行 + 扫描全套 Performance Macro FX 与 6 路 Performance Axes 的并发风暴测试。

---

## 3. 如何添加新的测试用例

### 3.1 在现有套件中追加用例

在 `tests/headless/headless_tests.cpp` 中新增一个测试函数（例如 `test_my_dsp_feature()`），并在 `main()` 中调用即可：

```cpp
void test_my_dsp_feature() {
  std::printf("[TEST] 9. My custom DSP contract\n");
  HarnessConfig cfg;
  cfg.block_size = 512;
  cfg.worker_threads = 2;

  OfflineEngineDriver driver(cfg);
  const auto assets = driver.mount_mixed_engine_assets();
  Project p = make_mixed_engines_project(assets, 128.0f, 5, 4, 66, SwingGrid::Sixteenths);

  CHECK(driver.submit_project(p) > 0);
  driver.engine().locate(0);
  driver.engine().play();

  std::vector<float> audio;
  driver.render_frames(expected_frames_for_ticks(p.tempo, p.bar_ticks()), audio);
  const auto m = analyze_stereo(audio, Engine::kSampleRate, {audio.size() / 4});
  CHECK_MSG(!m.has_nan_or_inf() && m.rms_total > 0.01f && m.max_seam_diff < 0.35f,
            format_dsp_report(m));
}
```

### 3.2 新增涉及 `App` / Bounce / UI 状态机的用例

使用 `HeadlessAppSession` 即可自动创建带临时根目录（支持真实 `CaptureFile` / `publish_recorded_wav`）的完整无头应用实例：

```cpp
HarnessConfig cfg;
HeadlessAppSession session(cfg, /*session_prototype=*/true, /*create_temp_root=*/true);
session.platform().files[App::kAutosaveName] = save_project(my_project);
CHECK(session.start());
CHECK(session.app().bounce_clip(0, clip_id, /*to_sampler=*/false));
session.step_frame(kR2 | kY);  // 模拟真实按键输入并步进音频回调
session.stop();
```

### 3.3 新增独立的无头测试可执行目标

如需创建单独的测试二进制，只需在 `tests/headless/targets.cmake` 中追加目标并链接 `twill_headless_harness`：

```cmake
add_executable(twill_my_headless_test
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/headless/my_test.cpp
)
target_link_libraries(twill_my_headless_test PRIVATE twill_headless_harness)
target_compile_options(twill_my_headless_test PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)
add_test(NAME twill_my_headless_test COMMAND twill_my_headless_test)
```

---

## 4. 失败诊断指标解读指南

当 DSP 断言失败时，`format_dsp_report(metrics)` 会打印如下格式的一行诊断信息：

```text
frames=96000 (2.000s) nan=0 inf=0 peak=0.7207 rms=0.12676 dc=0.04758 active=100.00%
maxDiff=0.5176@18145 maxD2=0.6611@18305 maxImp=0.3120@18304 maxSpike=8.23@11697
seamDiff=0.0921 seamSpike=3.12 seamJump=5.36dB@84000
```

各字段的物理含义、正常范围与常见故障排查方向如下：

| 指标 | 计算方式 | 正常参考阈值 | 异常时的典型根因 |
|---|---|---|---|
| `nan` / `inf` | 统计所有 L/R 采样中的 `std::isnan` / `std::isinf` | **严格为 `0`** | 滤波器系数发散、除零、未初始化延迟线、极小/负采样率、越界读取 |
| `frames` (`duration_sec`) | 实际输出立体声帧数 vs 独立预言 `expected_frames_for_ticks(bpm, ticks)` | **Bounce 严格 0 漂移**；事件时序允许 `<= kSubBlock (12)` 采样网格误差 | 拍号 `bar_ticks()` 计算错误、Tempo 舍入不一致、重复截断/多写一帧 |
| `peak` / `rms` / `active` | 绝对峰值、立体声均方根、非静音帧占比（`>= 1e-6`） | 有效信号 `rms > 0.005`（深度低通闭合时 `> 0.001`），主限幅器下 `peak <= 1.0~1.5` | 静音异常说明快照未采用、声部被误静音、采样加载失败或音符落出循环区 |
| `dc` (`max_abs_dc`) | `max(\|mean(L)\|, \|mean(R)\|)` | 纯对称波形/合成信号 `< 0.02`；含真实工厂底鼓（`36 Kick.wav`）或非对称脉宽 Plaits 混音 `< 0.08` | 若突增至 `> 0.10` 以上，通常表示滤波器/饱和器直流漂移、包络未归零或缓冲截断偏置 |
| `maxDiff@frame` | 全局最大相邻采样差 `max \|x[n] - x[n-1]\|` 及位置 | 平滑合成器/Bounce `< 0.35`；瞬态鼓组 `< 0.75`；出现 `> 0.85` 需重点检查 `@frame` 附近波形 | 声部硬切断（未走 5ms `cut_left` 淡出）、循环点未平滑、相位跳变 |
| `maxD2@frame` | 全局最大二阶差分 `max \|x[n] - 2x[n-1] + x[n-2]\|` | 平滑合成/Bounce `< 0.35–0.50`；全混音/鼓组 `< 0.90–0.95`（单采样 `+0.6` 爆音会冲高至 `~1.20`） | 单采样爆音脉冲、1 采样丢帧、插值器越界、跨块状态未衔接 |
| `maxImp@frame` | 孤立单采样脉冲检测：`d_prev` 与 `d_next` 异号时的 `min(\|d_prev\|, \|d_next\|)` | 平滑合成/Bounce `< 0.25`；全混音/鼓组 `< 0.45`（单采样 `+0.6` 爆音直接触发 `~0.60`，且对合法锯齿波折返与静音起音零误报） | 非接缝单采样 Click/Pop 尖刺、音频回调内脏写/越界毛刺 |
| `maxSpike@frame` | `\|x[n]-x[n-1]\| / (局部 64 帧均值差分 + 1e-3)` | 连续平滑渲染 `< 8–20`；孤立 Click/Pop 会冲高至 `> 25–600` | 非乐音性的单点爆音、环形缓冲区读写指针碰撞 |
| `seamDiff` / `seamSpike` / `seamJump` | 仅在指定接缝帧（切片点、小节循环点、Fill 切入点）±2 帧与前后 64 帧窗口内检测阶跃、局部尖峰比和 RMS 能量跳变（dB） | 切片重播 `seamDiff < 0.45`、`seamSpike < 18`、`seamJump < 24 dB`（平滑长音 `< 6 dB`） | Slicer 切片边界未淡出、Bounce 尾音截断硬切、Fill 切入/交接未释放旧声部 |

### 关于块大小与线程确定性的特别说明

1. **多 helper 线程确定性**：`Engine` 按固定声部顺序累加各线程渲染结果，因此**在同一 `block_size` 下，`workers = 0, 1, 2, 3` 必须达到位级一致（`maxDiff == 0.0f`）**；若出现非零差异，即为线程竞争或非确定性共享 RNG 状态泄漏。
2. **跨块大小一致性**：`Engine::kSubBlock = 12`。对于非 12 整数倍的常用回调块大小（`128/256/512/1024`），块尾余数子块切分点略有不同（如 `512 % 12 = 8`、`1024 % 12 = 4`），实测最大采样差在 `~0.0007–0.009`（RMS 差 `< 0.1%`）；而在 12 的整数倍块大小（如 `192` vs `768`）下应保持采样级精确一致（`< 1e-5`）。
