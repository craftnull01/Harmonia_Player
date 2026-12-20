# 播放解码迁移到 esp_audio_codec 的可行性调研（2026-11-24）

> **仅调研，未改任何播放代码。** 相关背景：2026-11-24 A2DP 收发已迁到
> `espressif/esp_audio_codec` 2.6.2（SBC 编解码），本文评估**播放器本地文件解码**
> 是否也值得迁到同一个组件。
>
> 依据：组件 2.6.2 的解码头文件、`lib/esp32s31/libesp_audio_codec.a` /
> `libesp_audio_simple_dec.a` 的符号表与对象体积、组件 README/Kconfig、以及本项目
> 现有解码链（`MULTI_FORMAT_AUDIO.md`、`AAC_M4A.md`、`audio_decoder.c`）。
>
> ℹ 2026-11-27 起分发器已换成 `audio_codec_registry.[ch]`（静态注册表 + 包装层，
> 见 `MULTI_FORMAT_AUDIO.md` §3）；本文其余结论（不建议全量迁移、AAC 单独换组件
> 的收益/风险）不受影响。

---

## 1. 结论（TL;DR）

| 方案 | 结论 |
|---|---|
| **全量迁移**（MP3/FLAC/OGG/WAV/AAC 都换组件） | **不建议**。技术上可行，但组件**没有 MP3 / FLAC 的帧解析器**，`esp_audio_simple_dec` 实际只注册了 WAV/M4A/TS/OGG；等于要自己重写 minimp3-ex / dr_flac 的流层（帧同步、时长、seek），工作量 1~2 周、收益只是"统一 API"。 |
| **只换 AAC（m4a / .aac）** | **值得做，推荐**。我们的 `mp4_demux.c` / `adts_parser.c` 已经负责容器解析、帧提取、精确时长与 seek，只把 Helix 换成 `esp_aac_dec` 即可；收益是 **HE-AAC / HE-AACv2（SBR/PS）、88.2/96k、22.05k 等当前会被拒的格式**，并去掉 Helix 的 RPSL/RCSL 许可证例外。 |
| **OGG / WAV / MP3 / FLAC** | **保持现状**。现库成熟、开源可审计、已踩完坑；组件这几项没有明确收益，反而要补解析/seek。 |

---

## 2. 组件能力（2.6.2，实测头文件 + 符号表）

### 2.1 解码器（`libesp_audio_codec.a`）

| 格式 | 组件内实现 | 采样率 | 位深 | 备注 |
|---|---|---|---|---|
| AAC | `esp_aac_dec` + AAC-LC 核心 + **SBR/PS**（`calc_sbr_*`、`ps_*`、`huffdecode`…） | 8k~96k（含 88.2/96k） | 16bit | 支持 ADTS 与裸帧（`no_adts_header`），**支持 HE-AAC / HE-AACv2** |
| MP3 | `esp_mp3_dec` = PacketVideo `pvmp3_*`（约 45KB text） | 标准 8~48k | 16bit | **只有帧解码器** |
| FLAC | `esp_flac_dec` + 内置 **libFLAC**（`FLAC__*`） | 8k~192k | 16/24/32bit | **只有帧解码器** |
| Vorbis | `esp_vorbis_dec` + 内置 **libvorbis（float）+ vorbisfile** | ≤48k | 16bit | 需应用**提供 info/setup 头**；不支持 >48k |
| WAV | 在 `libesp_audio_simple_dec.a`（`wav_parser` / `wav_dec`） | all | 16bit（PCM） | float32 / EXTENSIBLE 支持**未确认** |
| 其它 | Opus/CELT、AMR-NB/WB、ADPCM、G711、G722、ALAC、LC3 | — | — | 本项目用不到 |

### 2.2 简单解码器（`libesp_audio_simple_dec.a`）—— 关键事实

- 头文件 `esp_audio_simple_dec.h` 的枚举里**列了** MP3/FLAC/OGG/AAC…，但
  `simple_decoder_reg.c` 的默认注册**只有 4 个**：
  `CONFIG_AUDIO_SIMPLE_DEC_WAV_SUPPORT` / `M4A` / `TS` / `OGG`。
- 符号表也印证：库里只有 `esp_wav_dec_register` / `esp_m4a_dec_register` /
  `esp_ts_dec_register` / `esp_ogg_dec_register`；**没有**
  `esp_mp3_dec_parse_frame` / `esp_flac_dec_parse_frame` 之类符号。
- 结论：**`esp_audio_simple_dec_open(MP3/FLAC)` 会返回 `NOT_SUPPORT`**；
  组件里 MP3/FLAC 只能当"整帧解码器"用，帧同步要应用自己做。
- `esp_audio_simple_dec_reset()` 的文档明确：**非 frame 模式 reset 后必须
  "从流的开头"重新开始**（m4a/ogg/wav 这类有容器的格式）。也就是说
  **用 parser 模式做不了任意位置 seek**；要 seek 只能用 frame 模式，而 frame
  模式又要自己解析容器/帧。

