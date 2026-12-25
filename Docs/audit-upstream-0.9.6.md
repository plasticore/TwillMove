# Upstream `v0.9.6..v0.11.0` & Local Fork 深度技术审计报告

> **工作分支**：`chore/sync-0.9.6-to-0.11.0-and-dsp-harness`（基于 `fa07313` / `v1.0.3`）  
> **审计范围**：(A) 本地 `v0.9.6..fa07313`（53 commits）与上游 `v0.9.0..v0.9.6` 基础机制的交互及回归审计；(B) 上游 `LiminalKid/TwillStudio` `v0.9.6..v0.11.0`（8 commits / 43 files）逐文件与子系统风险矩阵、数据结构兼容性、实时音频线程安全评估及受控移植计划。  
> **受保护核心契约（零静默回归）**：  
> 1. Performance Macro 视图与 4-Macro 双摇杆工作流（`AppPerformanceMacro.cpp`、`AppPerformanceAxes.cpp`、`PerformanceMacro.h`）  
> 2. 8x3 Fill Scenes（`AppFill.cpp`、`EngineFill.cpp`）  
> 3. Ableton Move 风格重采样工作流（`AppBounce.cpp`、`AppTape.cpp`，Bounce to Slicer / Sampler）  
> 4. Grain Sampler 模式（`GrainVoice.h`、Project Format 5）及 TrimUI Brick Pro / NextUI / Material 3 UI 约束

---

## 1. 精确 Git 祖先关系与基线事实

所有数据均已通过只读 `git rev-parse` / `git merge-base` / `git rev-list` 实测核验：

| 引用 / 标签 | Commit SHA | 说明 |
|---|---|---|
| `v0.9.0` | `aa601c87b5f9232a2a16bb08881564a4f835c583` | 早期上游基线（annotated tag `8a7dd958`） |
| `v0.9.6` (`twill-move/main`) | `835a9cd03bfe71ca16f84dc9798dfc9e7832d19c` | **分叉共同祖先**（annotated tag `55070edd`） |
| `HEAD` (`v1.0.3`, `origin/main`) | `fa07313c92944e4e335a3d1d09092c6c722fd33b` | TwillMove 当前主线 |
| `upstream/main` (`v0.11.0`) | `97f8b047c79664105999434a900919d0d1a8ef24` | 上游最新主线（annotated tag `8b2f72b0`） |

### 分叉统计与上游提交清单
- `merge-base(fa07313, v0.9.6)` = `835a9cd03bfe71ca16f84dc9798dfc9e7832d19c`（**`v0.9.6` 已 100% 在本地基线中，未合并提交数为 `0`**）
- `merge-base(fa07313, upstream/main)` = `835a9cd03bfe71ca16f84dc9798dfc9e7832d19c`
- `v0.9.0..v0.9.6`：**9 commits**（`v0.9.1` KNULLI 日志冻结修复、`v0.9.2` 多核音频工作线程 + Delay/Chorus 越界修复 + 每声部独立噪声种子、`v0.9.3` 全局/单轨 Swing + Clip 拉伸延展、`v0.9.4` 电量指示器 + Arrangement 边缘滚屏、`v0.9.5` CLAP `embedded-hardware/2`、`v0.9.6` 非 4/4 拍号 + 轻量化休眠工作线程 + 并行插件块）——以上全部已包含在 `835a9cd`。
- `v0.9.6..fa07313`（TwillMove 本地领先）：**53 commits**。
- `v0.9.6..upstream/main`（上游新增）：**8 commits，涉及 43 个文件**（其中 **30 个文件**与本地 fork 有修改重叠，**13 个文件**为上游新增文件或本地未改动文件）：
  1. `f38eb12`（2026-12-07，Martin Curkovic）：PR #6 — 渲染确认卡片、自动停止播放、分帧进度条（`OfflinePass`/`RenderJob`）
  2. `81d79b7`（2026-12-09）：Merge PR #6
  3. `7a22c71`（2026-12-09，`v0.9.7`）：Arrangement 多 Clip 框选/复制/粘贴、渲染防息屏、Voices 更名并上移为 Polyphony、播放期延迟 Autosave + 手持 Linux `fsync`、Arrangement 光标角内缩
  4. `792ea0e`（2026-12-13，`v0.9.8`）：全屏 SampleEditor + LoopFinder + Loop Crossfade、全屏 SliceEditor + 手动切片（`slice_cuts`）+ Slicer `Transpose`、单声道 `Glide time`、Clip Unlink、`SoundHelp` 帮助行、Drum kit 单槽 `attack` + `fold_kit_envelope`、Plaits `stepped_harmonics`/`stepped_timbre`、`TRAK` v14→v19
  5. `d8ec073`（2026-12-13，`v0.9.9`）：全屏 `KitEditor`（16 pad 网格 + 文件夹填充 + 复制粘贴）、记住上次 `sound_preset`（`TRAK` v20）、文件浏览器记住上次目录、`Engine::sounding_zones` 扩展支持 Kit pads、PortMaster `min_glibc` 升至 `2.29`
  6. `aedf613`（2026-12-19，`v0.9.10`）：Legato 轨道全音符自动滑音 + Glide time `0 = Off`（`TRAK` v21）、Sampler `Start`/`Fine tune`/`Transpose` 自动化轨生效修复、Sampler 传统 Modulator 驱动 `Start`/`Fine tune` 修复
  7. `db25b3c`（2026-12-20，`v0.10.0`）：PianoRoll Transform 面板（`Vary.h`/`Vary.cpp`：Randomize / Ramp / Humanize）、手持 Linux 音频输出设备选择与 USB DAC 热插拔自动切换（PipeWire / ALSA）
  8. `97f8b04`（2026-12-21，`v0.11.0`）：PianoRoll 双摇杆控制力度与微调时间、`note_under_cursor()` 归属最近网格线修复

---

## 2. 本地 `v0.9.6..fa07313` 对 `v0.9.0..v0.9.6` 机制的交互与回归审计

### 2.1 Sampler / Slicer / Drum kit / Multisampler（+ Grain）引擎拆分与切换生命周期
- **现状与正确性**：
  - `App::open_engine_picker()`（`src/app/App.cpp:2366`）与 `App::set_sound()`（`src/app/App.cpp:2319`）将 24 个 Plaits 引擎、2 个原生合成器（`Hyper saw` #24、`4-op FM` #25）以及 5 种 Sampler 模式（`Single`/`Slice`/`Kit`/`Multi`/`Grain`）统一整合在分类选择器中。
  - `App::set_sound()` 保留 `t.voices` 不被覆盖；`Snapshot.cpp:121-124` 仅在快照层将 `Grain` 限制为 `min(st.voices, kGrainHeldVoices=3)` 且 `st.legato = false`，从而在不修改工程内原始 `Track::voices` 的前提下安全切回多复音引擎。
  - `AppBounce.cpp:109-135` 与 `AppBounce.cpp:311-322` 对 5 种 Sampler 模式（含 `Grain`）均做了完整的渲染预检，且 Bounce 落地时显式重置 `t.sampler = SamplerSettings{}`，不会残留旧 Kit/Preset 字段。
