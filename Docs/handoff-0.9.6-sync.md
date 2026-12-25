# TwillMove 上游同步（`v0.9.6..v0.11.0`）、无头测试与 DSP 压测交接报告

> **交付工作树**：`/Users/liyuchen/Desktop/TwillMove/source/TwillMove-sync`  
> **工作分支**：`chore/sync-0.9.6-to-0.11.0-and-dsp-harness`（基于 `fa07313` / `v1.0.3` / `origin/main`）  
> **关联文档**：
> - 上游差异与本地回归审计：[`Docs/audit-upstream-0.9.6.md`](audit-upstream-0.9.6.md)
> - macOS 无头 DSP 测试指南：[`Docs/headless-dsp-testing.md`](headless-dsp-testing.md)
> - DSP 持续压测基线与 RT 安全分析：[`Docs/dsp-benchmark-baseline.md`](dsp-benchmark-baseline.md)
> - 压测原始 JSON 数据：[`Docs/dsp-benchmark-baseline.json`](dsp-benchmark-baseline.json)

---

## 1. 分支状态、保护核验与原子 Commit 清单

### 1.1 关键祖先事实与保护分支核验
- **上游分叉实测**：本地 TwillMove `v1.0.3`（`fa07313`）已直接分叉自上游 `v0.9.6`（`835a9cd03bfe71ca16f84dc9798dfc9e7832d19c`），即 `v0.9.0` 引擎拆分、`v0.9.3` Swing、`v0.9.6` 拍号与轻量化休眠辅助线程均已在祖先链中（`v0.9.6..fa07313` 领先 53 commits，`fa07313..v0.9.6` 为 0 commits）。按确认口径，本轮同时完成 **(a)** 本地 `v0.9.6..fa07313` 对 `v0.9.0..v0.9.6` 机制的回归审计，以及 **(b)** 线上上游 `v0.9.6..v0.11.0`（`97f8b04`，8 commits / 43 files）的全量审计与受控移植。
- **保护分支与原工作树完全未动**：
  - `main` (`source/TwillStudio`)：`94abc7778d6fc99b4756f978c48760826c62d226`（工作区干净，未修改）
  - `feat/grain-sampler` / `origin/main` (`source/TwillMove-grain`)：`fa07313c92944e4e335a3d1d09092c6c722fd33b`（未修改，原有未跟踪文件 `Docs/images/promo-clips-on-your-handheld.png` 原样保留）
  - `twill-move/main`：`835a9cd03bfe71ca16f84dc9798dfc9e7832d19c`（未修改）
  - 上游只读跟踪：`remotes/upstream/main`（`97f8b04`）及独立命名空间 `remotes/upstream-tags/v0.9.7..v0.11.0`（未覆盖任何本地 tag）
- **垃圾产物核验**：`git ls-files` 确认无任何 `build/`、生成 `.wav`、`.o`/`.a`/`.dylib` 或临时缓存入库；临时只读对比 worktree 已清理。

### 1.2 原子 Commit 清单（`fa07313..HEAD`）