### 2.3 组件形态与许可

- 只有**预编译静态库**（S31：`libesp_audio_codec.a` 3.6MB、`libesp_audio_simple_dec.a` 131KB；
  静态链接按需拉取对象）。
- 许可 = **Espressif Modified MIT**：仅限与 Espressif 产品一起使用；对非 Espressif
  产品再分发（含二进制）被禁止；**源码不开放**（无法审计/自行修）。

---

## 3. 与现有解码链逐项对比

| 格式 | 现在（`audio_decoder.c` 分发） | 组件能提供 | 迁移后的变化 |
|---|---|---|---|
| MP3 | minimp3 `mp3dec_ex` + `MP3D_DO_NOT_SCAN/SEEK_TO_SAMPLE`：流式、Xing/VBR 时长、按样本 seek、坏帧容忍 | 只有 `esp_mp3_dec`（帧解码） | **要自己写**帧同步、ID3 跳过、Xing/VBRI、VBR 时长、CBR/VBR seek；否则进度条/续播全废 |
| FLAC | dr_flac：流式、24bit→float、`drflac_seek_to_pcm_frame` | 只有 `esp_flac_dec`（帧解码，libFLAC，支持 24/32bit） | 同样**要自己写** STREAMINFO、帧同步、seek |
| OGG | Tremor 定点 + 1MB PSRAM arena、`OV_HOLE` 容忍、`ov_pcm_seek` | simple_dec 的 OGG parser + libvorbis(float) | 需要重新验证内存/CPU；**组件 Vorbis ≤48k**，88.2/96k Vorbis 会退化；OGG 的 `reset=NULL` |
| WAV | 自研：PCM 8/16/24/32 + IEEE float32 + EXTENSIBLE，缺省长度/RF64 兜底 | simple_dec 的 WAV parser/dec | **float/extensible 是否支持未确认**；我们已踩过的"data 长度写 0"等细节要重新验 |
| AAC | Helix AAC-LC（32/44.1/48k，单/双声道，16bit） | `esp_aac_dec`：LC + **HE-AAC/HEv2**，8–96k，单/双声道，16bit | **纯升级**；容器/时长/seek 仍用我们自己的 mp4_demux/adts_parser |

### 3.1 现有解码相关体积（debug，`idfc size --detailed`）

| 模块 | 大小 |
|---|---|
| dr_flac_impl（代码+rodata） | 57,276 |
| minimp3_impl | 16,828 |
| libtremor | 34,104（+ libogg 4,112） |
| libhelix-aac | 20,620 |
| 自研 wav/aac/mp4/adts 封装 | 2,146 + 1,722 + 8,586 + 3,102 |
| **合计** | **≈148KB** |

全量替换的组件侧粗估：MP3 ~45KB、AAC（LC+SBR+PS）~50~70KB、FLAC（libFLAC）~60~80KB、
Vorbis（float+codebook）~40~60KB、simple_dec 解析器 ~20KB —— **同量级或再大
50~100KB**（factory 4MB 目前余 19%，体积不是硬阻塞，但也没有收益）。

---

## 4. 为什么"全量迁移"不划算（四个硬点）

1. **MP3/FLAC 没有解析器**（§2.2）。这是决定性的：组件宣传"simple decoder 支持
   MP3/FLAC"，但 2.6.2 实际没注册；要么等上游补，要么自己写流层。
2. **seek 必须重写**。播放器每个格式都要 seek（进度条拖动 + 开机"记住播放位置"，
   见 `player_controller.c` 的 `CMD_SEEK` 与恢复逻辑）。而组件明确：
   parser 模式 reset 后只能从头开始；frame 模式又要求应用自己切帧。
3. **会丢掉现有已踩平的健壮性细节**：MP3 无 Xing 时的 CBR 时长估算、OGG
   `OV_HOLE` 跳过、WAV `data` 长度缺失兜底、FLAC 24bit→float 归一化、AAC 残帧、
   OGG 的 PSRAM 专用 arena（避免吃光内部 DMA 池）。
4. **预编译 + 非 OSI 许可**。对本项目"固件源码开放、鼓励自行修改"的定位是减分项；
   现在除 Helix 外都是 CC0/0BSD/BSD 可审计源码。

---

## 5. 推荐方案：只把 AAC 换成 `esp_aac_dec`

### 5.1 为什么这条路是干净的

- 我们**已经有** `mp4_demux.c`（esds→ASC、stbl sample 表、covr 封面、精确时长）
  和 `adts_parser.c`（帧计数、重同步 seek），它们负责"容器 + 帧 + 时长 + seek"；
  `esp_aac_dec` 只负责"一帧裸 AAC → PCM"，正好互补。