- **发现的问题与隐患**：
  1. **[中风险 / 行为瑕疵] Sampler 子模式切换时残留引用与尾音未截断**（`src/engine/Snapshot.cpp:152-156`、`src/engine/Engine.cpp:2530-2541`、`src/engine/Engine.cpp:2734`）：
     - `set_sound()` 在 `Sampler` 内部切换子模式（如 `Grain -> Kit` 或 `Kit -> Single`）时不清空 `sm.sample` / `sm.kit`。`build_snapshot()` 始终按非空路径解析 `st.sample` 与全部 16 个 `st.kit[k]`。
     - 当新快照到来时，`Engine.cpp:2530` 仅在 `v->sample` 不再被当前轨道任何字段引用时停掉声部，`Engine.cpp:2734` 仅检查 `t.instrument != v.instrument`（未检查 `mode`）。因此从 `Grain` 切到 `Kit` 时，已触发的 Grain 尾音会继续发声，且原采样指针持续被快照引用（虽只是 `App::samples_` 缓存指针、无额外内存拷贝，但与直觉略有出入）。
  2. **[中风险 / 功能缺陷] Sampler 传统 Modulator（`t.mods[m]`）与 Live 音符 Lane 缺失**（`src/engine/Engine.cpp:1055-1079`、`src/engine/Engine.cpp:1673-1681`）：
     - TwillMove 的 `start_voice()` 已为 sequenced 音符（`source != nullptr`）在触发点评估 `onset` 自动化轨，优于 `v0.9.6`；但对 **Live 弹奏音符（`source == nullptr`）** 未回退到当前播放位置的 `lane_values_[v.track]`（直接传 `count = 0`）。
     - `start_voice()`（`Engine.cpp:1064`）仅处理了新版 Mod Matrix（`t.matrix.routes`）对 `SamplerMode::Single` 的 `Start/End/Loop` 调制，未处理旧工程导入的传统 `t.mods[m]` 对 `kParamSampleStart` 的调制；`render_voice()`（`Engine.cpp:1673`）中传统 `t.mods[m]` 指向 `kParamFineTune` 时写入 `set.sampler.fine`，被非 Grain 采样器完全忽略（上游 `v0.9.10` 已修复这两项）。

### 2.2 Swing 数学与单轨 Swing 覆盖 vs Fill Scenes / Session / Arp
- **[高风险 / 已确认功能回归] Session Clips 与 8x3 Fill Scenes 完全忽略 Swing 与 Track Timing**：
  - **Arrangement 调度器**（`src/engine/Engine.cpp:1332-1397`）：`schedule_arrangement_track()` 先应用 `t.timing_ms` 偏移，`schedule_track()` 再调用 `unswing_tick(..., snap_->bar_ticks)` 与 `swing_tick(..., snap_->bar_ticks)` 计算摇摆触发点及摇摆后音符时值。
  - **Session 调度器**（`src/engine/EngineSession.cpp:799-825`，`schedule_session_notes`）：直接用 `active.last - turn` 对 `clip.notes` 二分查找并调用 `start_note(column.render_index, *it, tps, clip, active.run)`——**完全没有读取 `t.swing`、`snap_->swing_unit` 或 `t.timing_ms`**。
  - **Fill Scenes 调度器**（`src/engine/EngineFill.cpp:124-144`，`schedule_fill_notes`）：同样直接扫描 `slot.clip->notes` 调用 `start_note()`——**完全忽略 `t.swing` 与 `t.timing_ms`**（且 `Snapshot.cpp:430-454` 的 `fill_rows[row].unsupported_controls` 仅拒绝 lanes 和 P-Locks，并未拒绝非直拍 Swing）。
  - **连锁副作用（与 Bounce 交互）**：`AppBounce.cpp:277-291` 使用 Arrangement 离线渲染器隔离该 Clip，因此 **Bounce 会应用 `t.swing` 与 `t.timing_ms`**！这意味着用户在 Session 视图里听到的是直拍（Straight），一按 Bounce 导出的 Slicer/Sampler 音频却变成了摇摆拍（Swung），且 Session 切换回 Arrangement 时律动会发生突变。
  - **Arp 与 SongExport 现状（良性守卫）**：`AppArp.cpp:33-34`、`EngineArp.cpp:332`、`SongExport.cpp:263-264` 均已显式检测 `swing != kSwingStraight || timing_ms != 0` 并清晰拒绝（属于刻意约束而非静默错误）。
  - **建议**：保持本次 Stage 1B 不改动 Session/Fill 调度语义（避免影响现有 Session/Take 对齐测试 `tests/session.cpp`），将其登记为后续专门的 Session Swing/Timing 支持任务（需同步更新 `SessionTake` 对齐规则）。

### 2.3 非 4/4 拍号（`v0.9.6`）vs Session / Fill / Bounce / 同步 Delay & LFO
- **整体评估**：大部分核心路径正确通过 `Project::bar_ticks()` / `Snapshot::bar_ticks` / `Snapshot::bar_beats` 实现：
  - Session 新建 Clip 长度（`AppSession.cpp:229,473`）、量化启动边界（`EngineSession.cpp:318`）、Fill 行长度及 `METER!` 修复检查（`Session.cpp:198`、`AppFill.cpp:72-112`、`EngineFill.cpp:76`）、Bounce 整小节校验（`AppBounce.cpp:194-206`）、Tape 录放长度（`AppTape.cpp:90,105,595`）、同步 Delay（`Engine.cpp:2917` -> `Effects.cpp` `delay_division_beats(..., snap_->bar_beats)`）均已正确跟随拍号。
- **发现的 2 处细微回归**：
  1. **[低-中风险 / 数值不一致] `App::warp_track_sample_to_bpm()` 与实时 `fit_bars` 对短拍号下界不一致**：
     - 实时 Auto-Repitch（`src/engine/Engine.cpp:989`）：`const double bar_beats = std::max(0.25, double(snap_->bar_beats));`
     - 离线 OLA Warp（`src/app/App.cpp:2440`）：`const double bar_beats = std::max(1.0, double(project().bar_ticks()) / double(kTicksPerQuarter));`
     - 在 `1/8`（0.5 拍）、`1/16`（0.25 拍）、`3/16`（0.75 拍）等每小节不足 1 个四分音符的拍号下，实时 `fit_bars` 与离线 Warp 得到的采样长度与速度不一致。
  2. **[低-中风险 / 相位跳变] Session 模式下同步 LFO 绑定的是 `tick_` 而非 `grid_phase_`**（`src/engine/Engine.cpp:1558,1567`）：
     - `update_track_lfos()` 中，Matrix 同步 LFO（`tick_ / (beats * kTicksPerQuarter)`）与旧版同步 LFO（`tick_ / cycle`）均使用 Arrangement 播放头 `tick_`（它会在 `snap_->loop_start..snap_->loop_end` 处回卷）。在 Session 模式下，当非 4/4 拍号或奇数小节 Arrangement 循环（如 3 小节）搭配 2/4 小节同步 LFO 时，LFO 会在后台 Arrangement 回卷处发生相位跳变。

### 2.4 轻量化休眠工作线程（`v0.9.6`）vs `d745552`（Session & Take 并行声部渲染）
- **机制演进验证**：
  - `v0.9.6` 引入了 `kHelperSpinUs = 200` + `sleepers_` + `wake_mutex_`/`wake_` 的回调内休眠机制。
  - TwillMove 在 `cf0cae5` 中进一步为 Linux（TrimUI Brick Pro）实现了 `#define TWILL_FUTEX_WAKE 1`（`Engine.cpp:11,1945-2006,2046`）：用无锁 `SYS_futex(FUTEX_WAIT_PRIVATE / FUTEX_WAKE_PRIVATE)` 彻底移除音频回调线程上的 `wake_mutex_` 锁竞争，并将并发门槛设为 `parallel_min = TWILL_FUTEX_WAKE ? 5 : 2`（<5 声部时保持串行，不唤醒辅助核心）。
  - `d745552`（`v1.0.1`）移除了 `EngineSession.cpp:237` 的 `!workers_.empty()` 限制，允许 Session 与 Take 模式使用多线程声部渲染。
