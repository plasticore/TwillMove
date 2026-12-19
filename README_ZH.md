# Twill Move v1.0.0

**独立掌机 Groovebox 与音乐工作站** (GPL-3.0)

[English](README.md) | [简体中文](README_ZH.md) · [Operation Manual (EN)](Docs/MANUAL_EN.md) | [操作手册（中文）](Docs/MANUAL_ZH.md) · [Build Guide](BUILDING.md) | [Releases](https://github.com/plasticore/TwillMove/releases)

---

## 界面展示

| Session 视图 | Play 演奏视图 |
| --- | --- |
| ![Session 视图](Docs/images/screenshot-session.png) | ![Play 演奏视图](Docs/images/screenshot-play.png) |
| **Performance Macro 演奏效果** | **合成器引擎（Analog / Hyper saw）** |
| ![Performance Macro 演奏效果](Docs/images/screenshot-perf-macro.png) | ![合成器引擎（Analog / Hyper saw）](Docs/images/screenshot-synth.png) |

---

## v1.0.0 新特性与核心能力

### 26 个分类合成器引擎（5 大分类）
按五大分类整理，支持 **Stereo / Wide** 立体声输出与 **24 dB/oct LP 滤波器（`LowPass24`）**：
- **Analog** — 以原生立体声 `Hyper saw` 为首，含 Virtual Analog、Swarm 等
- **FM & Harm** — 以原生立体声 `4-op FM`（4 种算法）为首，含 2-op / 6-op FM、Additive 与 Wave terrain
- **Keys & Chord**
- **Phys & Vocal**
- **Drums & Noise**

### 掌机优先的参数精简与 4 宏控制（4-Macro）
严格控制单页参数数量，实现零滚动 `SOUND` 标签页，同时保留完整的 **Mod Matrix**：
- `OSC`：≤ 6 个参数
- `FILTER`：4 个参数
- `ENV`：每阶段 4 个参数
- `LFO`：4 个参数
- `MACRO`：4 个可命名宏（`M1`–`M4`）

### 双霍尔摇杆表现力控制
在 **TrimUI Brick Pro** 的 `PLAY` 模式下，双霍尔摇杆直接实时控制 4 个宏参数。按下 **`L1 + R1`**（**Commit/Latch**）可在演出中锁定或解锁宏位置。

### 5 种采样器模式与非破坏性 BPM 拉伸
- **`Single`**、**`Slice`**（瞬态或网格切片）、**`Kit`**（每槽位独立 Start / DJ Filter / Drive）、**`Multi`** 与 **`Grain`**（直接提供 `Spray` / `Scatter` / `Spread` 控制，完整支持 `Keep last` 与 `ARP`）
- **`Fit bars`** 自动变调匹配与离线 WSOLA **`Warp copy`**（非破坏性 WAV 保存至 `samples/Warped/`，支持 1 步撤销）

### 5 套即用出厂音色合集（40 个音色）
- **Late Train**
- **Basement**
- **After Rain**
- **Night Drive**（Synthwave）
- **Tape Dust**（Lo-Fi）

每套合集均附带精选的 **Demo** 与 **Starter** 工程模板。

### 完整混音台、一键侧链与创意效果器
- **立体声插入效果器**（支持单轨 / 编组 / 总线）：`EQ`、`Compressor`、`BusComp`、`Duck`（`1/4`、`1/8`、Kick 侧链）、`LoFi`、`Saturator`（`Tape` / `Tube` / `Fold`）、`ModFx`（`Chorus` / `Phaser` / `Flanger`）、`DualFilter`
- **发送效果器（Send FX）**：多种风格化混响（Reverb）与延迟（Delay）预设

### 现场演出套件
- **8 键音阶/和弦打击垫**，支持 **声部导进和弦琶音（Voice-Leading Chord ARP）**（`Lead maj`、`Lead min`、`Lead M7`、`Lead m7`）
- **`Keep last`** 回溯式乐句捕获
- **`PERF MACRO`**（`R2 + Y`）内置 **6 种 Punch-in 演出效果**：`High Pass`、`Low Pass`、`Stutter`、`Tape Stop`、`Half Time`、`Wash`
- **演出动作时间线录制**（`R1 + X` **`REC FX`**），支持 1 步撤销与 Arrangement WAV 导出
- **Fill Scenes**、**Song 模式**、**Tape** 循环录音机、**Bounce** 与 **Music Capture**

---

## 在 TrimUI Brick Pro（NextUI）上快速安装

1. 从 [GitHub Releases](https://github.com/plasticore/TwillMove/releases) 下载 `TwillMove.pak.zip`。
2. 解压至以下任一路径：
   - `/mnt/SDCARD/Roms/TwillMoveProj (MUSIC)/Twill Move.pak/`
   - *或* `/mnt/SDCARD/Tools/tg5040/Twill Move.pak/`
3. 用户工程、采样与导出文件安全保存在 `.pak` 外部的 `/mnt/SDCARD/TwillMove/`。

> **音频引擎：** 48 kHz 内部 DSP，可选 **Low（512）** 或 **Safe（1024）** 音频缓冲。

---

## 硬件性能实测

在 **TrimUI Brick Pro**（Allwinner A133P Cortex-A53 @ 1.8 GHz，1024×768）上实测：
- **带效果器 Demo 工程：** 单核平均 CPU 约 **31.1%**（中位数 **29.2%**）
- **UI 帧耗时：** 约 **2.5 ms**（60 fps 预算为 16.6 ms）

---

## 从源码构建

桌面端快速构建与测试（macOS / Linux）：

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

ARM64 掌机交叉编译说明请参见 [BUILDING.md](BUILDING.md)。

---

## 文档索引

- [操作手册（中文）](Docs/MANUAL_ZH.md)
- [Operation Manual (English)](Docs/MANUAL_EN.md)
- [菜单参考](Docs/RIFFTUCK_MENUS.md)
- [颗粒采样器指南](Docs/GRAIN_SAMPLER.md)
- [设计文档](Docs/DESIGN.md)
- [构建指南](BUILDING.md)

---

## 上游致谢、第三方许可与开源协议

Twill Move 基于 **GNU General Public License v3.0**（[LICENSE](LICENSE)）发布。

- **上游项目：** [Liminal Kid / Twill Studio](https://github.com/LiminalKid/TwillStudio)
- **Mutable Instruments `eurorack` / Plaits 与 `stmlib`：** MIT 许可
- **pugixml：** MIT 许可
- **dr_libs：** Public Domain / MIT-0
- **Inter 与 Barlow Condensed 字体：** SIL Open Font License 1.1
- **出厂采样：** CC0 1.0 Universal