| 序号 | Commit SHA | 提交说明 | 变更范围 |
| ---: | --- | --- | --- |
| 0 | `fa07313` *(基线)* | `feat(startup): Bitwig-style Startup Hub & projects manager (v1.0.3)` | 分叉基线 |
| 1 | `afa39fa` | `build(tests): add optional cmake hooks for headless tests and dsp bench` | `CMakeLists.txt` (+8) |
| 2 | `9e747ea` | `docs(audit): add upstream v0.9.6..v0.11.0 audit and local regression report` | `Docs/audit-upstream-0.9.6.md` (+267) |
| 3 | `5f02896` | `fix(engine): port stepped Plaits quantization, kit zone reporting, and sampler mod/lane fixes` | `Project.h/.cpp`, `PlaitsVoice.cpp`, `Engine.h/.cpp` (+67/-9) |
| 4 | `e417fa6` | `fix(app): defer autosave during playback, fsync handheld writes, and align short-meter warp floor` | `App.cpp`, `Sdl2Platform.cpp` (+10/-2) |
| 5 | `7224ee9` | `fix(ui): port nearest-grid cursor selection, arrangement cursor inset, and Stage 1B unit tests` | `PianoRollView.cpp`, `ArrangementView.cpp`, `tests/tests.cpp` (+284/-8) |
| 6 | `d1565ea` | `test(headless): add macOS offline DSP harness, regression suite, and testing guide` | `tests/headless/*`, `Docs/headless-dsp-testing.md` (+3129) |
| 7 | `c1c4513` | `perf(bench): add sustained DSP benchmark, RT alloc tracker, sanitizers, and baseline report` | `tests/bench/*`, `Docs/dsp-benchmark-baseline.{md,json}` (+3940) |
| 8 | `fab6590` | `fix(engine,ui): clamp arrangement cursor inset and clear live-note lane fallback on stop` | Round 2 审查修复：`Engine.cpp`, `ArrangementView.cpp`, `tests/tests.cpp`, `Docs/audit-upstream-0.9.6.md` (+35/-3) |
| 9 | `05511a1` | `test(headless): enforce real worker dispatch, non-seam click bounds, and AppFill UI authoring` | Round 2 审查修复：`tests/headless/*`, `Docs/headless-dsp-testing.md` (+218/-52) |
| 10 | `e10b901` | `perf(bench): gate all RT and worker allocations, fix calloc flag, and auto-manage baseline worktree` | Round 2 审查修复：`tests/bench/*` (+187/-40) |
| 11 | `ab48a6b` | `docs(bench): refresh Round 2 baseline-vs-candidate JSON and report on e10b901` | 最终对齐 `e10b901` 的 `Docs/dsp-benchmark-baseline.{json,md}` |
| 12 | *(本提交)* | `docs(handoff): add upstream sync and DSP harness handoff report` | `Docs/handoff-0.9.6-sync.md` |

---

## 2. 上游 `v0.9.6..v0.11.0` 已迁入项、暂缓项与人类拍板清单

### 2.1 已安全迁入项（Stage 1B + Round 2 审查加固，零 Schema/契约冲突）
全部严格保护 **Performance Macro 视图**、**8×3 Fill Scenes**、**Bounce to Slicer / Sampler** 与 **Grain Format 5**：
1. **`v0.9.7` (`7a22c71`) 播放期延迟 Autosave + 手持 Linux `fsync`**（`e417fa6`）：`App::autosave()` 在 `engine_->playing()` 时延迟写盘（直接消除 TrimUI Brick Pro 播放期 SD 卡访问静电底噪），`Sdl2Platform::write_file()` 在 `TWILL_HANDHELD && __linux__` 下复用 `AppStorage::replace(..., true)` 执行文件+目录 `fsync`。
2. **`v0.9.8` (`792ea0e`) Plaits 离散参数居中量化**（`5f02896`）：`stepped_harmonics()` / `stepped_timbre()` 消除 Plaits #7/#14 步进边界滞回漂移，原生引擎 #24/#25 提前返回不受影响。
3. **`v0.9.10` (`aedf613`) Sampler Live 音符 Lane 回退 + 传统 Modulator 驱动 `Start`/`FineTune`**（`5f02896` + `fab6590`）：修复旧工程传统 Modulator 调制与实时试奏忽略自动化轨的问题；Round 2 加固在 `Command::Stop` 立即清零 `lane_counts_` 并用 `playing_` 守卫，杜绝跨停播边界读取陈旧 lane 值，且已核验与 `Grain` / `Mod Matrix` 无双重叠加。
4. **`v0.9.9` (`d8ec073`) `Engine::sounding_zones()` 上报 Drum Kit 活跃 Pad**（`5f02896`）：无锁 `memory_order_relaxed` 原子写暴露活跃鼓垫 `0..15`。
5. **`v0.11.0` (`97f8b04`) PianoRoll `note_under_cursor()` 最近网格线归属修复**（`7224ee9`）：保留本地 `kit_track` 与 `step_focus_` 快速路径，修复微调提前的音符误抢前一格光标（未触碰任何摇杆逻辑）。
6. **`v0.9.7` (`7a22c71`) Arrangement 光标角水平内缩**（`7224ee9` + `fab6590`）：左右内缩 `3 * u(1)` 防串入相邻 Clip，Round 2 增补宽度钳制保证高缩放/极窄 Clip 下 `cur.w >= 2`。
7. **本地回归修复：统一 `App::warp_track_sample_to_bpm()` 短拍号下界**（`e417fa6`）：`bar_beats` 下界由 `1.0` 对齐 `Engine.cpp:989` 的 `0.25`，修复 `1/8`、`1/16`、`3/16` 拍号下离线 OLA Warp 与实时 `fit_bars` 不一致。