- **并发安全性核验结论（通过）**：
  - **Futex 内存序**：工作线程侧 `sleepers_.fetch_add(1, seq_cst)` → `epoch = wake_epoch_.load()` → 检查 `!quit_workers_ && !work_waiting()` → `FUTEX_WAIT_PRIVATE`；音频线程侧 `job_state_.store(..., release)` → `atomic_thread_fence(seq_cst)` → `sleepers_.load(seq_cst)` → `wake_epoch_.fetch_add(1)` → `FUTEX_WAKE_PRIVATE`。不存在丢唤醒（lost wakeup）竞争。
  - **Session/Take/Fill/Grain/Matrix 数据竞争检查**：`render_jobs()` 仅在 `!observer_` 时启用（`Engine.cpp:2760`），`render_voice()` 期间所有快照与 `session_runs_`/`fill_`/`lane_values_`/`performance_` 均为只读；所有写入仅限于各自独占的 `Voice`（含 per-voice `GrainVoice::seed_`、`MatrixVoice`）与 `job_out_[next]`；`release()` 内部的 `session_trace()` 在 `!observer_` 时立即返回；`update_modulators()`、`session_grid()`、`capture_session_take()`、`fill_edges()` 全部在 `render_jobs()` 之前于音频线程串行完成。
  - **结论**：`d745552` 与 `TWILL_FUTEX_WAKE` **无数据竞争、无实时音频锁（Linux）**，且完全保留 `v0.9.6` 轻负载低功耗特性。仅非 Linux 平台（macOS，未启用 `TWILL_FUTEX_WAKE`）仍保留 `v0.9.6` 原版 `wake_mutex_`。

### 2.5 工程文件格式兼容性与 RT 音频回调生命周期
- **RT 回调生命周期（验证通过）**：TwillMove 的 `incoming_`/`outgoing_` 无锁 SPSC 队列、背压重试、`session_note_owners_` 固定槽位延后回收（`EngineSession.cpp:645-667`）、以及 `clean_audition_synth_`/`used_audition_synth_` 预分配交换（`Engine.cpp:2399-2424`）确保音频回调内零堆分配、零析构，已由 `tests/m0/evidence.cpp` 覆盖验证。
- **工程文件格式分叉（严重冲突，详见第 4 节）**：本地已扩展至 `kProjectFormatGrain = 5`、`PROJ` v12、`TRAK` v16、`CLIP` v3 及多个扩展 Chunk（`GRNE`/`MMTX`/`KTFX`/`SMFX`/`SCLP`/`SESS`/`SONG`/`FILL`/`ROUT`/`IFX2`/`ACTN`），而上游在 `v0.9.8..v0.9.10` 中保持 `kFormatVersion = 1` 但将 `TRAK` 推进到 v21，直接导致 **`TRAK` v15/v16 与 `ParamId` 31/32 发生二进制与枚举 ID 双重碰撞**。

---

## 3. 上游 `v0.9.6..v0.11.0` 全量 43 文件 / 子系统风险矩阵

分类定义：
- **Safe Cherry-Pick**：逻辑独立或局部精确补丁，可直接摘取或极低成本合入，与四大核心契约零冲突。
- **Manual Port**：有明确收益，但因本地文件大幅重构或涉及 Schema/UI 差异，必须手动重写适配，不可 `git cherry-pick`。
- **Conflict Hotspot**：与 TwillMove 核心架构（4-Macro 双摇杆、Material 3 UI、TRAK/ParamId Schema、便携工程/存储安全）存在直接代码或产品语义冲突。
- **Skip or Defer**：属于上游品牌/打包元数据、测试或低优先级功能，应跳过或延后至产品评审后再决定。

### 3.1 引擎与音频核心（`src/engine/`，7 文件）

| # | 文件 | 上游 Commit(s) | 本地重叠 | 分类 | 行级 Diff 证据与受保护契约耦合分析 |
|---|---|---|---|---|---|
| 1 | `src/engine/PlaitsVoice.cpp` | `792ea0e` (0.9.8) | 是 (+216/-1) | **Safe Cherry-Pick** | 仅 2 行（`patch.harmonics = stepped_harmonics(...)` / `stepped_timbre(...)`）。本地新增引擎 #24/#25 在函数前半段提前 `return`，完全不影响，且精准消除 Plaits #7/#14 离散参数滞回误读。 |
| 2 | `src/engine/Engine.h` | `792ea0e`, `d8ec073`, `aedf613` | 是 (+553/-22) | **Manual Port** | 上游新增 `Voice::kit_attack`、`starting_clip_`、移除 `job_glide_` 原子量、更新 `sounding_zones()` 注释。本地已新增 `GrainVoice`、Session/Fill/Matrix/Take 成员；其中 `sounding_zones` 注释更新可直接合入，其余随具体特性分阶段手动移植。 |
| 3 | `src/engine/Engine.cpp` | `792ea0e`, `d8ec073`, `aedf613` | 是 (+1730/-217) | **Manual Port** | 包含 5 组独立变更：(a) `0.9.9` `voice_zones_` 上报 Kit pads（零风险，Stage 1B 可移）；(b) `0.9.10` Sampler live onset lane 回退 + 传统 Modulator `Start`/`FineTune`（需适配本地 `start_voice`/`render_voice`，且核验不与 `Grain` 双重施加，Stage 1B 可移）；(c) `0.9.8` `loop_xfade`/`transpose`/`slice_points`/`kit_attack`/`glide_seconds`（依赖 Schema 解决方案，延后 Stage 2）；(d) `0.9.10` Legato 滑音变更（强依赖 `kParamGlideTime=0 Off`，Stage 1B 严禁单独移植！）。 |
| 4 | `src/engine/Snapshot.h` | `792ea0e` (0.9.8) | 是 (+104/-3) | **Manual Port** | 上游向 `SnapSampler` 添加 `transpose`/`loop_xfade`/`kit[].attack` 并声明 `slice_points_for()`。本地已拆出 `SnapSamplerParams` 与 `Grain`/`fit_bars`/`kit.filter/drive/start`，延后至 Stage 2 随 Safe Schema 一并移植。 |
| 5 | `src/engine/Snapshot.cpp` | `792ea0e` (0.9.8) | 是 (+317/-14) | **Manual Port** | 上游新增 `slice_points_for()` 支持 `slice_cuts` 并传递新字段；注意本地 `SnapSamplerParams::set()` 已明确禁止在音频线程构造含 `std::string` 的 `SamplerSettings`（避免 RT 堆分配），上游 `SnapSampler::set()` 仍在构造 `SamplerSettings`——**切勿回退本地的无分配优化！** |
| 6 | `src/engine/LoopFinder.h` | `792ea0e` (0.9.8) | 否（新增） | **Safe Cherry-Pick**（Stage 2） | 纯离线算法头文件（`find_loops`, `period_at`），仅依赖 `SampleData`，零耦合、不进音频线程。待 SampleEditor 决定引入时原样合入。 |
| 7 | `src/engine/LoopFinder.cpp` | `792ea0e` (0.9.8) | 否（新增） | **Safe Cherry-Pick**（Stage 2） | 155 行自相关循环点查找算法（UI 线程调用，48 kHz 固定），与受保护契约零冲突；待 SampleEditor 阶段合入。 |

