# GRAIN 采样音源施工说明

以 SLOOP v2.8.5 的有界颗粒调度思路为基础，不接入 FM-1 固件、ADPCM 或素材。GRAIN 是现有 Sampler 音源模式，播放现有缓存的 WAV/AIFF/FLAC 与录音；沿用采样路径、音符、包络、滤波、Mixer、离线导出。

- 新参数：位置、粒长、密度，使用稳定参数 ID，接入自动化、P-Lock 与调制。
- Hann 窗、逐轨触发上限、固定颗粒池和确定性状态，回调不访问文件或分配。
- 单采样立体声优先。不进行全工程拉伸、不搬入 FM-1 的样本格式。
- 兼容旧工程；新扩展不可被旧版默默当作普通采样覆盖。验证项目和便携工程保存重开。
- 验收：主机构建、旧回归、确定性输出、释放/停止、颗粒上限和回调分配审计；另构建隔离 ARM 候选包。

## 首版操作

进入 **Instrument**，选 **Grain sampler**，选一段现有采样或用 **Record audio / Record music** 录制。音符按 Root 逐半音变调；Position 在 Start–End 内选取颗粒中心，Grain size 为 10–390 ms，Density 为 2–80 粒/秒。Reverse 作用于新触发的音符；活动音符可通过自动化、P-Lock 或调制器改变位置、长度、密度及微调，变化作用于新生颗粒。保持原始 PCM 的单声道或立体声；该模式不提供 Tempo Warp、循环点模式、音轮合成或新素材。

每音符固定 4 个颗粒、每轨最多 3 个按住的音符（释放中的声音仍由原有全局声部预算和短暂偷音淡出约束）。过载时不开始额外颗粒，已有窗口照常结束。采样区内插使用已有 Snapshot 生命周期；音频线程不新增长期样本所有权、堆分配或文件访问。录音及离线导出复用现有路径。项目中保留 GRAIN 设置（即使切回普通 Sampler），或 GRAIN 自动化/锁值时使用 TWIL 格式 5，旧版本不会打开；不含新字段的旧工程保存保持原格式。独立音色预设和便携项目复用同一验证。

## 代码来源与许可证

颗粒内核采用 [Felucca/SLOOP v2.8.5 eng_grain.c](https://github.com/isod89/sloop-fm1/blob/v2.8.5/firmware/src/eng_grain.c) 的固定池、查表插值 Hann 窗和按重叠数归一化设计。原作者 Leo Kuroshita / Hügelton Instruments（2026），GPL-3.0-only。RIFFTUCK 的实现改为以 48 kHz 已解码 PCM 为源、立体声读取、每音符独立四粒池、可确定无随机的颗粒中心和按键方向。不含 FM‑1 的闪存、ADPCM、固件、预设或素材。分发时保留软件许可和对应源代码。

本轮没有接通 Arp Take / PLAY Keep Last 与 Grain 的重演写入；普通音符录入与逐步编程仍走原路径。Tape 投放生成常规 Sampler，投放后可手动切到 Grain；从 Grain 的采样页发起的采样录制可使用当前模式。