### 2.2 明确暂缓项与硬性阻断原因（详见 [`Docs/audit-upstream-0.9.6.md`](audit-upstream-0.9.6.md)）
- **致命二进制/枚举 Schema 碰撞（阻断 `v0.9.8..v0.9.10` 模型直接合入）**：
  - `ParamId` 碰撞：本地 `31 = kParamGrainPosition, 32 = kParamGrainSize` vs 上游 `v0.9.8` `31 = kParamTranspose, 32 = kParamLoopCrossfade`。
  - `TRAK` Chunk 碰撞：本地 `v15 = PerfArpSettings (5B), v16 = Grain (12B)` vs 上游 `v15 = kit.attack (64B), v16 = slice_cuts, v17..21 = transpose/loop_xfade/glide/sound_preset/legato-off`。
  - **正确后续方案**：冻结 `TRAK` v14/15/16 永不改动，新增独立可选 Chunk（如 `TRK2` / `SMFX v2`）并重分配无冲突 `ParamId`（`11 / 34 / 35`）。
- **RT 内存陷阱（严禁照搬）**：上游 `v0.9.8` `Snapshot.cpp` 的 `SnapSampler::set()` 在音频线程栈上构造含 `std::string` / `std::vector` 的 `SamplerSettings`；必须永久保留 TwillMove 零分配的 `SnapSamplerParams::set()`。
- **行为/依赖冲突项**：
  - `v0.9.7` `Voices -> Polyphony` 更名上移（破坏 `tests/tests.cpp:4035` 并与 Sound 页顶部 4-Macro 布局冲突；本地 `App::set_sound` 已保留 `t.voices`）。
  - `v0.9.10` Legato 自动滑音（强依赖 `kParamGlideTime = 0 (Off)` 与 `TRAK v21`，单独移植会强制改变所有现有 Legato 曲目）。
  - `f38eb12` 离线渲染进度条（需在 Stage 2 手工改写，严格保留本地 `StemSet`/原子发布/静音校验边界）。
  - `v0.10.0` PipeWire/ALSA 音频输出设备选择与 USB DAC 热插拔（需在 Stage 2 结合 Brick Pro NextUI/KNULLI 实机验证）。

### 2.3 需人类拍板的产品 / UX 冲突决策清单

| 编号 | 上游特性 / 问题 | 与 TwillMove 现状冲突点 | 决策选项 |
| --- | --- | --- | --- |
| **D1** | `v0.11.0` PianoRoll 双摇杆调力度/微调时间 | 与本地“左摇杆作 D-pad 导航 + Play 模式双摇杆 4-Macro + DrumQuick 快捷力度”重叠 | A. 跳过上游摇杆；B. 仅右摇杆用于 PianoRoll 微调；C. 新增设置开关 |
| **D2** | `v0.9.8/0.9.9` 全屏 SampleEditor / SliceEditor / KitEditor | 需适配 Material 3 主题、`AppStorage` 便携存储安全边界，且 `KitEditor` 缺少本地每槽 `KTFX` (`filter`/`drive`/`start`) 并强制 `fold_kit_envelope` | A. 全量重写适配 M3 + `KTFX` + `AppStorage`；B. 先移 SampleEditor + SliceEditor，暂缓 KitEditor |
| **D3** | `v0.10.0` PianoRoll Transform（Random/Ramp/Humanize） | 需融入 `L1/R1` 语义标签页 X-菜单并明确对静音 Step（`Note::enabled == false`）与 `scale_lock` 的规则 | A. Stage 2/3 引入并跳过静音 Step；B. 暂缓 |
| **D4** | `v0.9.7` Arrangement 多 Clip 框选/复制/粘贴 | 与本地跨 Session/Arrangement 共享剪贴板 `AppClipClipboard` 存在单/多 Clip 语义差异 | A. 扩展 `AppClipClipboard` 支持多 Clip；B. 仅移 `L1+Y` Unlink |
| **D5** | **本地既有回归**：Session & 8×3 Fill Scenes 忽略 Swing 与 Track Timing | Arrangement 与 Bounce 均应用 `t.swing`/`t.timing_ms`，但 Session/Fill 调度直拍，导致试听与 Bounce 律动不一致 | A. 独立立项补齐 Session/Fill Swing（同步更新 `SessionTake` 对齐规范）；B. UI 明确标注并让 Bounce 对齐 Session 试听 |