### 3.2 数据模型与工程序列化（`src/model/`，6 文件）

| # | 文件 | 上游 Commit(s) | 本地重叠 | 分类 | 行级 Diff 证据与受保护契约耦合分析 |
|---|---|---|---|---|---|
| 8 | `src/model/Project.h` | `792ea0e`, `d8ec073`, `aedf613` | 是 (+129/-13) | **Conflict Hotspot** | **致命碰撞**：上游 `kParamTranspose=31`、`kParamLoopCrossfade=32` 与本地 `kParamGrainPosition=31`、`kParamGrainSize=32` **直接冲突**！但 `stepped_harmonics`/`stepped_timbre` 声明可安全先移（Stage 1B）。`kParamGlideTime=11` 无冲突；`Transpose`/`LoopCrossfade` 若移植必须重分配新 ID（如 `34`/`35`）。 |
| 9 | `src/model/Project.cpp` | `792ea0e`, `d8ec073`, `aedf613` | 是 (+314/-16) | **Manual Port** | 包含 `stepped_harmonics`/`stepped_timbre`（Stage 1B 安全移植）、`glide_seconds()`、`format_param`、新字段 `operator==`/`get`/`set`、`automatable_params(const Track&)`、`Project::placements_of()`。注意本地 `automatable_params(InstrumentType, bool grain)` 签名已改变，且 `lockable_params()` 为本地独有。 |
| 10 | `src/model/ProjectFile.h` | `792ea0e` (0.9.8) | 是 (+31/-4) | **Conflict Hotspot** | 上游导出 `fold_kit_envelope(Track&)`；本地已定义 `kProjectFormatLegacy..Grain (1..5)` 与 `SessionFileLayout` 重载。 |
| 11 | `src/model/ProjectFile.cpp` | `792ea0e`, `d8ec073`, `aedf613` | 是 (+774/-19) | **Conflict Hotspot** | **致命碰撞**：上游 `TRAK` v15 (`kit.attack`) / v16 (`slice_cuts`) 与本地 `TRAK` v15 (`PerfArpSettings`) / v16 (`Grain`) **直接二进制冲突**（详见第 4 节）。必须使用独立扩展 Chunk 承载上游字段，绝不可直接合入 `TRAK` v15..21。 |
| 12 | `src/model/Vary.h` | `db25b3c` (0.10.0) | 否（新增） | **Safe Cherry-Pick**（Stage 2/3） | 纯模型层音符变换接口（Random / Ramp / Humanize），仅依赖 `Project.h` 与 `Scale.h`。需注意其 `VaryParams::scale` 与本地 `ScaleContext` / `scale_lock` 的衔接。 |
| 13 | `src/model/Vary.cpp` | `db25b3c` (0.10.0) | 否（新增） | **Manual Port**（Stage 2/3） | 192 行纯函数实现。需检查 `Vary.cpp` 中对 `Scale.h` 函数的调用及对 TwillMove `Note::enabled`（静音 step）的处理，避免误改静音触发点。 |

### 3.3 平台与输入层（`src/platform/`，4 文件）

| # | 文件 | 上游 Commit(s) | 本地重叠 | 分类 | 行级 Diff 证据与受保护契约耦合分析 |
|---|---|---|---|---|---|
| 14 | `src/platform/Platform.h` | `db25b3c`, `97f8b04` | 是 (+52/-4) | **Conflict Hotspot** | (1) `v0.11.0` 新增 `InputState::stick[4]`（Y 轴向上为正），与本地已完备的 `InputState::stick_axes`（`std::array<float, 4>`、含 `stick_axis_mask` / `stick_source` / 向下为正 / TrimUI raw axis 支持）**重复且极性相反**，应**跳过**上游 `stick[4]`，继续以本地 `stick_axes` 为单一事实来源；(2) `v0.10.0` `AudioOutput` 音频输出枚举与热插拔接口与本地无冲突，可手动移植（Stage 2）。 |
| 15 | `src/platform/null/NullPlatform.h` | `f38eb12`, `db25b3c`, `97f8b04` | 是 (+4/-0) | **Manual Port** | 随对应功能（PR #6 `read_step_us`、`v0.10.0` `outputs`）按需移植；跳过 `sticks_[4]`（本地已有 `stick_axes`）。 |
| 16 | `src/platform/sdl2/Sdl2Platform.h` | `db25b3c`, `97f8b04` | 是 (+41/-18) | **Conflict Hotspot** | `v0.11.0` `read_sticks(float*)` 与本地 `read_sticks(InputState&, bool)` 冲突（本地支持 NextUI TrimUI raw axes、fallback controller、热插拔防抖，远优于上游），必须保留本地实现；`v0.10.0` `list_outputs` 成员可于 Stage 2 移植。 |
| 17 | `src/platform/sdl2/Sdl2Platform.cpp` | `7a22c71`, `db25b3c`, `97f8b04` | 是 (+496/-251) | **Conflict Hotspot** | (a) `v0.9.7` `write_file` 在 `TWILL_HANDHELD && __linux__` 下增加 `fsync`（文件+目录）——本地 `write_checkpoint` 经 `AppStorage::replace(..., checkpoint=true)` 已具备同等 `fsync`，仅普通 `write_file`（设置、渲染等）传 `checkpoint=false`，可在 Stage 1B 一行启用手持 `fsync`；(b) `v0.10.0` PipeWire/ALSA 输出切换（`popen("pactl...")` + `AUDIODEV`）在 Stage 2 手动移植时需验证与 Brick Pro NextUI/KNULLI 及 `AlsaCapture` 的兼容性；(c) `v0.11.0` `read_sticks` **必须跳过**。 |

### 3.4 应用与视图层（`src/app/`，18 文件）