- m4a：`no_adts_header = true` + ASC 里的 `sample_rate/channel`；`.aac`：ADTS 直接喂。
- 现有 `aac_decoder.c` 的"1024 帧残帧缓冲"机制可以保留，改成按
  `decoded_size` 通用分块即可（HE-AAC 的 SBR 会让一帧输出 **2048** 帧，翻倍）。

### 5.2 收益

1. **格式覆盖**：HE-AAC / HE-AACv2（SBR/PS）、22.05k/24k/16k/12k/11.025k/8k、
   88.2/96k AAC —— 现在这些一律"格式不支持"跳过（见 `MULTI_FORMAT_AUDIO.md` §2）。
2. **许可证**：去掉 Helix 的 RPSL/RCSL（本项目唯一的非标准开源许可例外），
   变成与 A2DP 同一个 Espressif 组件（版本已钉死 2.6.2）。
3. **代码更少**：可以删除 `components/libhelix-aac/` 与 `aac_decoder.c` 里的
   Helix 胶水（保留 mp4/adts 解析）。

### 5.3 代价与风险

- **Flash +25~40KB**（`aac_rom` 23KB + SBR/PS 对象 + wrapper；删掉 Helix 20.6KB 后
  净增约 5~20KB）。
- **内部 RAM**：组件用 libc `malloc`；本工程 `CONFIG_SPIRAM_USE_MALLOC=y` +
  `SPIRAM_MALLOC_ALWAYSINTERNAL=16384`，>16KB 的分配会进 PSRAM，但 AAC 解码器
  实例仍在内部 RAM（量级需实测）。内世界/播放世界内部 RAM 都紧张，必须先量。
- **HE-AAC 采样率翻倍**：SBR 输出率 = 核心率 ×2（如 22.05k 核心 → 44.1k 输出）。
  `mp3_player` 在打开时读 `sample_rate`，需要在"第一帧解码后"用
  `esp_audio_dec_get_info()` 校正，否则 I2S 速率会错。
- **`CONFIG_AUDIO_DECODER_AAC_SUPPORT`**：A2DP 迁移时把它关成了 n（只留 SBC），
  要用 AAC 解码得重新打开（或显式 `esp_aac_dec_register`/直接用 `esp_aac_dec_open`）。
- **16bit 输出**：与 Helix 相同，不丢现有能力。

### 5.4 真机验证清单（若实施）

- AAC-LC：32 / 44.1 / 48k，m4a + ADTS；封面/时长/续播 seek 与现在逐项一致
- HE-AAC（SBR）与 HE-AACv2（PS）：确认采样率翻倍被正确处理、无爆音
- 22.05k / 96k 文件：现在会跳过，迁移后应能播
- 坏帧/伪装扩展名：仍要"报错跳过，绝不输出满幅 PCM"（现有 Helix 的教训）
- 内存：`MEM: stk:`/`MEM:` 对比迁移前后（内部 RAM、最大连续块）
- CPU：`cpu1%` 与 fps 对比（HE-AAC 的 SBR 比 LC 贵）

---

## 6. 如果坚持全量迁移：工作量拆解

| 工作项 | 说明 | 估计 |
|---|---|---|
| MP3 流层 | 帧同步/ID3 跳过/Xing·VBRI/VBR 时长/CBR+VBR seek | 2~3 天 |
| FLAC 流层 | STREAMINFO/帧头 CRC/帧定位/seek | 2~3 天 |
| OGG | 建议保留 Tremor（组件 Vorbis ≤48k 且 reset=NULL） | — |
| WAV | 确认 float32/EXTENSIBLE；否则保留自研 | 0.5 天 |
| AAC | 见 §5 | 0.5~1 天 |
| 回归 | 时长/进度/续播/切歌/坏曲/高解析/内存/CPU | 2~3 天 |
| **合计** | | **约 1~2 周**，收益仅为"统一 API" |

---

## 7. 建议

1. **不上全量迁移**。当前解码链（minimp3 / dr_flac / Tremor / 自研 WAV / Helix）
   已经过 5000+ 首与高解析/多格式实测，迁到预编译库没有功能收益，反而要补
   MP3/FLAC 的流层与 seek。
2. **若要动，只做 AAC**：先量内部 RAM 与 CPU，再按 §5.4 验证；收益（HE-AAC、
   高采样率 AAC、去掉 RPSL 例外）是实打实的，改动面也小（容器/时长/seek 不动）。
3. **长期看**，如果上游 `esp_audio_codec` 补上 MP3/FLAC 的 simple_dec 解析器，
   再重新评估全量迁移的成本——那时才真正"一条 API 统一全部格式"。

---

## 8. 备注：与 A2DP 迁移的区别

A2DP 之所以必须用这个组件，是因为 IDF 6.1 的内置 SBC codec 在 external codec
模式下不编译，**没有替代品**；而本地播放解码器都是现成的开源实现，迁移是
"可选项"而非"必需项"。两者的决策依据完全不同，不要因为已经引入该组件就顺手全迁。