---

## 3. 全量实测命令、Sanitizer 结果与两轮对抗审查闭环

### 3.1 最终通过验证命令与实测结果（`HEAD = ab48a6b`，代码 `e10b901`，零编译告警）

| 验证维度 | 实际执行命令 | 退出码 | 关键实测输出 |
| --- | --- | ---: | --- |
| **Release 全量测试** | `cmake -S . -B build/verifier-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DTWILL_M1_DEMO=ON && cmake --build build/verifier-rel --target twill_tests twill_session_tests twill_loop_export_tests twill_headless_tests twill_dsp_bench` | `0` | 全部目标零 warning 编译；`otool -L twill_headless_tests` 仅链接 `libc++.1.dylib` 与 `libSystem.B.dylib`（确认零 SDL/硬件依赖） |
| 既有核心回归 | `./build/verifier-rel/twill_tests` | `0` | **184 tests, 0 failed checks**（`golden_render` 与黄金样本一致；含 6 个 Stage 1B + Round 2 新增单测） |
| Session / Loop 回归 | `./build/verifier-rel/twill_session_tests && ./build/verifier-rel/twill_loop_export_tests` | `0` | `Session gates: 0 failed checks`；`Loop export Engine/PCM/storage checks passed` |
| **macOS 无头 DSP 套件** | `./build/verifier-rel/twill_headless_tests` | `0` | **896 checks, 0 failures**（覆盖全 6 引擎模式、真多线程 `enable_observer=false` 确定性、Swing/非 4/4 往返、Bounce to Slicer/Sampler、Performance Macro、真实 `AppFill` UI 编排、极端 Fuzz） |
| **全量前/后对比 + Sanitizers** | `tests/bench/run_bench_and_sanitizers.sh --all` | `0` | 自动创建并清理 `fa07313` 只读 worktree，刷新 [`Docs/dsp-benchmark-baseline.json`](dsp-benchmark-baseline.json)（耗时 1m31s，全 7 场景 `failures=0`, `alloc=0/0`, `NaN/Inf=0`） |
| **ASan + UBSan** | `build/verifier-asan` (`-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined`) 跑 `twill_tests`、`twill_headless_tests`、`twill_dsp_bench --mode asan` | `0` | `twill_tests` 184/184、`twill_headless_tests` 896/896、`twill_dsp_bench --mode asan` `failures=0`，零越界/UB/泄漏 |
| **TSan** | `build/verifier-tsan` (`-O1 -g -fno-omit-frame-pointer -fsanitize=thread`) 跑 `twill_dsp_bench --mode tsan` | `0` | `workers=3` + 3 线程 `control_storm_mt_w3` `failures=0`，**零数据竞争、零死锁** |

### 3.2 两轮独立对抗审查与生产代码变异测试闭环（`@verifier`）

- **Round 1（审查 `c1c4513`）**：通过向生产源码注入真实故障并复查代码，共发现 **0 Blocker / 4 High / 5 Medium / 2 Low**：
  - **High #1**：`OfflineEngineDriver` 默认挂载 `observer_`，触发 `Engine.cpp:2784` `!observer_` 门控导致 Test 2 / 8E 从未真正派发到工作线程 → **已修复（`05511a1`）**：新增 `HarnessConfig::enable_observer = false` 并断言 `peak_voices >= 4`。
  - **High #2**：非接缝单样本 `+0.6f` 爆音（Mutation A/A2）逃逸常规测试 → **已修复（`05511a1`）**：新增独立单样本脉冲检测 `max_impulse_click` 与 `max_second_diff`/`max_local_spike_ratio` 门限并覆盖全 9 套件。
  - **High #3**：`twill_dsp_bench` 场景 2/3 未将 `rt_allocs > 0` 计入失败，且未捕获 `worker_loop` 分配（Mutations D1/D2c 退出码为 `0`）→ **已修复（`e10b901`）**：引入 `NonRtThreadGuard` 并在全场景严格对音频线程 + 全部工作线程执行 0 分配门禁。
  - **High #4**：Test 7A 存在 `fired_swung || fired_straight` 模糊断言，Test 7B 使用脱离 `App` 的本地 `SessionGrid` → **已修复（`05511a1`）**：断言精确直拍契约并重写 Test 7B 驱动真实 `App::open_fill_scenes` 全流程 + `rms_total > 0.005f`。
  - **Medium #5–#9 & Low #10–#11**：同步 JSON SHA 至 `e10b901`、校准全部热点行号、移除个人路径硬编码改为自动临时 `git worktree`、钳制 `ArrangementView` 光标宽度 `>= 2`、在 `Command::Stop` 清零 `lane_counts_` 防跨停播陈旧 lane、修正 Test 8D 循环断言改为独立 `expected_frames_for_ticks`、修正 macOS `calloc` 标志位 `8u -> 64u`（`MALLOC_LOG_TYPE_CLEARED`）并补齐文档说明。