| # | 文件 | 上游 Commit(s) | 本地重叠 | 分类 | 行级 Diff 证据与受保护契约耦合分析 |
|---|---|---|---|---|---|
| 18 | `src/app/App.h` | `f38eb12`, `792ea0e`, `d8ec073`, `db25b3c` | 是 (+648/-32) | **Conflict Hotspot** | 本地重构极深（Session、Fill、Bounce、Tape、Portable、PerfMacro、Startup Hub）。仅按功能手动合入所需成员声明。 |
| 19 | `src/app/App.cpp` | 全 7 个非合并 commit | 是 (+2157/-425) | **Conflict Hotspot** | 最高重叠文件。逐项拆分：(1) `v0.9.7` `autosave()` 在 `engine_->playing()` 时延迟落盘——**1 行精准补丁，Stage 1B 强推荐**（解决 Brick Pro 播放期 SD 电流底噪）；(2) `f38eb12` 分帧渲染进度条——本地 `render_song_to_wav`/`render_stems` 已有 `StemSet`/原子发布/静音校验/routing 校验，必须 Stage 2 仔细手工重写，绝不可覆盖本地安全发布路径；(3) `v0.9.8` `unlink_clip`、`v0.9.9` `sound_preset`/`browse.` 记忆、`v0.10.0` `check_outputs()`——Stage 2 手动移植；(4) `v0.11.0` `input_.update_sticks()`——**跳过/待 UX 评审**（本地 `navigation_buttons()` 已将左摇杆用作 D-pad 导航，且 Play/Macro 模式占用双摇杆）。 |
| 20 | `src/app/InputTracker.h` | `97f8b04` (0.11.0) | 是 (+9/-0) | **Skip or Defer** | `v0.11.0` 摇杆步进状态机（`update_sticks`/`stick_step`/`stick_held`）。与 TwillMove 的左摇杆导航 + 4-Macro 双摇杆（`AppPerformanceAxes.cpp`）存在产品冲突，需先完成 UX 决策。 |
| 21 | `src/app/InputTracker.cpp` | `97f8b04` (0.11.0) | 是 (+4/-0) | **Skip or Defer** | 同上，暂不合入。 |
| 22 | `src/app/ArrangementView.h` | `7a22c71`, `792ea0e` | 是 (+11/-2) | **Manual Port** | 上游增加多 Clip 选择（`sel_`、`board_`）与 `L1+Y` Unlink。本地已重构剪贴板桥接（`AppClipClipboard.cpp`：Session ↔ Arrangement 共享剪贴板），需手动协调。 |
| 23 | `src/app/ArrangementView.cpp` | `7a22c71`, `792ea0e`, `db25b3c` | 是 (+317/-47) | **Conflict Hotspot** | (a) `v0.9.7` 光标角左右内缩 `3 * u(1)` 防串入邻近 Clip——**Stage 1B 安全移植**；(b) `v0.9.7` 多 Clip 框选/复制/粘贴——与本地 `copy_arrangement_clip()` / `paste_arrangement_clip()`（`AppClipClipboard.cpp`）和 Material 3 视觉深度冲突，需 Stage 2/3 手动重设计；(c) `v0.9.8` `L1+Y` Unlink——Stage 2 手动移植。 |
| 24 | `src/app/InstrumentView.h` | `792ea0e`, `d8ec073` | 是 (+25/-7) | **Conflict Hotspot** | 上游增加全屏 Wave/Slice/Sample/Kit 编辑器成员与 `last_browse_dir()`。本地已引入 Mod Matrix（`MatrixView`）、4-Macro 行、Grain/Warp 参数与 M3 主题。 |
| 25 | `src/app/InstrumentView.cpp` | `7a22c71`, `792ea0e`, `d8ec073`, `aedf613` | 是 (+1012/-454) | **Conflict Hotspot** | 本地对 Sound 页进行了全面重组（顶部为 M1..M4 Macros，其次为分节的 Osc/Sampler/Grain/Filter/Env/Track/Mod Matrix，底部保留旧 Modulator）。上游 `v0.9.7` 将 `Voices` 移至顶部并改名 `Polyphony` 会与顶部 M1..M4 布局及 `tests/tests.cpp:4035` 断言冲突；`v0.9.8/0.9.9` 全屏编辑器入口需手动适配 M3 主题与 Grain/Kit FX（`filter`/`drive`/`start`）。 |
| 26 | `src/app/PianoRollView.h` | `db25b3c`, `97f8b04` | 是 (+46/-2) | **Conflict Hotspot** | `v0.10.0` Randomize 面板状态 + `v0.11.0` 摇杆 nudge 状态。本地已增加 `DrumQuick` 快捷鼓垫/力度编辑、Steps 模式、静音 step、Scale lock。 |
| 27 | `src/app/PianoRollView.cpp` | `792ea0e`, `aedf613`, `db25b3c`, `97f8b04` | 是 (+663/-119) | **Conflict Hotspot** | 逐项拆分：(1) `v0.11.0` `note_under_cursor()` 最近网格线归属修复——**Stage 1B 安全移植**（保留本地 `kit_track` 与 `step_focus_` 快速路径）；(2) `v0.9.8` `LINKED xN` 标尺徽章与 Unlink——Stage 2 可移植（需注意 Session Standalone Clip 与 Fill Clip 不应显示 LINKED）；(3) `v0.10.0` Transform 面板及 `targets(bool selection_first)`（改变了 `copy()` / `open_settings()` 在选区存在时的优先语义）——需与本地 `X` 菜单 L1/R1 语义标签页（`v1.0.2`）、Scale Lock 及现有选区交互融合；(4) `v0.11.0` 摇杆力度/微调——**直接冲突**（本地左摇杆在 PianoRoll 中作为 D-pad 移动光标！需 UX 决策）。 |
| 28 | `src/app/WaveEdit.h` | `792ea0e` (0.9.8) | 否（新增） | **Skip or Defer**（Stage 2/3） | 波形编辑公共工具（过零点吸附、时间格式化），纯辅助头。 |
| 29 | `src/app/WaveEditor.cpp` | `792ea0e` (0.9.8) | 否（新增） | **Skip or Defer**（Stage 2/3） | `InstrumentView` 全屏波形底座。依赖上游 `Theme` 颜色槽，引入时需适配 TwillMove Material 3 `Theme.h` 及 `L1/R1` 菜单约束。 |
| 30 | `src/app/SampleEditor.cpp` | `792ea0e` (0.9.8) | 否（新增） | **Skip or Defer**（Stage 2/3） | 637 行全屏采样编辑器（Start/End/Loop/Find loop/Normalize/Crop/Fade，另存至 `samples/Edited/`）。**注意安全存储耦合**：上游直接调 `p_.write_file()`，移植时必须改用 TwillMove 的 `publish_rendered_sample()` / `AppStorage` 边界并支持便携包路径。 |
| 31 | `src/app/SliceEditor.cpp` | `792ea0e` (0.9.8) | 否（新增） | **Skip or Defer**（Stage 2/3） | 423 行全屏切片编辑器，强依赖 `slice_cuts`（涉及第 4 节 Schema 冲突解决）与 `WaveEditor`。 |
| 32 | `src/app/KitEditor.cpp` | `d8ec073` (0.9.9) | 否（新增） | **Skip or Defer**（Stage 2/3） | 407 行全屏 16-Pad 鼓组编辑器。与 TwillMove 已扩展的 `KitSlot`（`filter`/`drive`/`start` + `KTFX`）和 Material 3 视觉存在功能缺口，若引入需补齐本地每槽 FX 字段并决定与 `kit.attack` 的关系。 |
| 33 | `src/app/SoundHelp.h` | `792ea0e` (0.9.8) | 否（新增） | **Skip or Defer**（Stage 2/3） | Sound 页底部帮助文案接口，需补充本地 Grain / Warp / Mod Matrix / 4-Macro / Native Synths / Kit FX 文案。 |
| 34 | `src/app/SoundHelp.cpp` | `792ea0e`, `d8ec073`, `aedf613` | 否（新增） | **Skip or Defer**（Stage 2/3） | 同上，纯文案层。 |
| 35 | `src/tools/screens.cpp` | `d8ec073` (0.9.9) | 是 (+69/-2) | **Skip or Defer** | 上游截图工具脚本（`kit.png` 改为打开 `KitEditor`）。本地已有自己的 TwillMove v1.0.0 截图流程。 |

### 3.5 构建、测试、文档与打包（8 文件）

