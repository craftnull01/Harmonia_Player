# AAC_M4A — m4a / aac（AAC-LC）播放支持

> 2026-11：FakePodNano Pro（S31）在既有 MP3/FLAC/OGG/WAV 之上新增 `.m4a`（MP4 容器 + AAC-LC）与 `.aac`（ADTS 裸流）播放。本文记录实现结构、许可证、关键设计（残帧/seek/坏曲/内存）与真机验证清单。

## 1. 范围

- **做**：有损 AAC-LC（Audio Object Type = 2），32/44.1/48kHz，单/双声道；m4a 内嵌 JPEG 封面（covr）。
- **不做**：ALAC、Opus、HE-AAC（SBR/PS）、MAIN/SSR/LTP、22.05/96kHz。
- 遇到不支持/损坏内容：打开或读取时明确报错跳过，**绝不输出满幅 PCM**（对照 `MULTI_FORMAT_AUDIO.md §4.1` 的 WAV 尾部噪声事故）。

## 2. 分层与文件

```
audio_codec_registry.c  门面 + 静态注册表 + AAC 包装层：扩展名 → ops，int16 → float32
  └─ aac_decoder.c     会话：打开/读取/seek/关闭、1024→512 残帧、PSRAM 归属
       ├─ mp4_demux.c  ISO BMFF box 遍历、esds→ASC、stbl sample 表、covr
       ├─ adts_parser.c ADTS 同步/帧计数、比例 seek 重同步
       └─ components/libhelix-aac/  vendored 定点 AAC-LC 解码器
```

新增源文件：`aac_decoder.h/.c`、`mp4_demux.h/.c`、`adts_parser.h/.c`；
新增组件：`components/libhelix-aac/`；新增 Kconfig：`CONFIG_AUDIO_ENABLE_AAC`（默认 y）。

## 3. 许可证（必须知晓）

- `components/libhelix-aac/` 的 C 源码来自 `https://gitee.com/open-vela/external_libhelix-aac`（dev），
  每个文件的 **RealNetworks RPSL/RCSL 版权头原样保留**。
- 许可全文 `LICENSE.RPSL` 取自 `https://github.com/Microchip-MPLAB-Harmony/helix_mp3/blob/master/fixpnt/RPSL.txt`
  （RealNetworks Public Source License Version 1.0, 2002-10-28）。
- **本组件为 RPSL-1.0 / RCSL-1.0 双许可，不是 Apache-2.0**；项目主体 MIT 不覆盖该目录，
  作为许可证例外处理。商业分发与 AAC 专利授权需分发方自行评估。
- AOSP 官方项目列表中不存在 `external/libhelix-aac`（只有 `external/aac`=Fraunhofer FDK 与
  `external/libxaac`），架构文档早期"AOSP Helix = Apache-2.0"的假设不成立，已按真实许可入库。

## 4. 关键设计

### 4.1 残帧缓冲（最容易出错）

Helix `AACDecode()` 每次输出 **1024 帧 × channels**，播放任务每次只要 **512 帧**。
`aac_decoder.c` 常驻 `pcm_full`（1024×2×2 = 4KB，PSRAM）+ `full_pos` 游标：

```
read(512): 先吐 full_pos..full_frames（第一次 512），不足再解下一帧补满。
EOF/错误：先吐完已有残帧，再返回 0 / -1。
AACDecode 返回非 0：不写 pcm_full、不推进游标，本次已吐出的合法帧照常返回。
```

seek 后必须 `AACFlushCodec()` 并清 `full_frames/full_pos`，否则旧位置的残帧会错位播放。

### 4.2 采样率与声道

- ASC：`audioObjectType==2` 才放行；`samplingFrequencyIndex`（或显式 24bit 频率）只接受 32/44.1/48k；
  `channelConfiguration` 只接受 1/2。
- ADTS：同步字 0xFFF + layer==0 + profile==1（LC）+ 每帧 1 个 raw block + 采样率索引 3/4/5 + 声道 1/2。
- 播放任务 `mp3_player.c:94-103` 的白名单与单声道复制链保持不变，对新格式天然生效。