- **Round 2（复验 `ab48a6b`，最终签发 `0 Blocker / 0 High / 0 Medium / 0 Low`）**：
  - **Mutation A-R2**（`Engine.cpp:3059` 非接缝样本 `15000` 注入 `+0.6f` click）：`twill_headless_tests` 退出 **`1`**，全 9 套件共触发 **71 项真实爆音失败**（`maxImp=0.59–0.60@15000`, `maxD2=1.20@15001`）→ 立即还原。
  - **Mutation B**（`Engine::render_block` 注入 `NaN`）：`twill_headless_tests` 退出 **`1`**（43 项失败且 `AppBounce` 拦截）→ 立即还原。
  - **Mutation C-R2**（`AppBounce.cpp:60` 帧数 `+1`）：`twill_headless_tests` 退出 **`1`**（9 项失败，Test 5 与 Test 8D 双重捕获）→ 立即还原。
  - **Mutation D1-R2**（`Engine::render_block` 注入 `std::malloc(64)`）：`twill_dsp_bench --scenario control_storm` 退出 **`1`**（`failures=2`，`sync_w0` 与 `mt_w3` 均捕获 `alloc=1(64B)`）→ 立即还原。
  - **Mutation D2c-R2**（`Engine.cpp:1990` `worker_loop` 注入 `std::malloc(128)`）：`heavy_polyphony` 退出 **`1`**（`failures=2`, `alloc=18(2304B)`）且 `control_storm` 退出 **`1`**（`failures=1`, `alloc=18(2304B)`）→ 立即还原。

---

## 4. 前后 DSP 压测对比总表（Apples-to-Apples）

> [!WARNING]
> **平台换算声明（严防 Mac M4 “假绿”）**：下表数据采集自 **Apple M4（10 核，空闲 P 核，`-O2 -DNDEBUG`，48 kHz）**，**仅用于抓取相对性能回归、RT 堆分配与多线程竞态隐患，绝不代表 TrimUI Brick Pro 算力已达标**。TrimUI Brick Pro（Allwinner A133P 四核顺序执行 Cortex-A53 @ 1.6–1.8 GHz，512 KB 共享 L2，3–5 GB/s 带宽）单核 DSP 算力约为 M4 P 核的 **1/15 ~ 1/25**（M4 上 `2.43%` 对应单核 A53 约 `36%–61%`），最终掌机算力与音频毛刺表现**必须**以真机实测为准。