| # | 文件 | 上游 Commit(s) | 本地重叠 | 分类 | 行级 Diff 证据与受保护契约耦合分析 |
|---|---|---|---|---|---|
| 36 | `CMakeLists.txt` | `7a22c71`, `792ea0e`, `d8ec073`, `aedf613`, `db25b3c`, `97f8b04` | 是 (+97/-2) | **Manual Port** | 仅版本号与新增 `.cpp` 文件列表。本项目保持 `TwillMove` 独立版本号，仅在引入对应新 `.cpp` 时按需追加。 |
| 37 | `tests/tests.cpp` | 全 7 个非合并 commit | 是 (+3240/-86) | **Manual Port** | 上游新增 1698 行测试，按 Stage 1B / Stage 2 实际移植的特性逐项挑选对应单元测试合入（严禁盲目覆盖本地测试）。 |
| 38 | `Docs/DESIGN.md` | 全 7 个非合并 commit | 否 | **Skip or Defer** | 上游设计文档，作参考即可，避免覆盖或混淆 TwillMove 设计说明。 |
| 39 | `Docs/cheatsheet/cheatsheet.html` | `7a22c71`, `792ea0e`, `d8ec073`, `db25b3c`, `97f8b04` | 是 (+6/-6) | **Skip or Defer** | 本地已品牌化为 Twill Move 且按键映射不同（含 Session/Fill/Macro/4-Macro sticks）。 |
| 40 | `pak.json` | `7a22c71`, `792ea0e`, `d8ec073`, `aedf613`, `db25b3c`, `97f8b04` | 是 (+8/-13) | **Skip or Defer** | 上游 NextUI Pak 清单（名/版本/描述），TwillMove 独立维护数据根隔离与版本。 |
| 41 | `packaging/portmaster/twill/port.json` | `d8ec073` (0.9.9) | 是 | **Skip or Defer** | `min_glibc` 从 `2.27` 升至 `2.29`；可参考检查本地 PortMaster 工具链 glibc 依赖，但文件本身属于 TwillMove 打包配置。 |
| 42 | `packaging/trimui/icon.png` | `792ea0e` (0.9.8) | 否 | **Skip or Defer** | 上游品牌图标（200x200 居中对齐），TwillMove 有独立图标。 |
| 43 | `tools/make-logo.py` | `792ea0e` (0.9.8) | 是 (+33/-26) | **Skip or Defer** | 仅 `write_app_icon` 尺寸微调（200x200 in 300x300），可作参考但无需合并。 |

---

## 4. 数据结构与旧工程文件向后兼容性风险分析

这是本次审计中**最关键的架构级风险**。如果不先设计隔离的序列化方案，直接合并上游 `v0.9.8..v0.9.10` 的任意文件格式代码都将导致**旧 TwillMove 工程损坏或反序列化失败**。

### 4.1 枚举与二进制格式碰撞全景表

| 维度 | TwillMove（本地 `fa07313`） | 上游 `v0.9.8..v0.11.0` | 碰撞等级与后果 |
|---|---|---|---|
| **文件头 `format`** | `1` Legacy, `2` Routing, `3` Fill, `4` Actions, `5` Grain（强制拒读旧版） | 始终为 `1` (`kFormatVersion = 1`) | **中**：上游永远不会识别 Format 2..5（符合预期）；但 Format 1 下的 Chunk 版本已碰撞。 |
| **`ParamId` 枚举** | `31 = kParamGrainPosition`<br>`32 = kParamGrainSize`<br>`33 = kParamGrainDensity`<br>（`11` 空闲） | `11 = kParamGlideTime`<br>**`31 = kParamTranspose`**<br>**`32 = kParamLoopCrossfade`** | **致命碰撞（31 / 32）**：序列化于 `CLIP` lanes、`Note::locks`、`Modulator::dest`、`MMTX` routes（`valid_matrix` 允许 `31..33`）。若直接使用上游 ID，现有 Grain 工程的自动化与 P-Lock 会静默串扰到 Transpose/Crossfade！ |
| **`TRAK` Chunk 版本** | `v14` = 共同基线（`swing`）<br>**`v15`** = `PerfArpSettings`（5 字节）<br>**`v16`** = Grain 3 floats（12 字节，仅 Format 5） | `v14` = 共同基线<br>**`v15`** = `kit[0..15].attack`（64 字节）<br>**`v16`** = `slice_cuts`（u16 + N*f32）<br>`v17` = `transpose`（i8）<br>`v18` = `loop_xfade`（f32）<br>`v19` = `macro.glide`（f32）<br>`v20` = `sound_preset`（str）<br>`v21` = `glide==0` 为 Off 语义迁移 | **致命碰撞（v15 / v16）**：<br>1. 当前 TwillMove 打开上游 `v0.9.8+` `.twil`/`.twillsound`/`.twillkit` 文件（Format 1，`TRAK` v19..21）时，会进入 `version >= 15` 分支，把 `kit[0].attack` 的前 5 字节当作 `PerfArpSettings` 校验，直接报错 `"invalid or truncated track arpeggiator settings"`！<br>2. 若在 `TRAK` 中直接合并上游 v15..21，会彻底破坏所有现存 TwillMove PerfArp（v15）与 Grain（v16）工程！ |
| **`PROJ` Chunk 版本** | `v10` 基线，`v11` `scale_lock`，`v12` `performance_axes` | 仍停留在 `v10` | **潜在未来碰撞**：当前安全，但一旦上游升级 `PROJ` v11+ 就会碰撞。 |
| **`CLIP` Chunk 版本** | `v2` 基线，`v3` 静音 step 位图 | 仍停留在 `v2` | **潜在未来碰撞**：当前安全。 |
| **`SamplerMode` / `FilterType`** | `SamplerMode::Grain = 4`<br>`FilterType::LowPass24 = 5` | `SamplerMode 0..3`<br>`FilterType 0..4` | **潜在未来碰撞**：当前安全。 |
| **本地已有扩展 Chunk** | `GRNE`, `MMTX`, `KTFX`, `SMFX`, `SCLP`, `SESS`, `SONG`, `FILL`, `ROUT`, `IFX2`, `ACTN` | 仅 `PROJ`, `TRAK`, `CLIP`, `PLUG` | **天然隔离优势**：TwillMove 已经确立了用独立 Chunk 扩展新字段的成熟范式。 |

### 4.2 安全扩展方案建议（适用于 Stage 2 引入 `glide` / `loop_xfade` / `transpose` / `slice_cuts` / `kit.attack` / `sound_preset`）
1. **冻结 `TRAK` v14/v15/v16 字节布局永不改动**：保障所有历史 TwillMove v1.0.x 工程与便携包（`PortableProject` SHA-256 校验）100% 原样可读。
2. **新增独立可选 Chunk（如 `TRK2` 或按域拆分 `GLID`/`SLCE`/`KTFX` v2/`SMFX` v2）**：仅当轨道使用非默认值时写出，既不破坏旧 TwillMove 工程字节一致性（legacy byte-stability），又彻底消除 `TRAK` 版本号竞争。
3. **重分配无冲突 `ParamId`**：
   - `kParamGlideTime = 11`（与上游一致，无冲突）
   - `kParamTranspose = 34`（避开 `31..33` Grain 参数）
   - `kParamLoopCrossfade = 35`（避开 `31..33` Grain 参数）
   - 若未来需要导入上游 `v0.9.8+` `.twil` 工程，可在 `load_project()` 中为 `format == 1 && version >= 17` 增加只读上游兼容解析器（并做 `ParamId 31->34, 32->35` 映射），**前提是绝不误判本地 `TRAK` v15 (`PerfArp`)**（因为上游最小发布版本是 `v0.9.8` = `TRAK` v19，`version >= 17` 在本地从未产出过！）。