> ⚠ **ADTS 前置 ID3v2 标签（2026-11-20 踩坑）**：带内嵌封面的 `.aac` 惯例上会在文件头
> 前置一个 ID3v2 标签，800×800 JPEG 封面就能让标签超过 150KB，**远超打开时 64KB 的
> ADTS 同步扫描窗**——最初实现直接从头扫同步字，这类文件必然报"未找到有效 ADTS 帧头"
> （真机现象就是"无法播放"，而标签只有 19KB 的同类文件正常）。
> 现在 `adts_open()` 会先按标签头的 syncsafe 尺寸精确跳过 ID3v2（支持多个连续标签、
> 带 footer 的 2.4），再从标签末尾开始扫 ADTS；`first_frame_offset` 含标签长度，
> 帧计数与 seek 都从它算起。测试样本见 `tempdir/aac-cover-media/11_*.aac`。

### 4.3 seek

- m4a：`stts` 逐项累加 `(sample_count, sample_delta)` 把秒换成 sample index，再按
  `stsc/stco/co64/stsz` 精确定位 chunk 内 sample；`total_frames = sample_count × 1024`。
- ADTS：打开时全文件只读 7 字节头逐帧数出 `frames_total`（精确时长）；seek 按
  `target_frame / frames_total` 估算字节偏移，再从落点向后重同步，**最多 64 帧 / 64KB**，
  误差 ≤ 1 帧（≈23ms）。重同步失败保持原游标不变。

### 4.4 内存归属

| 对象 | 大小 | 归属 |
|---|---|---|
| Helix 状态 arena | 32KB（实测占用约 20.7KB） | PSRAM，`AACInitDecoderPre()` carving |
| 残帧 `pcm_full` | 4KB | PSRAM |
| 单帧原始 AAC | 8KB | PSRAM |
| stdio IO 缓冲 | 16KB | PSRAM（`setvbuf`） |
| MP4 stsz/stco/co64/stts/stsc/ASC | 按 sample 数精确分配 | PSRAM |
| ADTS 同步扫描前缀 | ≤ 64KB（临时） | PSRAM，用完即释放 |

⚠ Helix 用 `AACInitDecoderPre()` 而不是 `AACInitDecoder()`；关闭时**不调用 `AACFreeDecoder()`**，
否则 `FreeBuffers()` 会 `free()` 掉 arena 内部指针（非法释放）。分配失败一律返回明确错误，不降级到内部 RAM。

### 4.5 封面与缓存

- `cover_art.c` 的 `ca_mp4_find()` 解析 `moov/udta/meta/ilst/covr/data`，只认 JPEG 魔数；
  PNG covr 打一行日志后回退。回退链 `.npd → 内嵌 → 同目录 → 默认图` 不变。
- `playlist_builder.c` 的 `is_audio_file()` 与分发层扩展名集合一致；`playlist_store.c`
  的 `PLAYLIST_STORE_VERSION` 由 v4 升到 **v5**（PLST 布局不变），旧缓存自动重扫一次。

## 5. 构建与裁剪

- 根 `CMakeLists.txt` 的 `COMPONENTS` 白名单加 `libhelix-aac`；
  `main/CMakeLists.txt` 的 `MAIN_SRCS_PLAYER` 在 `CONFIG_AUDIO_ENABLE_AAC=y` 时追加三个 C 文件。
- 组件固定 `-O2 -fno-strict-aliasing -w -DCONFIG_LIB_HELIX_AAC_PNS=1`（PNS 是 AAC-LC 工具，
  `pns.c` 的实现由该宏保护）。SBR 源码已入库但不编译。
- 关闭 `CONFIG_AUDIO_ENABLE_AAC`：组件注册为空、三个源文件不编译、分发/扫描/封面对应分支一起裁掉，
  `.m4a/.aac` 按"不支持格式"处理，便于一键回退。
- **合入本仓库时的适配（2026-11-20；2026-11-27 起改由注册表包装层完成）**：本仓库的解码层
  直出 **float32**，而 Helix 是定点解码器、`aac_decoder_read()` 输出 `int16_t`。因此
  `audio_codec_registry.c` 的 AAC 包装层用 512 帧 int16 scratch 接住 Helix 输出，再统一
  `× 1/32768` 缩放到 float32（与 MP3/OGG 同一条归一化路径，残帧逻辑仍留在 `aac_decoder.c` 内部）。
- 许可证合规：RPSL 2.1(e) 要求二进制分发的"about"处放 Exhibit A 的 Object Code Notice，
  已在 设置 → 关于 →「第三方组件」的 `libhelix-aac` 条目里给出（见 `OPEN_SOURCE_LICENSES.md`）。