| 场景 (`block`, `workers`) | 模拟时长 / 块数 | Baseline `fa07313` avg / p95 / p99 / p99.9 / max (%预算) | Candidate `e10b901` avg / p95 / p99 / p99.9 / max (%预算) | Δavg | RT/Worker Alloc | 峰值 `phys_footprint` |
| --- | --- | --- | --- | ---: | ---: | ---: |
| `heavy_polyphony_b512_w0` *(8 轨全引擎 + 7/8 + 70% Swing)* | 20.0 s / 1875 | `2.37%` / `2.68%` / `2.82%` / `3.07%` / `3.12%` | `2.43%` / `2.72%` / `2.83%` / `2.99%` / `3.03%` | `+0.06%` | `0 / 0` (`0 B`) | `19.50 MB` |
| `heavy_polyphony_b512_w3` *(3 辅助线程并行)* | 20.0 s / 1875 | `1.59%` / `1.83%` / `2.49%` / `4.34%` / `5.05%` | `1.70%` / `2.14%` / `3.54%` / `4.93%` / `5.62%` | `+0.11%` | `0 / 0` (`0 B`) | `19.84 MB` |
| `heavy_polyphony_b1024_w0` *(Safe 长缓冲，单线程)* | 20.0 s / 938 | `2.37%` / `2.63%` / `2.78%` / `2.89%` / `3.02%` | `2.46%` / `2.73%` / `2.90%` / `3.68%` / `4.55%` | `+0.08%` | `0 / 0` (`0 B`) | `19.92 MB` |
| `heavy_polyphony_b1024_w3` *(Safe 长缓冲 + 3 线程)* | 20.0 s / 938 | `1.57%` / `1.75%` / `2.60%` / `3.93%` / `4.18%` | `1.67%` / `2.00%` / `3.03%` / `3.95%` / `4.04%` | `+0.09%` | `0 / 0` (`0 B`) | `20.06 MB` |
| `resample_churn_b512` *(24 轮交替 Slicer/Sampler)* | 23.8 s / 2232 | `0.58%` / `0.79%` / `0.83%` / `0.87%` / `0.91%` | `0.65%` / `0.86%` / `0.90%` / `0.96%` / `1.07%` | `+0.07%` | `0 / 0` (`0 B`) | `30.72 MB` *(稳态 `+0.041 MB/iter`)* |
| `control_storm_sync_w0` *(Macro+Fill+Snap 同步风暴)* | 15.0 s / 1407 | `1.82%` / `2.33%` / `2.47%` / `3.21%` / `3.35%` | `1.90%` / `2.42%` / `2.56%` / `3.15%` / `3.61%` | `+0.08%` | `0 / 0` (`0 B`) | `31.39 MB` |
| `control_storm_mt_w3` *(三线程并发 + 后台 Bounce)* | 15.0 s / 1407 | `1.65%` / `2.32%` / `3.34%` / `3.85%` / `5.10%` | `1.80%` / `2.87%` / `3.40%` / `4.52%` / `4.91%` | `+0.14%` | `0 / 0` (`0 B`) | `40.25 MB` |

- **结论**：Stage 1B + Round 2 改动相对基线 `fa07313` **零性能回归**（Δavg `+0.06% ~ +0.14%`，即 6–18 µs）；`v0.9.6` + `d745552` 多核辅助线程在满载 8 轨下稳定节省 **30%–32%** 均值预算；全部场景 `NaN = 0`、`Inf = 0`、`late_blocks = 0`、停播残留声部 `0`、Fill 漏音 `0`。

---

## 5. 尚未闭环的已知风险与 RT / 竞态疑点

以下均为代码基线既有风险（非本次 Stage 1B 新引入），建议按优先级纳入下一迭代修复：

1. **[高 | RT 栈风险] `Engine::adopt_inserts()` 音频线程 141.8 KB 栈拷贝**（`src/engine/Engine.cpp:2221`）：轨序重排时在 RT 回调栈上值拷贝 `16 × 9,072 B = 145,152 B` 的 `track_inserts_`（且 `sizeof(Engine) = 607,616 B`），在 512 KB 次线程栈上已实证可致爆栈风险，在 A53 512 KB L2 上预计造成 `+0.5–1.0 ms` 毛刺。**建议**：改为索引置换表或双缓冲指针交换。
2. **[高 | RT 锁与退避] 非 Linux/Plugin 构建下的 `wake_mutex_` 与全平台 `sleep_for(20us)` 退避**（`src/engine/Engine.cpp:2036,2070,2082,3186`）：Linux 掌机正常走无锁 `TWILL_FUTEX_WAKE`，但 macOS 与 `TWILL_PLUGINS` 构建仍在音频回调内加锁 `wake_mutex_`；且 `render_jobs()` 自旋 4000 次后调用 `sleep_for(20us)` 在调度抖动时有放大风险。
3. **[高 | 功能一致性] Session / 8×3 Fill Scenes 忽略 Swing 与 Track Timing**（`EngineSession.cpp:799-825`、`EngineFill.cpp:124-144`）：见决策项 **D5**。
4. **[中 | A53 缓存毛刺] 音频回调内 64–256 KB 同步清零/拷贝**：`PerformanceMacro.h:160`（`Wash` `128 KB`）、`PerformanceMacro.h:67-68`（`reset()` `256 KB`）、`Effects.cpp:356-360`（切换 `reverb_lofi` `64 KB`）、`TapeDeck.h:41,283`（`OverdubCopy` 每块 `128 KB`）。M4 带宽将其掩盖，A53 需实机盯测切换瞬间爆音。
5. **[中 | 行为细节] Session 同步 LFO 跟随 `tick_` 与 Sampler 子模式切换尾音**：`Engine.cpp:1558,1567` 同步 LFO 在 Session 下受后台 Arrangement 循环回卷影响；`set_sound()` 在 Sampler 内部切子模式时旧模式尾音不会立即截断。
6. **[低 | 测试与听感细节]**：`tests/tests.cpp:658` (`snapshot_handoff_under_load`) 在宿主机极高并发编译争抢下偶发因 SPSC 队列瞬时满而丢弃最后一帧 `submit`；`PerformanceMacro.h:204-213` `HalfTime` 重置瞬间第二个读指针会前瞻半周期历史环数据（安全取模无越界）。

