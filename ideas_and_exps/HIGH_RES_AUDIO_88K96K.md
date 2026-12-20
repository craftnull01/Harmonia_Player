# HIGH_RES_AUDIO_88K96K — 88.2 / 96 kHz 高解析音频支持调研

> 2026-11-18。需求：让固件能播 88.2k / 96k（不同位深）的 WAV / FLAC，并评估改动面。
> 本文只做**调研 + 改动清单**，尚未改代码。测试素材已生成到 U 盘 `D:\hi-res-test\`。
>
> 结论先行：**硬件不是瓶颈**（CS43131 手册明确支持 Double-Speed，板载 24.576 MHz 晶振对 88.2k / 96k 都合规）；
> **软件瓶颈有两处**——`mp3_player.c` 的采样率白名单、全链路统一 int16 的输出接口。
> 只求「能播」约 20 行代码；要「真高解析（保留 24/32bit）」需改解码层与 `audio_pcm_write` 接口，约 200 行、跨 6 个文件。

---

## 0. TL;DR

| 维度 | 现状 | 支持 88.2k / 96k 要做什么 | 工作量 |
|---|---|---|---|
| CS43131 ASP 采样率 | `ASP_SPRATE` 只定义了 32/44.1/48 三档 | 补 `0x03`=88.2k、`0x04`=96k（手册 p.114 表） | 6 行 |
| 板载 MCLK（24.576 MHz） | 直通 24.576 MHz（`MCLK_INT=0`） | **无需改**：手册 p.114 明示「除 384k 主模式外，MCLK_INT 可为 22.5792 或 24.576 MHz」 | 0 |
| ESP32 I2S | 默认 XTAL 40 MHz + 小数分频 | **APLL 在 S31 上不可用**（分频比恒 1 + 硬件 /2，实测低八度）；用 XTAL + `mclk_multiple=128`（误差 <0.03%） | 2 行 |
| 采样率枚举 / 白名单 | `audio_fs_t` 3 档；`mp3_player` 硬编码 3 档 | 各加 2 档 | ~10 行 |
| 位深 | 解码器 → I2S 全链路 int16（24bit 右移 8、32bit 右移 16） | 接口改 int32 左对齐，I2S/CS43131 本来就是 32bit slot | ~200 行 |
| EQ / 回放增益 | 系数按任意 fs 现算（RBJ），无需改 | 无 | 0 |
| 蓝牙 | 重采样到 48k/44.1k，任意 L/M 已支持 | 无（88.2→48、96→44.1 的 L/M 系数会变大，占 PSRAM） | 0 |
| UI | 不显示采样率/位深 | 可选：播放页加「96 kHz / 24 bit」徽标 | 小 |

---

## 1. 测试素材（已生成到 U 盘）

### 1.1 生成方式

- 源：U 盘里现成的真实曲目（按用户要求，**不用合成正弦**）：
  - `D:\musics\fmttest\周杰伦-夜曲.flac`（44.1k / 16bit，截 60–90s）
  - `D:\musics\vintage\加州旅馆 - 华语群星.wav`（44.1k / 16bit，截 120–150s）
  - `D:\musics\vintage\02惠威高低音测试 APE格式.wav`（44.1k / 16bit，截 30–60s）
  - `D:\musics\covertest1\...Bustling Markets.flac`（44.1k / **24bit**，截 60–90s）
- 工具：ffmpeg 7.1.1，`aresample=resampler=soxr:precision=28`（高质量重采样），`-t 30`。
- 位深：`pcm_s16le` / `pcm_s24le` / `pcm_s32le` / `pcm_f32le`；FLAC 用 `-sample_fmt s32 -bits_per_raw_sample 24`。
- 每个文件 30s，便于真机快速切歌；文件清单另存 `D:\hi-res-test\README.txt`。
- 目录：`D:\hi-res-test\`，共 24 个音频文件（另附 `README.txt`）、约 301 MB（FAT32）。

### 1.2 文件清单（ffprobe 实测）

| 文件 | 采样率 | 位深/格式 | 大小 |
|---|---|---|---|
| `88.2k_pcm16_夜曲_30s.wav` | 88200 | PCM16 | 10.1 MB |
| `88.2k_pcm24_夜曲_30s.wav` | 88200 | PCM24 | 15.1 MB |
| `88.2k_pcm32_夜曲_30s.wav` | 88200 | PCM32 | 20.2 MB |
| `88.2k_pcm32f_夜曲_30s.wav` | 88200 | float32 | 20.2 MB |
| `88.2k_flac16_夜曲_30s.flac` | 88200 | FLAC 16 | 4.4 MB |
| `88.2k_flac24_夜曲_30s.flac` | 88200 | FLAC 24 | 9.1 MB |
| `88.2k_pcm24_加州旅馆_30s.wav` | 88200 | PCM24 | 15.1 MB |
| `88.2k_flac24_加州旅馆_30s.flac` | 88200 | FLAC 24 | 7.2 MB |
| `88.2k_pcm24_惠威测试_30s.wav` | 88200 | PCM24 | 15.1 MB |
| `88.2k_pcm24_Eastshade_30s.wav` | 88200 | PCM24 | 15.1 MB |
| `88.2k_flac24_Eastshade_30s.flac` | 88200 | FLAC 24 | 8.2 MB |
| `96k_pcm16/24/32/32f_夜曲_30s.wav` | 96000 | PCM16/24/32/float | 11–22 MB |
| `96k_flac16/24_夜曲_30s.flac` | 96000 | FLAC 16/24 | 4.5 / 9.4 MB |
| `96k_pcm24_加州旅馆_30s.wav` / `.flac` | 96000 | PCM24 / FLAC24 | 16.5 / 7.3 MB |
| `96k_pcm24_惠威测试_30s.wav` | 96000 | PCM24 | 16.5 MB |
| `96k_pcm24_Eastshade_30s.wav` / `96k_flac24_Eastshade_30s.flac` | 96000 | PCM24 / FLAC24 | 16.5 / 8.4 MB |
| `ref_44.1k_pcm24_夜曲_30s.wav` | 44100 | PCM24 | 7.6 MB |
| `ref_44.1k_flac24_夜曲_30s.flac` | 44100 | FLAC24 | 3.7 MB |

### 1.3 这批素材能测什么、不能测什么

- **能测**：解码器是否正确识别 88.2k/96k 与 24/32bit 容器；采样率白名单是否放行；CS43131 切到
  Double-Speed 后是否正常出声、时长/进度/seek 是否正确；切歌（44.1k↔96k）是否爆音；蓝牙是否正常重采样。
- **不能测**：频率级验证（源是 44.1k 升采样，任何「假 96k」也能播）。
  若要证明 DAC 真的跑在 96k，需要 >24 kHz 的信号（例如 30 kHz 正弦在 48k 下不可能存在）。
  可选补充：`ffmpeg -f lavfi -i "sine=f=30000:r=96000:d=10"` 生成 30 kHz 正弦，用电脑声卡/录音回采频谱确认。
- **位深局限**：除 Eastshade（真 44.1k/24bit）外，源全是 16bit；升到 24/32bit 只是**容器升位（低位为 0）**。
  这足以验证「解码器/接口是否按位深处理」，但听感与 16bit 无差。真正验证 24bit 精度请用 Eastshade 或后续下载原生 24/96 素材。

---

## 2. 现状：从文件到 DAC 的完整链路

```
文件 → audio_decoder_open/read（统一 int16） → mp3_player 采样率白名单
     → audio_pcm_start/audio_pcm_write（EQ+增益，int16→int32 左对齐）
     → I2S（32bit slot） → CS43131（ASP_SPRATE）