## 6. 真机验证清单（QA）

1. ffmpeg 生成 32/44.1/48k × 单/双声道 `.m4a` 与 `.aac`，播放出声、时长/进度正确；
2. 连续 seek 到 0 / 中间 / 末尾；m4a 应精确到 sample，ADTS 误差 ≤ 1 帧；
3. 逐 512 帧读取不丢不重：播完无明显停顿/重复音；结尾自然停止无满幅噪声；
4. 坏曲：HE-AAC（AOT=5/29）、22.05kHz、截断帧、伪装成 `.m4a` 的 MP3 → 明确报错跳过，
   下一首正常播放；
5. 内嵌 JPEG 封面 m4a 正常显示；PNG covr 回退到默认图；`.npd` 优先级不变；
6. 开机 pldata v4→v5 只重扫一次，之后重启不再重扫；新增/删除 m4a 触发指纹重扫；
7. 息屏 80MHz 播放无爆音、无 `allocate_dma_buf` 失败、无 I2S 欠载；
8. `MEM: stk:` 观察 `mp3_play`（80KB）高水位与 heap/PSRAM 稳定（打印值是**剩余**字节）；
9. EQ 开/关、回放增益非 1.0、循环/随机/记忆播放、MP3/FLAC/OGG/WAV 回归。

> 当前状态（2026-11-20 合入本仓库后）：已在 `player.debug` 上**编译通过**
> （`FakePodNanoNightPlayer.bin` 2.60MB，factory 分区余 35%），并完成 float32 接口适配
> 与 About 页许可证/贡献者登记；**真机已实测通过**（见 §6.1）。

### 6.1 真机实测记录（2026-11-20，测试卡 5 个样本）

| 样本 | 结果 |
|---|---|
| `02_aac48_stereo.m4a` 48k 立体声 | ✅ `MP4 48000Hz 2ch AOT=2, 961536 frames`，出声正常 |
| `01_aac44_stereo_cover.m4a` 44.1k 立体声 + covr 封面 | ✅ 音频正常；`cover_art: embedded cover: MP4 covr JPEG (179045 B)` |
| `03_aac32_mono.m4a` 32k 单声道 | ✅ `MP4 32000Hz 1ch AOT=2, 481280 frames`，单声道复制正常 |
| `04_adts44.aac` ADTS 裸流 | ✅ `ADTS 44100Hz 2ch AOT=2, 662528 frames` |
| `05_fake_mp3.m4a`（MP3 改后缀） | ✅ 按预期拒绝：`open decoder failed ... (MP4 box 头损坏)`，下一首正常 |
| MP3 / FLAC / OGG 回归 | ✅ 同一张卡上照常播放（含 88.2k FLAC） |
| 关于页 | ✅ `contributors dialog created (3 people)`、`license dialog created (15 open-source items)`、`license detail built: libhelix-aac` |

> ⚠ **封面格式限制**：covr 里的 JPEG 要和目录封面一样能被设备 JPEG 解码器接受
> （常见 4:2:0/4:2:2/4:4:4）。实测一张采样因子不标准的 `folder.jpg`
> （PIL `get_sampling()` 返回 -1）在详情里报
> `jpeg.decoder: Sampling factor cannot be recognized` 并回退默认封面——
> 这是既有封面链路的限制，与 MP4 解析无关；换成标准 JPEG 即可正常显示。

## 7. 合入记录（2026-11-20）

- 来源：leosongyyy fork（`https://github.com/leosongyyy/night-player-fake-pod-nano`）的
  `67ffaf9` 提交里**只取 AAC/M4A 部分**；同一提交里的卡带（cassette）七模块皮肤与字体素材
  未取（该 fork 自己在 `197fc37` 又整体删掉了它）。
- 与上游 master 的 11 个提交做三方合并：AAC 相关文件全部无文本冲突，唯一需要改代码的是
  §5 的 float32 适配；AAC 代码与 WAV/OGG/MP3 的解码路径互不影响。
- 未取 `dependencies.lock`（那只是 fork 本机 IDF 6.1.1 的版本记录，本项目仍用 6.1.0）。
- 「关于」页同步登记：贡献者列表加 `leosongyyy`（AI 协作 WorkBuddy），
  第三方组件加 `libhelix-aac`（RPSL Object Code Notice）。