---

## 6. TrimUI Brick Pro / NextUI 真机冒烟验收清单

> **部署前提**：以独立 Pak（如 `Twill Move.pak`）与独立数据根 `/mnt/SDCARD/TwillMove` 部署，确认不触碰原版 `TwillStudio` 数据目录；交叉编译前先在本地核对 `build/knulli` 或 NextUI 工具链输出。

- [ ] **1. 启动隔离与静默防噪（重点验证 Stage 1B `e417fa6`）**
  - 冷启动进入 Startup Hub，新建/加载一个含 8 轨（Plaits + Sampler + Slicer + Drum Kit + Multisampler + Grain）的工程。
  - 插入高灵敏度有线耳机，在 `Low (512)` 与 `Safe (1024)` 两种缓冲下连续播放 ≥ 2 分钟，期间高频修改音符/参数使工程变脏：**确认播放期间无定期 SD 卡读写“滋滋/咔哒”静电底噪（Autosave 延迟生效），按下 Stop 停播后立即落盘成功**。
- [ ] **2. 休眠 / 唤醒与异常断电恢复**
  - 播放中触发短按电源休眠 → 等待 10 秒唤醒 → 检查音频是否无爆音恢复、双摇杆/肩键无粘连、时钟无漂移。
  - 编辑后正常保存并执行快捷退出，再重启确认工程与便携包完整性（验证手持 Linux `fsync`）。
- [ ] **3. Ableton Move 重采样闭环（Bounce to Slicer / Bounce to Sampler）**
  - 分别在 `4/4`、`5/4`、`7/8` 拍号（叠加 66%+ Swing）下执行 **Bounce to Slicer** 与 **Bounce to Sampler**：
    - 确认播放自动停止后再渲染，进度流畅无卡死；
    - 试听新生成的 Slicer 切片接缝与 Sampler 循环接缝，**确认无突变爆音、无截断/时长漂移、Undo 一步无损回退**；
    - 连续执行 5 次以上重采样后检查 `MemAvailable` 无持续泄漏。
- [ ] **4. 8×3 Fill Scenes 与 Performance Macro 现场切换**
  - 在 `7/8` 拍号满载播放中：进入 Performance Macro（`R2+Y`），依次扫动双摇杆 4-Macro、切换 Bank 1/2 全部 6 种 FX（**重点盯切入 `Wash` 与 `HalfTime` 瞬间有无单块爆音/xrun**）、临时 Mute/Solo Group A/B，退出浮层后核实常规 Mixer 设置未被改写。
  - 频繁触发并提前松开 8×3 Fill Scenes 不同行（1 bar / 2 bars），确认小节相位对齐与切回主乐段干净无悬挂声部。
- [ ] **5. 轨道重排、切换 `reverb_lofi` 与 Stage 1B 交互细节**
  - 满载播放中切换 `Clean / Lo-Fi` 混响与重排轨道顺序，观察有无听感卡顿（实机验证 `adopt_inserts` 141.8 KB 栈拷贝与 `init_reverb` 64 KB 清零的影响）。
  - 验证 Plaits #7 (Chiptune) / #14 (Chords) 旋钮档位与听感完全一致、PianoRoll 微调提前的音符不误抢前一格光标、Arrangement 高缩放下窄 Clip 光标框绘制正常、短拍号（如 `3/16`）下 Warp 与实时 `fit_bars` 速度一致。