4. **注意 `fold_kit_envelope()` 与现有 TwillMove 鼓组工程的兼容**：上游 `v0.9.8` 隐藏了 Kit 轨道的公共 ADSR，并强制对旧文件执行 `fold_kit_envelope()` 将轨道 Attack/Decay 折叠进每个 Pad（同时丢弃 Sustain/Release）。TwillMove 如未来移植 `kit.attack`，需评估是否会改变已有 TwillMove 鼓组曲目的听感。

---

## 5. 实时音频线程与内存布局变更分析（上游 `src/engine/*` 全量逐行审查）

逐一审查上游 `v0.9.6..v0.11.0` 对 `src/engine/` 的全部 6 个文件变更：

| 文件 | 变更点 | 锁 / 阻塞 | RT 堆分配 | 采样率 / 单位假设 | 跨线程原子量 / 并发 | 结论与移植注意点 |
|---|---|---|---|---|---|---|
| `PlaitsVoice.cpp` | `stepped_harmonics` / `stepped_timbre` | 无 | 无 | 无（纯归一化浮点查表） | 无 | **100% RT 安全**。对本地引擎 24/25 无副作用。 |
| `Engine.cpp` (`v0.9.9`) | `voice_zones_` 上报 Kit 正在发声的 pad（`0..15`） | 无 | 无 | 无 | `voice_zones_[i].store(z, memory_order_relaxed)` | **100% RT 安全**。与 `sounding_zones()` 读侧语义完全匹配。 |
| `Engine.cpp` (`v0.9.10`) | `start_sampler` 起始点 lane 评估 + Modulator `kParamSampleStart` 循环回卷 + `render_voice` Modulator `kParamFineTune` | 无 | 无（栈固定数组 `LaneValue at_start[kMaxLanesPerClip]`） | `v.begin`/`v.end`/`v.loop_a`/`v.loop_b` 全为 48 kHz 帧索引；`len = v.loop_b - v.loop_a >= 1`（安全，不会除零） | 仅在音频线程串行/声部独占访问 | **RT 安全，但移植需注意 2 点**：(1) 本地已在 `start_voice` 计算 `onset` lanes，只需补全 `!source` 时的 `lane_values_[v.track]` 回退；(2) 本地 `render_voice` 中 `Grain` 单独读取 `sm.fine - v.grain_fine_at_onset`，因为 `else if (mod.dest == kParamFineTune)` 走 `pitch_offset` 分支而不修改 `set.sampler.fine`，故不会在 Grain 模式双重叠加音高。 |
| `Engine.cpp` (`v0.9.8`) | `loop_xfade`（Forward 循环淡入淡出）、`transpose`、`kit_attack`、`glide_seconds`、`slice_points` | 无 | 无 | **注意**：`xfade_ms * kSampleRate / 1000`、`std::exp(-3.0f * kSubBlock / (glide_seconds(...) * kSampleRate))` 均基于 `kSampleRate = 48000`、`kSubBlock = 12`。 | 移除了 `job_glide_` 原子量（改为每声部在 `render_voice` 内部按需计算 `std::exp`） | **RT 安全，轻微 CPU 关注**：每声部仅在 `grid_start && v.glide_note != v.pitch_target` 时调用一次 `std::exp`（每 12 样本一次，仅滑音中），Brick Pro 开销极小。另注意 `v.xfade` 必须受 `min({..., v.loop_b - v.loop_a, v.loop_a})` 约束以防读取负帧索引。 |
| `Snapshot.cpp` (`v0.9.8`) | `SnapSampler::set()`、UI 线程 `slice_points_for()` | 无 | **⚠️ 警惕**：上游 `SnapSampler::set()` 在 RT 线程栈上构造完整 `SamplerSettings`（含 `std::string sample`, `std::string preset`, `KitSlot[16]` 含 16 个 `std::string`, `std::vector<float> slice_cuts`）！ | 48 kHz 帧映射 | UI 线程构建快照后经 SPSC 移交 | **严禁照搬上游 `SnapSampler::set()`！** 必须保留 TwillMove 本地零字符串、零分配的 `SnapSamplerParams::set()`（`Snapshot.cpp:11-34`）。`slice_points_for()` 仅在 UI 线程 `build_snapshot()` 中调用，安全。 |
| `LoopFinder.cpp` (`v0.9.8`) | `period_at()`、`find_loops()` | 无 | 有 `std::vector` 分配 | 硬编码 `kRate = 48000` | 仅 UI 线程离线按钮触发 | **仅限 UI 线程调用**，绝不可进入音频回调。耗时为 O(60×40×W)，在 Brick Pro 上可能需要几百毫秒（需配合 UI 提示）。 |

---

## 6. 受控分阶段合并路线图、Stage 1B 安全移植清单与人工决策项

### 6.1 分阶段受控合并顺序
1. **Stage 1B（零 Schema 冲突、零 UX 冲突、纯修复/高收益底层移植）**：只动局部精准代码，全部可直接用现有测试 + 新增单测验证。
2. **Stage 2（需设计隔离 Schema / 适配本地安全架构的后端与中型功能）**：
   - 2a：离线渲染确认卡片 + 分帧进度条（手动改造 `App.cpp`，严格保留 `StemSet` / `publish_arrangement_wav` / `arrangement_export_ready` / 静音校验）。
   - 2b：隔离 Chunk Schema（`TRK2` 或 `SMFX v2`）+ 无冲突 `ParamId (11/34/35)` 承载 `Glide time`、`Loop crossfade`、`Transpose`、`slice_cuts`、`sound_preset`，再合入 `v0.9.10` Legato 滑音机制。
   - 2c：Handheld 音频输出设备选择与 USB DAC 热插拔（`v0.10.0` `Sdl2Platform` + `App`，需实机测试 Brick Pro NextUI 与 KNULLI）。
   - 2d：Clip `Unlink` + `LINKED xN`（适配 Session/Fill 场景边界）+ 文件浏览器记住上次目录。
3. **Stage 3（产品/UX 强相关交互功能，须先获得人类拍板）**：全屏 Sample/Slice/Kit 编辑器（需 M3 视觉统一与便携存储路径集成）、PianoRoll Transform 面板（融合 M3 `X` 菜单）、Arrangement 多 Clip 框选（融合 `AppClipClipboard`）、以及摇杆在 PianoRoll 的交互归属。

### 6.2 Stage 1B 提议移植清单（已逐项核对实际 Diff，零语义冲突）

以下 **6 项上游修复 + 1 项本地回归修复** 均不修改任何文件格式/Schema、不触碰受保护四大契约，建议在 Coordinator 解除 Stage 1B 冻结后按序落地并配齐单元测试：

1. **[Upstream `v0.9.7` `7a22c71`] 播放期延迟 Autosave + 手持 Linux 落盘同步**
   - **目标文件**：`src/app/App.cpp`（`App::autosave()` 第 2989 行增加 `engine_->playing()` 判断）、`src/platform/sdl2/Sdl2Platform.cpp`（`write_file()` 在 `TWILL_HANDHELD && __linux__` 下将 `checkpoint` 设为 `true` 复用 `AppStorage::replace` 现成的 `fsync` 文件+目录逻辑）。
   - **价值**：直接消除 TrimUI Brick Pro 播放音乐时 SD 卡访问导致的耳机底噪/静电声。
   - **冲突检查**：`autosave(true)`（退出前强制保存）不受影响；现有 `tests/tests.cpp` `test_ui_autosave_and_reload` 在停止态运行，无冲突。