```

### 2.1 解码层：**统一 int16 输出**（位深瓶颈）

| 格式 | 解码器 | 现状 |
|---|---|---|
| FLAC | dr_flac | `audio_decoder.c:301` 调 `drflac_read_pcm_frames_s16()`，24bit 被右移 8 位 |
| WAV | 自研 `wav_decoder.c` | 支持 PCM 8/16/24/32 + float32 解析（`wav_parse_fmt`），但 `wav_decoder_read()`（344–381 行）把 24bit `>>8`、32bit `>>16`、float `×32767` 统一成 int16 |
| MP3 | minimp3 | 原生 16bit，无高解析 |
| OGG | Tremor（定点） | 原生 16bit，无高解析 |

- `audio_decoder.h:50` 的接口签名就是 `int16_t *out`，**位深在这一层就丢了**。
- 好消息：WAV 解析器已经接受 8000–192000 Hz（`wav_decoder.c:136`），FLAC 的 `dr_flac.h:5332`
  `sampleRateTable` 里本来就有 88200 / 96000——**解码库层面不需要改**，只需换输出位深函数。

### 2.2 播放层：**采样率白名单**（采样率瓶颈，直接原因）

`main/core/hardware/audio/mp3_player.c:92-104`：

```c
sr = audio_decoder_sample_rate(dec);
if (sr != 32000 && sr != 44100 && sr != 48000) {
    ESP_LOGW(TAG, "unsupported sample rate: %u", (unsigned)sr);
    reason = MP3_STOP_FORMAT_UNSUPPORTED;   // → UI toast「歌曲格式不支持」，自动跳下一曲
    goto cleanup;
}
fs = (audio_fs_t)sr;
```

- 这是 88.2k/96k 文件**直接不播**的原因。枚举 `audio_fs_t`（`audio.h:28-31`）也只有 3 档。
- 若只放宽这里而不加枚举/驱动分支，会在 `audio_configure_fs()` 里报
  `cs43131: unsupported sample rate 96000`（`cs43131.c:431`）。

### 2.3 输出层：I2S 32bit slot 已就绪

`audio.c:124-150`：I2S 固定 `I2S_DATA_BIT_WIDTH_32BIT` + `I2S_SLOT_BIT_WIDTH_32BIT`，
PCM 一律 `int16 << 16` 左对齐送 DAC（`audio.c:320-322`）。
即**硬件接口本来就是 32bit 的**，只是软件在最后一步把 24/32bit 精度砍掉了。

- 采样率切换流程（`audio.c:211-258`）：静音 → `cs43131_set_sample_rate()` → 重配 I2S 时钟 →
  静音 preload 冲刷整条 DMA → 取消静音 → `eq_notify_sample_rate()`。**88.2/96k 直接复用这条路径**。
- 蓝牙路径（`audio.c:266-279`）：`bt_audio_set_source_fs(src_fs)` 接受任意 fs，重采样器按 L/M 有理数工作
  （`resampler.h`），88.2→48（147/80）、96→48（2/1）、96→44.1（320/147）都能算。

### 2.4 CS43131 驱动：只有 3 个 ASP_SPRATE 常量

`cs43131.c:78-81`：

```c
#define ASP_RATE_32000  0x00
#define ASP_RATE_44100  0x01
#define ASP_RATE_48000  0x02
```

`cs43131_set_sample_rate()`（420–448 行）只认这三个值，其它直接 `ESP_ERR_INVALID_ARG`。
手册 p.114（7.1.7 Serial Port Sample Rate，地址 `0x01000B`）的完整表：

| 值 | 采样率 | 值 | 采样率 |
|---|---|---|---|
| `0000` | 32 kHz | `0100` | **96 kHz** |
| `0001`(默认) | 44.1 kHz | `0101` | 176.4 kHz |
| `0010` | 48 kHz | `0110` | 192 kHz |
| `0011` | **88.2 kHz** | `0111` | 352.8 kHz |
| | | `1000` | 384 kHz |

> 用户提到的「最初研究时已经得出不同采样率的参数，但只写了三种进去」——就是这张表的
> `0011`/`0100` 两档，驱动里补上即可。

### 2.5 EQ / 回放增益：无需改

- `eq.c:43-70` 的 biquad 系数用 RBJ Cookbook 按 `fs` 现算（`w0 = 2πfc/fs`），任意 fs 成立；
  `eq_notify_sample_rate()` 在每次切采样率时重算（`audio.c:254`）。
- 回放增益是 float 域乘性系数，与位深/采样率无关。

### 2.6 蓝牙：无需改（但重采样系数会变大）

- `bt_audio.c:114-122` 用 `resampler_init(src, out, ...)` 按任意 fs 对初始化；88.2/96 源自动重采样到
  SBC 协商的 48k/44.1k，EQ 在**重采样之后**按输出 fs 处理（现状已如此）。
- 代价：88.2→48 的 L=147、96→44.1 的 L=320，系数表 147×32×4B≈18.8 KB / 320×32×4B≈40 KB（PSRAM），
  且在切歌瞬间重算一次，可接受。

### 2.7 UI / 元数据：目前没有格式显示

- 播放页不显示采样率/位深（全项目 grep 无 `kHz` 显示）；`.npd` 元数据（`song_meta.h`）只有
  标题/副标题/增益/封面，无采样率字段。
- 高解析曲目与普通曲目在 UI 上**无法区分**——这是产品层需要决定的事（见 §4 阶段 3.2）。

---

## 3. 硬件可行性（按手册逐条核对）

### 3.1 CS43131 支持 Double-Speed

手册 §3 Table 3-9 注（p.19）明确：**Single-Speed = 32/44.1/48k，Double-Speed = 88.2/96k，
Quad-Speed = 176.4/192k**。`CS43131_FILTER_OPTIONS.md:71` 也已引用：「NOS 的 droop 在
Double-Speed（88.2/96k）只有 0.73 dB」——说明芯片端早已按此设计。

### 3.2 板载 24.576 MHz 晶振对 88.2k 与 96k 都合规

- 手册 p.114（7.1.7）原文：**"If ASP_SPRATE = 384 kHz and the CS43131 operates in Master Mode,
  MCLK_INT is required to be 24.576 MHz. For all other rates, MCLK_INT can be either 22.5792 MHz
  or 24.576 MHz."**
  → 88.2k 在 24.576 MHz 下**是手册允许的**，不需要换晶振、不需要 PLL 重配。
- 流程上是 slave 模式（`cs43131.c:309-313`，`0x040018=0x0C`），不涉及 384k 主模式限制。
- 另见 p.43 Table 4-3：Direct XTAL 模式 `MCLK_SRC_SEL=00` + `MCLK_INT=0` → 24.576 MHz，
  正是项目现状（`cs43131.c:60-61`、`303`）。

### 3.3 时钟比：96k 是整数比，88.2k 不是（但已有先例）

| 采样率 | MCLK/LRCK（24.576 MHz） | 说明 |
|---|---|---|
| 44.1k | 557.28 | **现状就在用**，长期稳定 → 证明芯片接受非整数比 |
| 88.2k | 278.64 | 同理，理论可用；实测指标待验证 |
| 96k | **256.00** | 整数比，理论最优 |

手册滤波器指标（Table 3-9）的测试条件是「MCLK_INT 是 Fs 的整数倍」，属于**测试条件**，
不是工作限制；实际工作由 `ASP_SPRATE` 告知芯片当前 Fs。真正需要真机确认的是
88.2k 下的 THD+N / 抖动是否仍达标（建议用 `-90dB` 低电平素材或频谱对比 44.1k 基线）。

### 3.4 ESP32-S31 的 I2S 时钟：APLL 不可用，用 XTAL 40 MHz + `mclk_multiple=128`

- **默认源是 XTAL 40 MHz**：`esp_hal_i2s/esp32s31/include/hal/i2s_ll.h:48-50`
  `I2S_LL_DEFAULT_CLK_SRC = I2S_CLK_SRC_XTAL`、`I2S_LL_XTAL_CLK_FREQ = 40 MHz`。
  I2S 用 `N + b/a` 小数分频（N 8bit、b/a 9bit，分辨率 1/512）。
- **APLL 在 S31 上不可用（2026-11-18 实测）**：S31 的
  `CLK_LL_APLL_MIN_HZ` 只有 **5.303 MHz**（`esp_hal_clock/esp32s31/.../clk_tree_ll.h:56`），
  而 `i2s_set_get_apll_freq()` 用 `mclk_div = CLK_LL_APLL_MIN_HZ/mclk + 1` 计算，
  对 22.58 MHz 得到 **分频比 1**；IDF `i2s_common.c` 明确注释「div = 1 时硬件仍会
  /2」→ 实际 MCLK 减半、LRCK 减半，**所有采样率都低一个八度**（实测 88.2k 直接听出）。
  这是 S31 的 IDF 移植问题，不是本项目代码错；不要为了「精度」切 APLL。
- **正确配置**：`clk_src = I2S_CLK_SRC_XTAL` + **`mclk_multiple = I2S_MCLK_MULTIPLE_128`**。
  - 默认 256 时 88.2k×256 = 22.58 MHz，超过 40 MHz / 1.99 的上限，IDF 报
    `sample rate is too large`（实测）；128 时 mclk = 11.29 MHz，40/11.29 = 3.54 ✓。
  - 各采样率的分频比（误差均 <0.03%，约 0.5 音分）：44.1k→7.086、48k→6.510、
    88.2k→3.543、96k→3.255。BCLK 不变（32bit slot × 2ch = 64×fs）。
- BCLK：96k×64 = 6.144 MHz、88.2k×64 = 5.6448 MHz，远低于 CS43131 的 SCLK 上限。

### 3.5 位宽：32bit slot 已经写好

`cs43131.c:318` `REG_SAMPLE_LEN=0x04`（ASP_SPSIZE=00 → 32bit）；
`cs43131.c:327-331` `0x05000A/B=0x07/0x0F`（通道各 32bit）。
手册 p.114 7.1.8 确认 `ASP_SPSIZE=00` 即 32bit。**DAC 端本来就能收 32bit，缺的只是软件把
int32 完整送过去。**

---

## 4. 改动清单（建议分 3 个可独立验收的阶段）

### 阶段 1：让 88.2k / 96k「能播」（采样率，最小可用）

目标：白名单放行 + ASP_SPRATE 补两档 + I2S 时钟。此阶段 24bit 仍会被截成 16bit，但采样率正确。

| 文件 | 改动 |
|---|---|
| `main/core/hardware/audio/audio.h` | `audio_fs_t` 加 `AUDIO_FS_88200 = 88200`、`AUDIO_FS_96000 = 96000`；更新函数注释 |
| `main/core/hardware/audio/cs43131.c` | 加 `ASP_RATE_88200 0x03`、`ASP_RATE_96000 0x04`（手册 p.114）；`cs43131_set_sample_rate()` 补两个分支 |
| `main/core/hardware/audio/cs43131.h` | 注释「44100 或 48000」→「32k/44.1k/48k/88.2k/96k」 |
| `main/core/hardware/audio/mp3_player.c` | 白名单加 `sr != 88200 && sr != 96000` |
| `main/core/hardware/audio/audio.c` | `audio_pcm_start()` 白名单加两档；`clk_src` 显式 `I2S_CLK_SRC_XTAL` + `mclk_multiple = I2S_MCLK_MULTIPLE_128`（init 与 `audio_configure_fs()` 两处；APLL 实测低八度不可用、默认 256 会报 `sample rate is too large`，见 §3.4） |
| `main/core/utils/power_service.c` | 息屏频率改**提升式**：基础 80，蓝牙或采样率>48k 任一成立即 160MHz；守护任务每秒核对，切歌时 mp3_player 调 `power_service_refresh_freq()` 立即调频 |
| `main/core/hardware/audio/bt_audio.c/.h` | ringbuf 96→192KB、满时等待 100→300ms；新歌开头预填充，避免点开歌曲跳过开头 |

预估 ~20 行。验收：用 `88.2k_pcm16_夜曲_30s.wav`、`96k_pcm16_夜曲_30s.wav` 能正常播放，
时长 30.0s、进度/seek 正确；44.1k↔96k 切歌无爆音。
注意：阶段 1 不改 `audio_pcm_start` 之外的计算，`s_duration_s = total_frames / sr` 在 96k 下仍然正确
（uint32 到 4 小时才溢出）。

### 阶段 2：保留位深（float32 直出，2026-11-18 已实现）

目标：解码器统一输出 **float32（±1.0）**，全链路在 float 域做 EQ/回放增益，
I2S 前 ×2^31 转 int32 左对齐。24bit 及以下无损；32bit 整数 PCM 只有 24bit
有效精度（float 尾数限制，见 §6）。

| 文件 | 改动 |
|---|---|
| `audio_decoder.h/.c` | `audio_decoder_read(float*)`；FLAC 用 `drflac_read_pcm_frames_s32()` 后 ÷2^31；MP3/OGG 读 int16 后 ÷32768；scratch 4KB（PSRAM） |
| `wav_decoder.h/.c` | `wav_decoder_read(float*)`：8/16/24/32bit 按位宽归一化，float 裁剪 ±1 |
| `mp3_player.c` | PCM 缓冲改 `float[512×2]`（4KB） |
| `audio.c` | `audio_pcm_write(float*)`：EQ → ×增益 → clamp ±1 → ×2^31 → int32；删掉整数快路径 |
| `bt_audio.c` | `bt_audio_write(float*)`：去掉 int16→float，直接喂重采样器 |

实测（2026-11-18）：88.2k/96k 的 FLAC16/24、PCM16/24/32/float32、44.1k 参考
全部正常播放，日志无错误、无爆音；96k 播放 CPU1 ≈26%（亮屏 320 MHz）。
32bit int WAV 的低 8 位按设计不保留（float 尾数 24bit）。

预估 ~200 行（多数是逐样本转换循环）。

**注意**：
- `AUDIO_S32_SCALE`（`audio.c:93`）已经是 `2^31`，浮点路径不用大改。
- `wav_decoder.c:358-364` 的 8bit 路径要顺手改对（`((p[0]-128)<<8)` → `<<24`），否则 8bit WAV 会变小 256 倍。
- 内存：PCM 缓冲 2KB→4KB；I2S DMA 不变；FLAC 解码内部缓冲不变。
- 蓝牙：`bt_audio` 输入改 int32 后，SBC 仍是 16bit 输出，链路上多一次 int32→float 归一化，
  CPU 可忽略；**不要**把 int32 直接塞进 `xRingbuffer`（那是 int16）。

### 阶段 3：蓝牙 / UI / 性能（可独立跟进）

3.1 **蓝牙**：无需代码改动，但需实测 88.2/96 源 + 蓝牙耳机时重采样器初始化与 CPU；
若 `resampler_init` 对 L=320 分配失败（PSRAM 紧张），再考虑把系数表改成分段计算或复用。
3.2 **UI（可选）**：播放页/详情页显示 `96 kHz / 24 bit`。数据源用播放时解码器返回值
（`audio_decoder_sample_rate` + 新增 `audio_decoder_bit_depth`：WAV 取 `wav_decoder` 的 `bits`、
FLAC 取 `drflac->bitsPerSample`、MP3/OGG 记 16），**不要**扫描时读文件头（拖慢开机扫描）。
列表页若也要显示，需要扩展 `.npd` 格式并同步上位机扫描工具，成本高，建议不做。
3.3 **性能（已实现动态息屏频率，2026-11-18）**：
- FLAC 96k 解码量是 44.1k 的 2.18 倍（24bit 略慢于 16bit）。实测息屏 80 MHz 下播放
  96k FLAC24，Core1 占用 ≈98%（接近满载）；开 10 段 EQ 后用户反馈息屏卡顿。
- 修复：`power_service` 的息屏频率改为**提升式**——基础 80 MHz；蓝牙音频或
  采样率 >48k 的播放**任一成立**即 160 MHz（两条同时成立仍 160，实测够用）。
  守护任务每秒核对采样率；mp3_player 在 `audio_pcm_start()` 后调
  `power_service_refresh_freq()`，切歌/暂停恢复时**立即**调频（实测 8~12 ms 完成），
  避免「低切高」开头最多 1 秒跑在旧低频上。播放中切频已实测无音频影响。
- 实测（2026-11-18 用户验收）：蓝牙 + 10 段 EQ + 96k FLAC24 + 息屏 160 MHz，
  Core1 ≈79~80%，听感/帧率正常；88.2k FLAC24 息屏 160 MHz ≈49~55%；
  96k WAV（无解码）≈66%。
- 蓝牙 ringbuf 修复（两轮，2026-11-18）：
  ① 先加 `s_streaming` 检查（暂停/切歌过渡期不写），但实测导致**点开歌曲跳过
     开头**（新歌 start 前数据被整块丢弃；WAV 这类解码快的格式跳得更多）；
  ② 改为**预填充**：不检查 streaming，ringbuf 从 96KB 加大到 **192KB**
     （≈1.1s@44.1k），新歌开头先写入、A2DP start 后立即消费；满时等待从
     100ms 提到 **300ms** 再丢弃。切歌/点开不再跳开头，100s 实测无
     `ringbuf full`。代价：等待在 s_lock 内，极端场景切歌/暂停最多晚 300ms 进入。
- WAV 96k 无需解码，CPU 低得多。
- I2S DMA 8×511 帧：44.1k 时 ~93 ms，96k 时 **~42.6 ms**；PCM 块 512 帧 = 11.6 ms@44.1k → **5.3 ms@96k**。
  余量变小但仍够；若真机出现 underrun（卡顿/爆音），优先加 `I2S_DMA_DESC_NUM`（8→12/16），
  **不要**加 `I2S_DMA_FRAME_NUM`（511 是 4092 B/描述符上限）。
- WAV 96k/32bit float 的 SD 读取约 768 KB/s，4-bit SDMMC 余量充足；FAT32 簇大小不影响顺序读。
- 功耗：DAC 96k 的电流略高于 48k，电池续航影响需实测（`power_service` 无采样率相关逻辑）。

---

## 5. 真机验收清单（用 §1 素材）

| # | 用例 | 通过标准 |
|---|---|---|
| 1 | 96k PCM16 / PCM24 / FLAC16 / FLAC24 | 出声、时长 30.0s、进度条走完、无爆音 |
| 2 | 88.2k 同上一组 | 同上；重点听音高（与 44.1k 原版 A/B，或用频谱工具测基频） |
| 3 | 32bit int / 32bit float WAV | 出声、无削波/噪声（阶段 2 后验证低位精度） |
| 4 | 44.1k ↔ 96k 切歌、暂停/恢复、seek | 无「咔哒」、无卡顿、进度正确 |
| 5 | 96k 播放中息屏/亮屏 | 恢复后继续正常；息屏频率已按采样率自动升到 160 MHz（+蓝牙 240 MHz） |
| 6 | 96k + EQ 10 段 + 蓝牙耳机 | 不卡顿；息屏 160 MHz，实测 Core1 ≈79~80% |
| 7 | 96k 播放中拔插 SD/关机 | 无 crash；重启后曲库正常 |
| 8 | 原生 24/96 素材（后续补） | 与 44.1k 版 A/B 听感差异可辨（高频细节） |

---

## 6. 风险与未决问题

1. **88.2k 在 24.576 MHz 下的实测指标**：手册允许，但滤波器指标测试条件是整数倍 Fs；
   非整数比（278.64）是否影响 THD+N/抖动需要真机测（对比 44.1k 基线）。
2. **I2S 采样率精度**：XTAL 40 MHz + `mclk_multiple=128` 的分频误差 <0.03%（<0.5 音分），
   实测 88.2k 音高正常。若以后要更高精度，需要改 IDF 的 S31 `CLK_LL_APLL_MIN_HZ`
   或自己配 APLL，不建议（见 §3.4 的 APLL /2 坑）。
3. **32bit FLAC**：ffmpeg 的 flac 编码器最高只到 24bit，没生成 32bit FLAC 素材；
   dr_flac 支持 bps 4–32，但需单独找/造 32bit FLAC 验证（可用 `flac --lax -b 32` 工具链）。
4. **位深验证素材不足**：除 Eastshade 外都是 16bit 升位；真正的 24/96 原生素材建议后续补。
5. **UI 显示**：不显示格式时用户无法区分高解析曲目；是否值得扩展 `.npd` 需产品决策。
6. **蓝牙 L/M 系数**：96→44.1 的 L=320，系数 40 KB PSRAM；若同时开 OGG arena（1 MB）等，
   需确认 PSRAM 余量。

---

## 7. 参考

- 手册：`tempdir/CS43131_DS1155F2.pdf`
  - p.114 §7.1.7 Serial Port Sample Rate（`0x01000B` 完整编码表，本文 §2.4）
  - p.114 §7.1.6 System Clocking Control（`0x010006`，MCLK_INT/MCLK_SRC_SEL）
  - p.43 Table 4-3 MCLK Source Restrictions
  - p.19–20 Table 3-9（Single/Double/Quad-Speed 滤波器定义）
  - p.114 §7.1.8 Serial Port Sample Bit Size（`0x01000C`，32bit slot）
- 代码：
  - `main/core/hardware/audio/cs43131.c:78-81, 420-448`（ASP_SPRATE）
  - `main/core/hardware/audio/mp3_player.c:92-104`（白名单）
  - `main/core/hardware/audio/audio.c:211-286`（切采样率 + 白名单）、`288-347`（int16→int32 左对齐）
  - `main/core/hardware/audio/audio.h:26-31`（`audio_fs_t`）
  - `main/core/audio_decoders/audio_decoder.c:285-326`（统一 int16 输出）
  - `main/core/audio_decoders/wav_decoder.c:344-381`（24/32/float 截断）
  - `main/core/hardware/audio/eq.c:43-70, 354-384`（任意 fs 系数）
  - `main/core/hardware/audio/bt_audio.c:100-193`（重采样源/目标 fs）
  - `main/core/utils/power_service.c:45-60, 165-205`（息屏频率叠加与每秒核对）
- 现有文档：`MULTI_FORMAT_AUDIO.md`（解码层与 WAV）、`BLUETOOTH_AUDIO.md`（重采样）、
  `CS43131_FILTER_OPTIONS.md`（Double-Speed 与滤波器）、`reference_docs/hardware_v1.md`（晶振/引脚）
