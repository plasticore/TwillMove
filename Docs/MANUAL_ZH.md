# Twill Move v1.0.0 操作手册（简体中文）

[English Manual](MANUAL_EN.md) · [中文 README](../README_ZH.md)

**Twill Move** 是面向 **TrimUI Brick Pro（TG4040 / NextUI）** 掌机的独立音乐制作与现场演奏工作站，在 **Arrangement**、**Session**、**Piano Roll / SEQ**、**Sound** 与 **Mixer** 五大视图间共享同一套 Clip 模型，并内置 26 个合成引擎、5 种采样器模式（含 `Grain` 颗粒采样与离线 WSOLA `Warp copy`）、8 种立体声插入效果器、双霍尔摇杆控制、8 键声部引导和弦（ARP）以及 **PERF MACRO** Punch-in 演奏效果与时间线录制（`REC FX`）。

> 提示：本手册保留掌机屏幕上显示的英文 UI 标签（以 `代码格式` 标出），方便你边看手册边对照 Brick Pro 屏幕操作。

---

## 目录

1. [快速上手（前 5 分钟体验）](#1-快速上手前-5-分钟体验)
2. [安装、硬件与存储目录结构](#2-安装硬件与存储目录结构)
3. [全局按键与菜单导航](#3-全局按键与菜单导航)
4. [视图一：Arrangement（编曲时间线）](#4-视图一arrangement编曲时间线)
5. [视图二：Session（Clip 网格与场景）](#5-视图二sessionclip-网格与场景)
6. [视图三：Piano Roll / SEQ（钢琴卷帘与步进编辑）](#6-视图三piano-roll--seq钢琴卷帘与步进编辑)
7. [视图四：Sound（合成器、采样器、4-Macro 与 Mod Matrix）](#7-视图四sound合成器采样器4-macro-与-mod-matrix)
8. [视图五：Mixer（混音台、一键侧链与效果器）](#8-视图五mixer混音台一键侧链与效果器)
9. [Play 演奏模式、双霍尔摇杆、Keep Last 与 8 键声部引导和弦（ARP）](#9-play-演奏模式双霍尔摇杆keep-last-与-8-键声部引导和弦arp)
10. [PERF MACRO：6 个 Punch-in 演奏效果与时间线录制（REC FX）](#10-perf-macro6-个-punch-in-演奏效果与时间线录制rec-fx)
11. [MIDI、音频设置、工程格式兼容与常见问题排查](#11-midi音频设置工程格式兼容与常见问题排查)

---

## 1. 快速上手（前 5 分钟体验）

1. **启动与试听内置工程**：进入 NextUI 启动 `Twill Move.pak`。在主菜单（`Main menu > Song`）中可直接加载并试听内置的 **Demo** 与 **Starter** 工程模板，感受多轨编排与混音效果。
2. **体验 5 套内置音色合集**：前往 **Sound** 视图，按 `X` 选择更换音色，即可浏览 5 套内置音色合集：
   - `Late Train`
   - `Basement`
   - `After Rain`
   - `Night Drive`
   - `Tape Dust`
3. **用 8 键立即弹奏**：在任意视图按 `L1 + Y` 进入 **Play** 演奏模式，使用掌机右侧与十字键组成的 8 个音高按键试弹（1–4：`Down / B / Left / Right`；5–8：`Y / A / Up / X`）。按下 `Start` 播放工程，轻按 `L2` 切换轻/重力度。
4. **体验现场 Punch-in 效果**：在 Session、Play 或 Arrangement 中按 **`R2 + Y`** 呼出 **`PERF MACRO`** 浮层，按住 `X / Y / A / B` 即时触发滤波、Stutter 与磁带刹停等现场效果。
5. **保存工程**：任何编辑在 **3 秒后**会自动写入 `autosave.twill`。如需手动保存或退出，打开 `Main menu > Song > Save`，或使用快捷键 `Select + Start`（或 `Menu + Start`）保存并退出。

---

## 2. 安装、硬件与存储目录结构

### 安装路径与硬件适配

- **目标设备**：TrimUI Brick Pro（TG4040），运行 NextUI `.pak` 环境。
- **应用安装路径**：`/mnt/SDCARD/Roms/TwillMoveProj (MUSIC)/Twill Move.pak/`
- **用户数据根目录**：`/mnt/SDCARD/TwillMove/`

### 存储目录结构说明

| 路径 | 用途说明 |
| --- | --- |
| `/mnt/SDCARD/TwillMove/samples/` | 存放用户导入的音频采样（WAV / AIFF / FLAC）及录音素材 |
| `/mnt/SDCARD/TwillMove/samples/Warped/` | 离线 WSOLA `Warp copy` 生成的不改音高拉伸副本目录（不覆盖原文件） |
| `/mnt/SDCARD/TwillMove/projects/` | 存放 `.twill` 工程文件及便携工程 |
| `/mnt/SDCARD/TwillMove/exports/` | 存放整曲 WAV、分轨（Stems）及并轨导出文件 |
| `/mnt/SDCARD/TwillMove/settings.txt` | 全局偏好设置（音频缓冲、监听增益、MIDI 配置等） |
| `/mnt/SDCARD/TwillMove/autosave.twill` | 自动保存文件（编辑后 **3 秒**自动写入，防止意外断电丢失） |

### 音频引擎参数

- **采样率**：48 kHz 立体声管线。
- **音频缓冲**：提供 **`Low`（512 samples）** 与 **`Safe`（1024 samples）** 两档。需要更低演奏延迟可选 `Low`；若复杂工程出现爆音或断续，请切换至 `Safe`。
- **实时监听增益**：**0–12 dB** 可调，仅提升掌机耳机/扬声器实时监听响度，**不影响**离线 WAV 与 Stems 导出电平。

---

## 3. 全局按键与菜单导航

| 按键 / 组合键 | 功能说明 |
| --- | --- |
| `L2` / `R2` | 切换五大主视图（菜单内用于切换分页标签 Tab） |
| `Select + Left / Right` | 快速切换上一个/下一个主视图或轨道 |
| `Select + B` / `Select + A` | 撤销（Undo）/ 重做（Redo） |
| `Start` | 播放 / 停止（Session 中可启动当前 Scene） |
| `L1 + Start` | 在 Play 中为 **`Keep last`** 回溯抓取乐句；其余场景按上下文执行辅助走带 |
| `R1 + Start` | 全部停止（Stop All，立即停止所有播放中的 Clip） |
| `X` | 打开当前选中对象的**上下文菜单**（在菜单/检查器中按 `X` 关闭） |
| `Select + X` / `Menu` | 打开当前页面设置（Screen settings）或主菜单 |
| `R1 + Left / Right` | 粗调当前参数数值 |
| `Select + Start` 或 `Menu + Start` | **保存并退出**应用 |
| 左摇杆 | 默认可复用为十字键（D-pad）导航，在演奏模式下亦可配置为宏/调制控制 |

### 统一上下文菜单规则

- 按 **`X`** 总是从当前选中的对象开始（例如 Clip、空单元格、音符、轨道、效果器）。
- 行数 ≤ 10 的菜单为扁平列表；行数超过 10 的大菜单会自动分为标签页（Tab），可用 **`L2` / `R2`** 切换标签，各标签独立记忆滚动与选中位置。
- `A` 打开/确认；`B` 返回上一级（不会移动工作区光标）；`X` 直接关闭检查器。
- 全局工程文件、导出、BPM/调性、MIDI、设置与关于信息均统一位于 **`Main menu`**（`Song / Music / MIDI / Settings / Help` 标签页）。

---

## 4. 视图一：Arrangement（编曲时间线）

Arrangement 视图按小节（Bar）与轨道（Track）线性编排整首乐曲，适合完成段落推进、自动化与最终导出。

- **轨道与小节浏览**：使用十字键移动光标（上下切轨、左右移动小节），支持**缩放与翻页**查看长工程。
- **新建 / 复制 / 移动 / 裁剪片段**：
  - 在空白处按 `A` 或通过 `X` 菜单新建 Clip。
  - 在已有 Clip 上按 `X` 可打开编辑、复制、独立化（Make independent）、并轨（Bounce）、裁剪或删除引用。
- **原循环重复**：按 **`A + Y + Left / Right`** 快速将当前循环片段向左/右复制延展。
- **段落标记**：按 **`L1 + X`** 管理或跳转段落标记（Markers），方便按 Intro / Verse / Chorus 组织结构。
- **剪贴板**：按 **`R1 + X`** 或 **`Select + Y / R1`** 执行片段复制与粘贴。
- **Song 与动作回放**：在 Arrangement 播放时，工程中已录制的 **`PERF MACRO` 动作时间线（`REC FX`）** 与 **Group Mute** 会自动随时间线回放。
- **整曲 WAV 导出**：通过 `Main menu > Song` 选择导出整曲 WAV 或分轨 Stems，成品保存在 `/mnt/SDCARD/TwillMove/exports/`。

---

## 5. 视图二：Session（Clip 网格与场景）

Session 视图采用轨道 × 场景（Scene）的矩阵布局，适合灵感拼贴与现场演出触发。

- **单元格与 Scene 浏览**：十字键在 Clip 网格内移动，可在任意单元格上直接按 `A` 新建（空位）或打开编辑（已有 Clip）。
- **创建 / 编辑 / 清除 Clip**：按 **`X`** 打开上下文菜单：
  - 已有 Clip：`Edit clip`、`Copy clip`、`Duplicate`、`Make independent`、`Bounce`、`Remove reference`（仅移除引用，不删除底层 Clip）。
  - 空单元格：`New clip`（使用默认长度，与排拍量化彼此独立）。
  - `STOP` 行提供明确的清除/替换操作。
- **排拍触发**：按 **`L1`** 按当前量化拍点（`Launch`：1 / 2 / 4 bars）排队触发 Clip。
- **立即触发**：按 **`R1 + R2`** 跳过量化等待，立即触发当前 Clip。
- **启动场景**：按 **`Start`** 启动当前选中的整行 Scene。
- **全部停止**：按 **`R1 + Start`** 停止所有正在播放的 Clip。
- **下一小节静音**：按 **`R1 + L1`** 预约在下一小节静音当前轨。
- **Fill Scenes**：通过 **`Session X > Edit Fill Scenes`** 编辑过渡填充场景，供 `PERF MACRO` 右键触发。
- **Song 编排**：通过 **`Session X > Song`** 将 Session 场景序列编排为完整 Song。

---

## 6. 视图三：Piano Roll / SEQ（钢琴卷帘与步进编辑）

Piano Roll 与 Step Sequencer 共享同一个 Clip 数据，方便旋律写作与鼓组步进编程。

- **音符输入与编辑**：移动光标后按 `A` 添加/选中音符，可调整时值（Length）、音高（Pitch）、八度（Octave）与微调（Micro-timing）。
- **框选操作**：按住 **`Y + D-pad`** 框选区域内的多个音符，按 **`Y + A`** 确认/应用批量选择或编辑。
- **音阶设置**：按 **`L1 + Y`** 快捷打开音阶/调性设置，开启音阶吸附后更易写出和谐旋律。
- **触发开关**：按 **`L1 + X`** 切换当前步进/音符的触发（Mute/Active）状态。
- **吸附网格**：通过 `SEQ X` 菜单切换量化吸附精度与 Clip 长度。
- **自动化与力度轨**：按 **`Select + Down / Up`** 在音符编辑与力度（Velocity）/ 自动化（Automation）/ P-Lock 参数轨之间切换。
- **Drum Kit 鼓组编辑**：
  - 按 **`Y`** 快速切换当前编辑的鼓垫击打（Hit）。
  - 支持固定鼓垫 **`Pin this pad`**，避免切换视图时丢失目标鼓音色。
  - 按 **`R1 + Y`** 执行鼓组辅助切换/快捷操作。

---

## 7. 视图四：Sound（合成器、采样器、4-Macro 与 Mod Matrix）

Sound 视图采用 **5 个零滚动分页**设计，确保所有核心参数在小屏幕上无需翻页即可直达：

`OSC` / `FILTER` / `ENV` / `MACRO` / `MATRIX`

严格参数上限设计：**振荡器 ≤ 6**、**滤波器 = 4**、**ADSR = 4/组**、**LFO = 4/组**、**其余分组 ≤ 4**。

### 引擎分类选择器（5 大分类 · 26 个合成引擎）

| 分类 | 亮点与说明 |
| --- | --- |
| `Analog` | 首位内置原生立体声 **`Hyper saw`** 超级锯齿波，适合肥厚 Lead 与 Pad |
| `FM & Harm` | 首位内置原生立体声 **`4-op FM`**（支持 **4 种算法**）及谐波合成引擎 |
| `Keys & Chord` | 键盘、电钢与和弦类合成引擎 |
| `Phys & Vocal` | 物理建模与人声共振峰引擎 |
| `Drums & Noise` | 合成鼓组与噪声打击乐引擎 |

- **声场输出**：支持 `Stereo` / `Wide` 宽声场立体声输出。
- **滤波器**：共 **6 种滤波器**，包含经典的 **`LowPass24`**。

### 5 种采样器模式

1. **`Single`**：单采样旋律播放，支持音高与包络编辑。
2. **`Slice`**：支持**均分切片**与**瞬态检测切片**，将 Loop 拆分为可独立触发的切片。
3. **`Kit`**：多鼓垫鼓组模式，每个鼓垫拥有独立的 **`Start / DJ Filter / Drive`** 参数。
4. **`Multi`**：多采样音区映射模式。
5. **`Grain`（颗粒采样）**：基于有界固定颗粒池与 Hann 窗的立体声颗粒引擎。提供 **`Position`**、**`Size`**（10–390 ms）、**`Density`**（2–80 粒/秒），并直接暴露 **`Spray / Scatter / Spread`** 与 **`Reverse`**（反向颗粒播放），可用于制作环境铺底、纹理与实验音色。

### 实时对拍 `Fit bars` 与无损拉伸 `Warp copy`

- **`Fit bars`**：提供 `Off / 1/2 / 1 / 2 / 4 bars` 选项，让采样实时跟随当前工程 BPM 对拍变速。
- **`Warp copy`**：选中 **`Warp copy`** 后按 **`A`**，系统会使用离线 **WSOLA** 算法执行**不改音高**的时间拉伸，并将新文件**无损另存**至 `/mnt/SDCARD/TwillMove/samples/Warped/`，**绝不覆盖原文件**，同时支持一步撤销。

### 4-Macro 与 Mod Matrix

- **4 个命名宏（`M1–M4`）**：可将多个关键音色参数映射到 4 个宏旋钮上，方便双霍尔摇杆实时演奏。
- **Mod Matrix（调制矩阵）**：支持将 **`Envelope` / `LFO` / `Velocity` / `KeyTrack` / `Macro 1–4`** 路由到音高、滤波、颗粒位置等目标参数。

### 采样录制与并轨工具

- **磁带循环录音机**：`Sound (sampler) > Tape`，适合录制并循环叠加素材。
- **轨道并轨**：`Clip menu > Bounce`，将合成器或重效果轨道渲染为独立音频采样。
- **实时音乐采集**：在 Mixer 中按 **`L1 + Y`** 启动实时音乐采集（Record music）。

---

## 8. 视图五：Mixer（混音台、一键侧链与效果器）

Mixer 视图提供各轨道电平、声像、编组路由与总线效果控制。

- **轨道条与编组路由**：使用十字键选择轨道，调整音量、声像与静音/独奏；按 **`L1 + X`** 将轨道快速路由至 **Group A / Group B** 编组或取消编组，方便配合 `PERF MACRO` 做整组静音。
- **总线 Master**：统一控制总输出电平与总线动态。
- **8 种立体声插入效果器**（均带独立**旁路开关 Bypass**）：

| 效果器 | 主要功能与模式 |
| --- | --- |
| `EQ` | 立体声均衡器，塑形频段平衡 |
| `Compressor` | 单轨动态压缩器 |
| `BusComp` | 总线/编组粘合压缩器 |
| `Duck` | 一键侧链抽吸效果：支持 **`1/4`**、**`1/8`** 节拍律动及 **`Kick`** 触发侧链 |
| `LoFi` | 降采样与位深压碎，营造复古颗粒质感 |
| `Saturator` | 饱和激励器，含 **`Tape` / `Tube` / `Fold`** 三种染色模式 |
| `ModFx` | 调制效果器，含 **`Chorus` / `Phaser` / `Flanger`** 三种模式 |
| `DualFilter` | 双模式立体声滤波器 |

- **`Sends FX` 发送效果**：内置多种 **Reverb / Delay** 风格预设，通过各轨道发送量共享空间混响与延迟，节省算力并保持混音空间统一。

---

## 9. Play 演奏模式、双霍尔摇杆、Keep Last 与 8 键声部引导和弦（ARP）

### 进入 Play 模式与 8 键布局

- **进入 / 退出 Play**：按 **`L1 + Y`**。
- **8 键分布**：
  - **1–4 号键**：`Down` / `B` / `Left` / `Right`
  - **5–8 号键**：`Y` / `A` / `Up` / `X`
- **力度控制**：轻按 **`L2`** 在轻/重力度之间切换；按住 **`L2`** 触发**重音 127**。
- **八度 / 鼓库切换**：按 **`R1 + Up / Down`** 快速升降八度或切换 Drum Kit 鼓库。
- **录音待命**：按 **`L1 + A`** 开启/关闭录音待命（Arm）。
- **量化**：按 **`R1 + L2`** 对录制音符执行量化对齐。

### 双霍尔摇杆与锁存/提交

- **双霍尔摇杆**实时控制当前音色的 **4-Macro**（支持自定义映射为 `Mod Wheel` / `Pitch Bend` / `M1–M4`）。
- 按 **`L1 + R1`** 可**锁存/提交（Commit/Latch）**当前摇杆偏移状态，解放双手继续按弦或触发效果。

### `Keep last` 回溯抓取

- 在灵感爆发但忘记先按录音时，按下 **`L1 + Start`** 即可触发 **`Keep last`**，自动回溯抓取刚才弹奏的乐句写入 Clip。
- 支持引擎：**Macro 合成器**、**`Single`**、**`Grain`** 与 **`Kit`**。

### 琶音器（ARP）与 8 键声部引导和弦

- **ARP 模式**：`Up` / `Down` / `UpDown` / `Random` / `Pattern`。
- **ARP 时值**：`1/8` / `1/16` / `1/32`。
- **Latch 锁存**：在 Control 层按 **`Y`** 开关 Latch，松开按键后琶音持续运行。
- **声部引导和弦（Voice-Leading Chords）**：在 `Chord` 选项中选择 **`Lead maj` / `Lead min` / `Lead M7` / `Lead m7`**。只需在掌机的 8 个按键上顺序按下根音，引擎便会自动计算并应用**最小音程平滑转位**，让和弦进行自然流畅，不再出现生硬的平行大跳。
- 支持引擎：**Macro 合成器**、**`Single`** 与 **`Grain`**。

---

## 10. PERF MACRO：6 个 Punch-in 演奏效果与时间线录制（REC FX）

在 **Session**、**Play** 或 **Arrangement** 视图中，按 **`R2 + Y`** 即可呼出 **`PERF MACRO`** 现场演奏面板。

### 左手十字键（编组与过门）

| 按键 | 功能 |
| --- | --- |
| `Up` | 独奏当前轨道（Solo） |
| `Down` | 静音 **Group A** |
| `Left` | 静音 **Group B** |
| `Right` | 触发 **Fill** 过渡场景 |

### 右手功能键（按住生效，轻按 `R1` 翻页）

| 按键 | 第一页（`R1:FX 1/2`） | 第二页（`R1:FX 2/2`） |
| --- | --- | --- |
| `Y` | **`HIGH PASS`**（高通扫频） | **`HALF TIME`**（半速降八度） |
| `A` | **`LOW PASS`**（低通扫频） | **`WASH`**（立体声弥散铺底） |
| `X` | **`STUTTER`**（1/16 拍重复） | **`STUTTER`**（1/16 拍重复） |
| `B` | **`TAPE STOP`**（磁带刹停） | **`TAPE STOP`**（磁带刹停） |

### 演奏动作时间线录制（`REC FX`）

- 按 **`R1 + X`** 开关 **`REC FX`**（界面右上角会点亮 `REC FX` 提示）。
- 在 **Arrangement** 播放期间实时按下的 **Punch-in FX** 与 **Group Mute** 动作会被完整记录到时间线中。
- 循环回绕时自动**覆盖合并**旧动作，支持**一键撤销**（`Select + B`）。
- 录制完成后，无论是在工程内自动回放，还是离线导出为整曲 **WAV**，演奏动作都会精确重现。

---

## 11. MIDI、音频设置、工程格式兼容与常见问题排查

### USB MIDI 与外部时钟同步

- 在 `Main menu > MIDI` 中可配置 USB MIDI 输入/输出设备、通道映射以及外部 MIDI Clock 同步，方便与桌面 DAW、外置键盘或合成器联动。

### 工程格式兼容（`.twill`）

- Twill Move 保持对旧版 `.twill` 工程的**向后兼容**：不含新字段的旧工程会按原格式保存。
- 当工程中使用了 **`Grain`** 设置（即使之后切回普通 Sampler）或包含 **`Grain` 自动化 / P-Lock** 时，将自动升级保存为包含扩展字段的新格式（TWIL 格式 5），避免旧版本软件误读并覆盖颗粒参数。

### 常见排查与建议

| 现象 | 建议解决方案 |
| --- | --- |
| 播放复杂多轨时出现轻微爆音或断续 | 前往 `Main menu > Settings` 将音频缓冲从 `Low`（512）切换至 **`Safe`（1024）** |
| 耳机音量偏小 | 提高 **实时监听增益（0–12 dB）**，不会影响导出的 WAV 响度 |
| 误操作改乱了片段或参数 | 立即按 **`Select + B`** 撤销；若需回滚整份工程，可重新加载未保存前的工程或备份文件 |
| 担心 `Warp copy` 破坏原始采样 | 放心操作：`Warp copy` 始终将拉伸结果另存至 `/mnt/SDCARD/TwillMove/samples/Warped/`，原文件保持原样 |
| 升级版本前如何备份 | 定期将 `/mnt/SDCARD/TwillMove/` 目录（含 `projects/`、`samples/`、`settings.txt`）备份至电脑 |