2. **[Upstream `v0.9.8` `792ea0e`] Plaits 离散参数居中量化（`stepped_harmonics` / `stepped_timbre`）**
   - **目标文件**：`src/model/Project.h`、`src/model/Project.cpp`、`src/engine/PlaitsVoice.cpp`。
   - **价值**：修复 Plaits 引擎 #7（Chiptune Arp）与 #14（Chords）在步进边界的滞回漂移，确保 Sound 页/P-Lock/Automation 显示的和弦与琶音型与实际发声 100% 一致。
   - **冲突检查**：本地原生引擎 #24 (`Hyper saw`) / #25 (`4-op FM`) 提前返回，零影响。
3. **[Upstream `v0.9.10` `aedf613`] Sampler Live 音符 Lane 回退 + 传统 Modulator 驱动 `Start`/`Fine tune`**
   - **目标文件**：`src/engine/Engine.cpp`（`start_voice()` 在 `!source` 时回退到 `lane_values_[v.track]`；`start_sampler()` 应用 `t.mods[m]` 对 `kParamSampleStart` 的触发偏移及安全循环回卷；`render_voice()` 将 `t.mods[m]` 对 `kParamFineTune` 路由至 `pitch_offset += amount`）。
   - **价值**：修复旧工程与传统 Modulator 无法调制 Sampler `Start`/`Fine tune` 及 Live 试奏忽略自动化轨的问题。
   - **冲突检查**：已核验与 `Grain` 模式（`v.grain_fine_at_onset`）、`Mod Matrix`（`t.matrix_mask`）均无双重叠加或语义冲突。
4. **[Upstream `v0.9.9` `d8ec073`] `Engine::sounding_zones()` 扩展上报 Drum Kit 活跃 Pad**
   - **目标文件**：`src/engine/Engine.h`、`src/engine/Engine.cpp`（`render_block()` 末尾 `voice_zones_` 原子写入）。
   - **价值**：实时无锁向 UI 暴露正在发声的鼓垫索引（`0..15`），为后续鼓垫高亮与 KitEditor 铺路。
   - **冲突检查**：纯 `memory_order_relaxed` 原子写，零额外内存与锁开销。
5. **[Upstream `v0.11.0` `97f8b04`] PianoRoll `note_under_cursor()` 最近网格线归属修复**
   - **目标文件**：`src/app/PianoRollView.cpp`（保留第 211–214 行本地 `kit_track` 与 `step_focus_` 快速路径，将第 217–222 行改为优先匹配最近网格线音符）。
   - **价值**：修复微调提前的音符抢占前一格光标、导致 A/B/Y/X 误操作的问题。
   - **冲突检查**：完全不涉及摇杆，且完整保留本地鼓组快速步进与 `step_focus_` 行为。
6. **[Upstream `v0.9.7` `7a22c71`] Arrangement 光标角水平内缩防溢出**
   - **目标文件**：`src/app/ArrangementView.cpp`（绘制光标框时当 `cursor_bar_ >= 0` 左右内缩 `3 * app_.u(1)`）。
   - **价值**：视觉精修，防止光标四角伸入相邻 Clip。
7. **[本地回归修复] 统一 `App::warp_track_sample_to_bpm()` 短拍号下界**
   - **目标文件**：`src/app/App.cpp:2440`（`std::max(1.0, ...)` → `std::max(0.25, ...)`，与 `src/engine/Engine.cpp:989` 对齐）。
   - **价值**：修复 `1/8`、`1/16`、`3/16` 等非 4/4 短拍号下离线 OLA Warp 与实时 Auto-Repitch 速度不一致的问题。

> **明确排除出 Stage 1B 的项（经 Diff 核验存在依赖或冲突）**：
> - ❌ **`v0.9.7` Voices 更名并移至顶部为 Polyphony**：TwillMove 已经保留了切换引擎时的 `t.voices`（`App.cpp:2319`）；盲目改名与上移会破坏 `tests/tests.cpp:4035` 断言（`"raise Voices"`）并与 Sound 页顶部 4-Macro 布局冲突。
> - ❌ **`v0.9.10` Legato 滑音行为修改**：强依赖 `v0.9.8` 的 `kParamGlideTime`（`0 = Off`）与 `TRAK` v21 迁移；在没有 `Glide time = Off` 之前移植，会强制让现有所有 Legato 轨道以固定 60ms 滑音，破坏旧曲目！

### 6.3 需要人类拍板的产品 / UX 冲突决策项

| 决策编号 | 上游特性 | 与 TwillMove 现状的冲突点 | 备选方案 |
|---|---|---|---|
| **D1** | **`v0.11.0` PianoRoll 双摇杆力度与微调时间** | TwillMove 当前：(a) 全局在非 Play/Macro 视图将**左摇杆映射为 D-pad 方向导航**（`App.cpp:2683`）；(b) 在 Play 模式双摇杆映射为 **4-Macro / Expr+2M**（`AppPerformanceAxes.cpp`）；(c) PianoRoll 已有 `DrumQuick` 快捷力度编辑。 | A. 跳过上游摇杆（保持左摇杆导航）；<br>B. 仅在 PianoRoll 将**右摇杆**用于力度/微调（左摇杆仍作导航）；<br>C. 增加设置项切换摇杆在 PianoRoll 的用途。 |
| **D2** | **`v0.9.8` SampleEditor / SliceEditor 与 `v0.9.9` KitEditor** | (a) 上游编辑器采用旧版浅/深双色风格，需重写为 Material 3 Indigo Dark；(b) `SampleEditor` 写文件需接入 TwillMove 便携存储安全边界；(c) `KitEditor` 缺少 TwillMove 的每槽 `Filter`/`Drive`/`Start`（`KTFX`）且隐藏轨道 ADSR（`fold_kit_envelope`）。 | A. 分阶段引入并全部适配 M3 + 本地 `KTFX` + `AppStorage`；<br>B. 仅引入 `SampleEditor`（LoopFinder + Crop/Fade）与 `SliceEditor`，暂缓 `KitEditor`（保留现有 Sound 页直调）。 |
| **D3** | **`v0.10.0` PianoRoll Transform（Randomize / Ramp / Humanize）** | 需接入 TwillMove `v1.0.2` 的 `L1/R1` 语义标签页 X-菜单，且需明确对 TwillMove 静音 Step（`Note::enabled == false`）及 `scale_lock` 的作用规则。 | A. Stage 2/3 引入并集成到 Note X-菜单标签页，跳过静音 Step、复用项目 `ScaleContext`；<br>B. 暂缓。 |
| **D4** | **`v0.9.7` Arrangement 多 Clip 框选/复制/粘贴** | 与 TwillMove 独有的 `AppClipClipboard`（Session ↔ Arrangement 跨视图剪贴板桥接）存在单 Clip vs 多 Clip 语义差异。 | A. 扩展 `AppClipClipboard` 支持多 Clip，单 Clip 仍保持跨 Session 粘贴兼容；<br>B. 仅移植 `L1+Y` Unlink，暂缓多选框。 |
| **D5** | **Session / Fill 补齐 Swing & Track Timing（本地回归）** | 当前 Arrangement 支持 Swing/Timing 而 Session/Fill 忽略，导致 Session 试听与 Bounce 导出节拍不一致；但修改 Session 调度需同步更新 `SessionTake` 录制对齐规范与 `tests/session.cpp`。 | A. 立项为独立 M-Task 补齐 Session/Fill Swing 支持；<br>B. 在 UI 明确提示 Session/Fill 使用直拍（并让 Bounce 对齐 Session 试听）。 |
