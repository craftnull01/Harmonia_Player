# A2DP Sink 周期性爆音：调查经过与 44.1 kHz 锁定（2026-11-24）

> ⚠ **本文 §1~§7 记录的是"内置 SBC 解码 + IDF 补丁 + 默认 44100"的过渡方案
> （已不再使用）。2026-11-24 已改为 external codec + 应用层编解码，收发双向
> 重写、IDF 本体补丁删除，见文末 **§8（方案分析）/ §9（落地实现）**。**

里世界「蓝牙接收」（A2DP Sink）从实现起就有一个顽固缺陷：**播放时每秒出现几簇爆音，每簇含五六声短促的"咔"**。数据链路看起来一切正常，同板跑其它固件（JukeDial / Ctyx 系）却没有这个问题。本文记录完整排查过程、最终根因与修复，避免以后重复走弯路。

> 相关文档：`INNER_WORLD_DAC.md`（里世界 DAC 模式总览）、`BLUETOOTH_AUDIO.md`（表世界 A2DP Source）。

---

## 1. 现象与关键特征

| 观察 | 说明 |
|---|---|
| 每秒几簇、每簇 5~6 声 | 不是连续噪声，是周期性欠载的形状 |
| **手机音量调到 0 时完全没有爆音** | 爆音被 DAC 音量衰减 → 位于数字域（DAC 音量之前），不是模拟/RF 干扰 |
| 爆音幅度跟随音量 | 同上 |
| 同板其它固件正常 | 硬件、天线、手机、链路都没问题，问题在固件 |
| 表世界播 44.1k / 48k 本地文件均正常 | I2S、CS43131、48k 配置本身没问题 |

这四条把范围压到：**"只存在于里世界蓝牙接收模式"的数字通路**。

---

## 2. 逐层排除（按实际顺序）

排查的核心手段是在链路上埋**同尺度的 PCM 完整性检测**：按声道比较相邻样本跳变，统计每秒最大值（`jmax`）和超过 20000 的次数（`jbig`）；在环形缓冲**入口**（A2DP 数据回调）和**出口**（播放任务取出后、写 I2S 前）各放一份，两者对比即可判断数据是否在搬运途中被破坏。

### 2.1 蓝牙链路 / SBC 解码 —— 排除

入口 `jbig = 0`、`jmax` 只有几百到几千（正常音乐量级）。若链路丢包或解码错误，会出现 20000+ 的跳变。

### 2.2 环形缓冲水位 —— 发现一个真实缺陷

原先用 `SINK_RB_BYTES - xRingbufferGetCurFreeSize(s_rb)` 算水位，日志恒定显示 `rb 32776`。查 IDF `ringbuf.c` 后确认**这个 API 语义不对**：

```c
/* prvGetCurMaxSizeNoSplit()：返回"当前能写入的最大单个 item 大小"，
   受 wrap 与 xMaxItemSize 夹取，ring 里有多个 item 时显著偏小 */
xFreeSize = (xSize1 > xSize2) ? xSize1 : xSize2;
} else if (xFreeSize > pxRingbuffer->xMaxItemSize) {
    xFreeSize = pxRingbuffer->xMaxItemSize;
}
```

于是**水位被高估**，`primed`（起播预填判断）在水位其实很低时就放行 → 起播时没能把 DMA 灌满。改为自己用原子计数维护（写入回调加、播放任务归还原时减），同时把预填从 16KB 提到 24KB（≈128ms，要能灌满 85ms 的 DMA 还有富余）。

**这一处确实是缺陷，但不是爆音的全部原因** —— 修完后 `rb` 变成真实的 0，爆音依旧。

### 2.3 I2S DMA —— 排除

启动日志确认 `I2S DMA: 8 x 511 frames, total 32704 bytes`（48k/32bit/2ch 下约 85ms），且没有 `silence preload` 失败告警。

播放任务里测量 `audio_pcm_write` 耗时（`wr`）本意是判断 DMA 是否断供：正常应被满 DMA 阻塞约一个包长（20ms）。实测**全是 0ms**——说明 DMA 从没被填满。这个反常数字后来成为根因的引子。

### 2.4 短写校验 —— 补上一个真实隐患（但不是本 bug）

`audio_pcm_write` 原先只检查 `i2s_channel_write` 的返回值，**从不校验 `written`**。IDF 的实现里，通道状态非 RUNNING 或等不到 DMA 空间时会只写一部分并返回 `ESP_OK`，剩余数据被静默丢弃。已改为**循环写满**并统计 `sw`（短写次数）。修复后 `sw` 恒为 0，说明短写不是本次爆音的原因，但这个隐患值得保留修复。

### 2.5 隔离蓝牙数据 —— 关键分水岭

加了一个临时诊断开关（`SINK_TEST_TONE`，默认 0）：蓝牙接收界面里**绕过 A2DP 数据**，由播放任务直接生成 1 kHz 正弦写进 I2S，`audio_pcm_write` → I2S → CS43131 通路与表世界完全一致，唯一区别是蓝牙控制器/协议栈在跑。

**测试音完全干净**。至此可以确定：

- 不是 I2S、不是 DAC、不是板级 RF 干扰（其它固件在同板也正常）
- 问题出在 **A2DP 数据的供给节奏**与本地 I2S 时钟的配合上

### 2.6 供给速率 —— 找到根因

在播放任务里统计每秒累计帧数（`fsum`）和单包帧数范围（`pkt`）：

```
pkt 768..1024, fsum 44672 ～ 44800
```

**本地 I2S 按 48000 帧/秒固定消耗，而 A2DP 实际只送来约 44800 帧/秒（差 6.7%）**，DMA 被持续抽干；包间隔偶尔到 26ms 就直接打穿，形成"每秒几簇"的欠载。

为什么是 44800？SBC 帧固定 128 样本：

- **48 kHz**：一包 20 ms 需要 960 样本 = **7.5 个 SBC 帧**，而一包只能装整数帧 → 手机实际每包发 **7 帧 = 896 样本**，速率 896 × 50 ≈ **44800/s**
- **44.1 kHz**：7 帧对应 **20.3 ms**，供给速率与本地 44100 对齐

这正是 **Ctyx 把 Sink SEP 锁死在 44.1 kHz** 的原因（`Q:\Projects\ESP\Ctyx\main\a2dp_sink_main.c`：`.samp_freq = ESP_A2D_SBC_CIE_SF_44K`）。

---

## 3. 第二个根因：`s_out_fs` 恒为 0

即使把 SEP 锁到 44.1k，日志里 `fs` 仍然恒为 `48000`。追查 `fs` 的来源：

```c
uint32_t fs = s_out_fs != 0 ? s_out_fs : 48000u;   /* 默认值 */
```

而 `s_out_fs` 只在 `ESP_A2D_AUDIO_CFG_EVT` 里赋值。加 `ofs` 字段直接打印 `s_out_fs` 后确认：**它一直是 0**，`audio cfg:` 日志从未出现过——**IDF 6.1 在内置 SBC 解码模式下不会把这个配置事件送到应用**。

所以之前一直是"本地 48k × 手机 44.1k 数据"：就算手机发的是 44.1k，本地也按 48k 播，时钟差 8.8%，DMA 必然被抽干。

**修复：默认值改成 44100**（前提是 SEP 已锁死 44.1k，对端只可能送 44.1k）。

---

## 4. IDF 6.1 的额外障碍：SEP 注册 API 被条件编译

Ctyx 那一行 `esp_a2d_sink_register_stream_endpoint()` 在 **IDF 5.5.4** 里是无条件编译的；IDF 6.1 把它拆进了三层 `#if (BTC_AV_EXT_CODEC == TRUE)`（即 `CONFIG_BT_A2DP_USE_EXTERNAL_CODEC=y` 才生效）。内置解码模式下：

- `btc_av_reg_sep()` / `BTC_AV_SINK_API_REG_SEP_EVT` 不编译 → 应用层注册被静默忽略（返回的 `ESP_OK` 只是"消息投递成功"）
- `btc_av_cb_t.codec_caps` 成员与初始化也被同一条件包着
- `btc_a2dp.c` 在非 external-codec 模式给 `bta_av_co_init()` 传 `NULL`，即使传了 caps 也不会被拷贝

因此只改一处不够。按"先拷贝到项目里跑通"的要求，把改好的文件放进 `patches/bt_a2dp_sink_sep/`，由 `main/CMakeLists.txt` 新增的 **IDF 本体补丁**段在配置阶段幂等回写到 `${IDF_PATH}`：

| 文件 | 改动 |
|---|---|
| `btc_av.c` | `codec_caps` 成员/初始化、`btc_av_codec_cap_get`、`btc_av_reg_sep`、`BTC_AV_SINK_API_REG_SEP_EVT` 去掉 `#if BTC_AV_EXT_CODEC` |
| `bta_av_co.c` | `bta_av_co_sbc_sink_caps.samp_freq` 改为只 `A2D_SBC_IE_SAMP_FREQ_44`（这是手机从 SDP 里读到的真实能力表） |

> ⚠ 这是 **IDF 本体改动**，换 IDF 版本后由 CMake 自动重打；回写失败只告警不致命。与 exFAT 的 `ffconf.h` 改动同属一类，记录在 `AGENTS.md`。

最终把 Sink SEP 改成只声明 `ESP_A2D_SBC_CIE_SF_44K`、`max_bitpool = 250`（同 Ctyx）。

---

## 5. 修复后的验证数据

```
bt_sink: rb 10752/65536, drop 0, under 0, starts 1, fs 44100, ofs 0,
         cb 50, gap 23 ms, vdup 0, jmax 1026, jbig 0, omax 1026, obig 0,
         cfg 0, susp 0, wr 50/11..24, wslow 0, wfast 0, werr 0, sw 0,
         pkt 768..1024, fsum 44800
```

| 指标 | 修复前 | 修复后 | 含义 |
|---|---|---|---|
| `fs` | 48000 | **44100** | I2S 与手机时钟一致 |
| `ofs` | 0 | **0** | cfg 事件确实不送到应用（靠默认值兜底） |
| `rb` | 恒 0 | **7168~11264** | 环里有 40~64ms 积压，不再被抽干 |
| `wr` | `0..0` | **`10..25`** | 写入被满 DMA 阻塞，DMA 真正填满 |
| `jbig/obig` | 0/0 | **0/0** | 数据全程完好 |

**`wr` 从 0 变成 10~25ms 是最有力的证据**：DMA 库存稳定在满水位附近，26ms 的包间隔抖动被吸收，爆音消失。

---

## 6. 日志字段速查（`bt_sink` 每秒一行）

| 字段 | 含义 |
|---|---|
| `rb` | 环形缓冲里未播放字节数（自己精确计数，不是 `xRingbufferGetCurFreeSize`） |
| `drop` | 缓冲满丢弃的帧数 |
| `under` | 50ms 收不到包、补静音的次数 |
| `starts` | I2S 启动次数（重连/换采样率会 +1） |
| `fs` | 实际传给 `audio_pcm_start()` 的采样率 |
| `ofs` | `s_out_fs` 原值（0 = `ESP_A2D_AUDIO_CFG_EVT` 没送到） |
| `cb` / `gap` | 每秒数据回调次数 / 最大包间隔（ms） |
| `vdup` | 值未变的重复音量事件次数（对端重发音量） |
| `jmax/jbig` | **入口**：相邻样本最大跳变 / 超 20000 次数 |
| `omax/obig` | **出口**（从 ring 取出后）：同上，与入口对比可判断搬运是否损坏数据 |
| `cfg` / `susp` | 每秒 codec 重配 / SUSPEND 次数 |
| `wr` | `audio_pcm_write` 调用数 / 最小..最大耗时（ms）；正常应 ≈ 一个包长 |
| `wslow/wfast` | 耗时 > 30ms / < 10ms 的次数（>0 说明 DMA 断供） |
| `sw` | 短写累计（`written < bytes`，正常应 0） |
| `pkt` | 单包 PCM 帧数范围 |
| `fsum` | **每秒累计帧数**（与本地 48000/44100 对比即可判断供给是否足够） |

---

## 7. 待办与风险

- **长期水位漂移**：`fsum` 在 44500~44900，略高于 44100。目前 `rb` 是波动而非单调增长，说明长期基本平衡；若以后出现 `drop` 缓慢增长，需要做一次水位回归（丢少量多余样本，参考 JukeDial `mix_render` 的 `fill > 2 * target` 处理）。
- **`ESP_A2D_AUDIO_CFG_EVT` 不送达**：目前靠"SEP 锁死 44.1k + 默认 44100"兜底。若将来放开采样率（例如支持 48k），必须先解决这个事件的投递（可能要用 external codec 模式），否则采样率会一直取默认值。
- **IDF 本体补丁**：`patches/bt_a2dp_sink_sep/` 是整份文件覆盖，IDF 升级后需要同步上游改动（CMake 会自动重打，但内容以本仓库版本为准）。
- **诊断字段待精简**：`jmax/jbig/omax/obig/wr/sw/pkt/fsum` 是排查期加的，每秒一行日志在 115200 下约 10ms，正式版可只留 `rb/drop/under/fs`。
- **手机端差异**：本机手机需在开发者选项里把采样率设为 44.1 kHz 才会真正按 44.1k 建流（Android 该项通常只在重新建链时生效）。若换到固定 48k 的手机，仍需回到"本地速率补偿"或 external codec 方案。

---

## 8. 后续演进：改用 external codec + 自解码（方案 B）

### 8.1 为什么值得做

当前"只支持 44.1k"是**两层兜底**的结果，不是真的把 SEP 锁死了：

1. `patches/bt_a2dp_sink_sep/` 把 `bta_av_co_sbc_sink_caps` 改成只声明 44K；
2. `fs` 的默认值改成 44100，防止 `s_out_fs` 为 0 时回落到 48k。

而**手机端仍需在开发者选项里手动设成 44.1 kHz** 才会真正按 44.1k 建流。换一台强制 48k 的手机，爆音会重来。要真正掌握协商结果，只能走 IDF 官方推荐的 external codec。

### 8.2 官方意图（IDF 源码原文）

`components/bt/host/bluedroid/Kconfig.in`：

```
config BT_A2DP_USE_EXTERNAL_CODEC
    help
        If enable, user shall register audio codec capability to A2DP and encode/decode
        audio data in application layer. The internal codec in A2DP will be remove in
        the future, it is recommend to use external codec for new design.
```

`api/include/api/esp_a2dp_api.h` 里 `esp_a2d_sink_register_audio_data_callback()` 与
`esp_a2d_sink_register_stream_endpoint()` 的注释都写着
**"It is necessary to set BT_A2DP_USE_EXTERNAL_CODEC to y."**

也就是说：这两个 API 从设计上就只服务于 external codec；内置模式下调用它们被忽略**符合文档**，只是实现里不校验配置、又返回 `ESP_OK`，才让人误以为成功了。

### 8.3 一个需要纠正的认识

早先以为"IDF 5.5.x 没有这层条件编译，Ctyx 才能用它锁 44.1k"。逐行比对后**不成立**：

| 位置 | 5.5.5 | 6.1 |
|---|---|---|
| `btc_av.c` 的 `BTC_AV_SINK_API_REG_SEP_EVT` | 包在 `#if BTC_AV_EXT_CODEC`（1689 行） | 同样包着 |
| `btc_a2dp.c` 的 `bta_av_co_init(codec_caps)` | 非 external codec 时传 `NULL`（52 行） | 同样 |
| `bta_av_co_init()` 里的 caps 拷贝 | 有 `#if BTC_AV_EXT_CODEC` | 同样 |

6.1 相对 5.5.5 的变化是**扩大**而非收紧：`codec_caps` 从单个变成 `[BTA_AV_MAX_SEPS]` 数组、`btc_av_reg_sep` 支持 SBC + AAC、新增原始帧回调（`btc_a2dp_sink_ext_coedc.c`）、新增 `BT_A2DP_SEP_NUM_MAX`。

而 **Ctyx 的 `sdkconfig` 里 `# CONFIG_BT_A2DP_USE_EXTERNAL_CODEC is not set`** —— 它那行
`esp_a2d_sink_register_stream_endpoint(44.1k)` 同样被静默忽略，SEP 实际仍由
`bta_av_co_sbc_sink_caps`（48k|44.1k）决定。Ctyx "看起来正常"，更可能是它的手机默认就协商到
44.1 kHz，而不是那行代码起了作用。

### 8.4 方案选择

**方案 B（推荐）：`esp_audio_codec` 托管组件自解码**

- `main/idf_component.yml` 增加 `espressif/esp_audio_codec`
- `CONFIG_BT_A2DP_USE_EXTERNAL_CODEC=y`
- 用 `esp_a2d_sink_register_audio_data_callback()` 拿原始帧
- `esp_audio_dec_open(ESP_AUDIO_TYPE_SBC)` → `esp_audio_dec_process()` 解出 PCM
- 解码结果接进现有 `bt_sink_play` 的 float 通路（与现在完全一致）
- JukeDial 的 `decode_task` 已验证这条路能跑
- 工作量约 2~3 小时

**方案 A（备选）：复制 OI 解码器为本地组件**

- 把 `external/sbc/decoder/{include,srce}`（15 个 `.c` + 14 个头文件）复制到
  `components/sbc_decoder/`；6.1 与 5.5.5 的这套源码逐文件对应，**不需要从 5.5 搬**
- 障碍：`alloc.c` 等文件 `#include "common/bt_target.h"`（Bluedroid 内部头），需要补一个
  最小桩头（定义 `SBC_DEC_INCLUDED=1`）；`oi_cpu_dep.h` 需要确认无平台特定依赖
- API：`OI_CODEC_SBC_DecoderReset()` + `OI_CODEC_SBC_DecodeFrame()`，上下文用
  `OI_CODEC_SBC_DECODER_CONTEXT` + `CODEC_DATA_WORDS()` 静态数组（用法与内置路径相同）
- 工作量约半天到一天，主要时间花在桩头与编译错误上

### 8.5 接入要点

- 原始帧回调给出 `esp_a2d_audio_buff_t`：`data` / `data_len` / `number_frame`（本包内编码帧数）/
  `timestamp`；用完必须 `esp_a2d_audio_buff_free()`（**不能**像现在内置路径那样只做拷贝）
- 一个 A2DP 包可能含多个 SBC 帧，需要循环解码到 PCM
- SEP 只声明 `ESP_A2D_SBC_CIE_SF_44K`，此时才**真正**写进 SDP，手机会被强制协商 44.1k
- ⚠ **`ESP_A2D_AUDIO_CFG_EVT` 是否送达需重新验证**：它走的是 `bte_av_media_sink_callback` 的
  同一 cfg 分支，理论上两种模式都会投递，但 6.1 上我们实测 `ofs` 恒为 0，接入后要先确认
- 保留现有内置路径代码作为对照，验证通过后再删

### 8.6 收益与风险

**收益**

1. SEP 真正生效：不再依赖手机开发者选项手动设 44.1k，换手机也不会退化
2. 拿到原始帧后可以做丢包补偿（PLC）、时间戳对齐、水位回归
3. 紧跟 IDF 方向（内置 codec 明确会移除），不必长期维护 `btc_av.c` 的条件编译补丁

**风险**

1. 当前**已经不爆音**，重构解码路径有回归风险，必须重新做一轮真机验证
2. 需要自己处理帧拼接、`esp_a2d_audio_buff_free()`、时间戳
3. 新依赖会增大固件体积（当前 factory 4MB 余约 18%）

---

## 9. 2026-11-24 落地：external codec + 应用层编解码（方案 B，收发双向）

### 9.1 一个必须先说清的耦合：这个开关是**全局**的

`CONFIG_BT_A2DP_USE_EXTERNAL_CODEC` 不是"Sink 专用"，它同时决定 **Source**
走哪套实现（`bt_target.h` 里由同一个 `UC_BT_A2DP_USE_EXTERNAL_CODEC` 生成
`BTC_AV_EXT_CODEC`，`btc_a2dp_source.c` 与 `btc_a2dp_sink.c` 都被它的
`#if ... == FALSE` 包着）。

所以打开它**必然**同时改掉表世界的 A2DP Source：

| | 内置 codec（旧） | external codec（新） |
|---|---|---|
| Sink 解码 | 协议栈内置 OI SBC 解码器 | 应用解码（`esp_sbc_dec_*`） |
| Sink 数据回调 | `esp_a2d_sink_register_data_callback`（PCM） | `esp_a2d_sink_register_audio_data_callback`（原始 SBC 帧） |
| Source 编码 | 协议栈内置 OI SBC 编码器 + 拉 PCM 回调 | 应用编码（`esp_sbc_enc_*`）+ `esp_a2d_source_audio_data_send` |
| SEP 注册 | 内置模式是**空操作**（这就是当初要打 IDF 补丁的原因） | 真正写进 SDP |

"只迁 Sink、Source 保持内置"在单固件里做不到；要做只能反过来再写一个 IDF
补丁让两套 btc 代码共存，等于把丑陋换个位置。**取舍：两侧一起迁。**

### 9.2 具体实现

| 位置 | 内容 |
|---|---|
| `sdkconfig.defaults` | `CONFIG_BT_A2DP_USE_EXTERNAL_CODEC=y`；`esp_audio_codec` 的编解码器裁剪到只留 SBC（`CONFIG_AUDIO_*_SUPPORT`） |
| `main/idf_component.yml` | 新增 `espressif/esp_audio_codec: "2.6.2"`（**精确钉死**：头文件/预编译库必须同源） |
| 根 `CMakeLists.txt` | 白名单加 `esp_audio_codec`（托管组件不列白名单会找不到头文件） |
| `main/CMakeLists.txt` | **删掉「IDF 本体补丁」整段**；PLAYER 组加 `bt_sbc_encoder.c` |
| `patches/bt_a2dp_sink_sep/` | **删除**；IDF 的 `btc_av.c` / `bta_av_co.c` 用 `git checkout` 还原 pristine |
| `core/hardware/bt/bt_sink_service.c` | 重写音通路：原始帧 ring → `esp_sbc_dec_decode` → `audio_pcm_write` |
| `core/hardware/audio/bt_sbc_encoder.c/.h` | 新增：PCM → `esp_sbc_enc_*` → 按媒体时钟 `esp_a2d_source_audio_data_send` |
| `core/hardware/audio/bt_audio.c/.h` | `bt_audio_data_cb`（协议栈拉 PCM）删除，改为 `bt_audio_read_pcm()` |
| `core/hardware/bt/bt_service.c` | 注册 Source SEP；AUDIO_STATE/CFG/CONNECTION 事件驱动编码器 |

### 9.3 Sink 侧（里世界「蓝牙接收」）

```
A2DP 原始 SBC 帧回调（BTC 任务，只 memcpy + esp_a2d_audio_buff_free）
  → 编码帧 ring（PSRAM 24KB，NOSPLIT，整包入队，满则丢包计数）
  → 播放任务（PSRAM 栈 12KB / Core1 / prio 6）
      esp_sbc_dec_decode() 逐帧解出 int16 交织立体声
      → 采样率取自解码器回报的 info（即 SBC 帧头里的真实采样率，权威）
      → audio_pcm_write()（EQ + 回放增益 + I2S/CS43131）
```

要点：

- **采样率不再靠猜**：喂 I2S 的值取**解码器**回报的 `esp_audio_dec_info_t.sample_rate`
  （即 SBC 帧头里的真实采样率）。⚠ **Sink 侧到 external codec 下依然收不到
  `ESP_A2D_AUDIO_CFG_EVT`**（真机日志 `ofs` 恒 0；Source 侧会收到，两角色不对称）。
  所以"从解码器读采样率"不是可选优化，而是唯一可靠来源。
- **SEP 只声明 44.1 kHz**（`ESP_A2D_SBC_CIE_SF_44K`）——现在这句话是真的写进 SDP 的，
  手机/电脑只能按 44.1k 建流；`ESP_A2D_SEP_REG_STATE_EVT` 会回报成功/失败。
- 起播预填从"24KB PCM"改成"**2 个 A2DP 包**"：`audio_pcm_start()` 本来就会用静音
  preload 整条 DMA（8×511 帧 ≈85ms），预填只需要保证第一包解完能连续写。
- 连接后 `esp_a2d_sink_set_delay_value(130ms)`：向对端报真实渲染延迟
  （预填 40ms + 解码 + DMA 85ms），A/V 同步更准。
- 删除了排查期的临时手段：`SINK_TEST_TONE`、入口/出口 PCM 跳变检测
  （`jmax/jbig/omax/obig`）、pkt 级 `wr` 之外的冗余字段。

### 9.4 Source 侧（表世界推歌给耳机）

```
mp3_play → audio_pcm_write → bt_audio_write（重采样 → EQ → 增益 → int16 ring）
  → bt_sbc_encoder 任务（PSRAM 栈 12KB / Core1 / prio 6）
      按"媒体时钟欠账"取 PCM：owed += fs×2ch×2B×Δt；凑满整数个 SBC 帧才发
      逐帧 esp_sbc_enc_process → 拼成一个 A2DP 包（≤8 帧且 ≤MTU-20）
      → esp_a2d_audio_buff_alloc + esp_a2d_source_audio_data_send
```

要点：

- **节奏用媒体时钟，不用"固定 7 帧/20ms"**：欠账算法让长期速率严格等于协商
  采样率；48k 下每包 7/8 帧交替，不会像"固定 7 帧"那样少发 6.7%（这正是
  内置编码器 `btc_get_num_aa_frame` 的做法，照搬）。
- 编码参数全部来自 `ESP_A2D_AUDIO_CFG_EVT`（协商后的 sf/ch_mode/block/subbands/
  alloc/bitpool），而不是硬编码。
- 单包帧数按 `conn_stat.audio_mtu` 算：`(mtu - 20) / encoded_frame_size`，
  夹在 1..8；`set_link()` 变化会让编码任务重开编码器。
- 任务**常驻**（首次起流时创建，之后只切 `s_run`）：避免每次暂停/播放建删
  12KB PSRAM 栈任务（`PSRAM_TASK_STACK.md` 里那类泄漏/碎片）。
- Source SEP 声明双声道三种模式（joint/stereo/dual）、44.1k|48k、bitpool ≤53；
  **不声明单声道**（编码器不做下混，避免协商到 mono 时整条链静音）。

### 9.5 日志字段速查

Sink（`bt_sink`，每秒一行）：

| 字段 | 含义 |
|---|---|
| `enc` | 编码帧 ring 水位：字节 / 总量 / 包数 |
| `drop` | ring 满丢掉的包数（长期增长说明供给 > 消费） |
| `under` | 50ms 没等到包、补静音的次数 |
| `starts` | I2S 启动次数 |
| `fs` | 实际喂给 `audio_pcm_start()` 的采样率（解码器回报） |
| `ofs` | `ESP_A2D_AUDIO_CFG_EVT` 报的采样率（0 = 没收到） |
| `cb` / `gap` | 每秒原始帧回调次数 / 最大包间隔（ms） |
| `pkt_f` | 单包解出的帧数范围 |
| `fsum` | 每秒解码出的帧数（应 ≈ fs） |
| `derr` | 解码失败（0 正常） |
| `wr` | `audio_pcm_write` 调用数 / 最小..最大耗时（ms，应 ≈ 包长） |
| `wslow/wfast` | 耗时 >30ms / <10ms 次数（>0 说明 DMA 断供） |
| `sw` | I2S 短写累计（应 0） |
| `cfg` / `susp` | 每秒 codec 重配 / SUSPEND 次数 |

Source（`bt_sbc_enc`，每 2s 一行）：`pkt`、`sent`（每秒送出的采样数，应 ≈ fs）、
`under`（欠载补静音的采样帧数，正常 0 或偶发小值）、`fail` / `err`（发包/编码
失败）、`f/pkt`（单包帧数）。

### 9.6 真机验证清单

Sink（里世界「蓝牙接收」，手机开发者选项**不要**再手动设 44.1k）：

1. 启动里世界 → 蓝牙接收 → 手机搜到 "NightPlayer FPNPro" 并连接
2. 日志应出现 `SEP 0 registered (SBC 44.1k only)`，**连接前**不是连接后
3. 放歌：`audio cfg: SBC 44100`、`stream start: 44100 Hz`、
   `enc` 有 6~12KB 水位、`fsum ≈ 44100`、`under 0`、`derr 0`、
   `wr` 在 10~25ms、`wslow/wfast 0`、`sw 0`
4. 听感：无周期性爆音；暂停/继续、切歌不炸响；手机调音量 → DAC 音量跟随

Source（表世界推歌给耳机，**重点回归**——这是新写的编码通路）：

1. 连接耳机（自己回连或点击设备）→ 播放
2. 日志 `encoder ready: ... 7 frames/pkt`、每 2s `sent ≈ fs`、`fail 0`、`err 0`
3. 听感：无断续/爆音/音调错误（音调错 = 采样率配错，检查 `audio cfg`)
4. 暂停/继续、切歌、切到蓝牙再切回 DAC、断开耳机自动回 DAC

### 9.7 实现期踩到的四个坑（都已在代码里加了注释，改这块前必读）

1. **非递归互斥量被 take 两次 → 解码任务永久死锁**
   `bt_audio_write()` 重构时外层留了一次 `xSemaphoreTake(s_lock)`、循环内又加
   了一次（本意是"只锁 DSP"）。`s_lock` 是 `xSemaphoreCreateMutex()`（非递归），
   第二次 take 会把自己永久阻塞。症状极具迷惑性：**界面显示在播放、进度条完全
   不动、没有任何 PCM 进 ring**（`bt_sbc_enc` 的 `under` 等于 `sent`，即全程
   补静音），但协议栈侧一切正常（`media start ack: ok`、编码器起来了）。
   → 同一函数里**只能有一对 take/give**。
2. **AVDT 发送队列 (27 槽) 被塞满 → 刷屏 + 空耗 PCM**
   按媒体时钟"不管发没发出去"继续编码，链路稍慢就 `btc_a2dp_source_enqueue_audio_frame
   audio tx queue overflow: 28` 刷屏，同时把 ring 里的 PCM 读出来编码后丢掉
   （`under` 暴涨）。→ 改成**一次只有一个在途包**：发不出去就留在 `ctx.pkt` 里
   重试（500ms 告警、2s 丢弃并清欠账），媒体时钟只在真正发出去时前进。
3. **控制任务与生产者抢 `s_lock`**
   生产者（mp3_out）在 Core1 上优先级更高、每 ~10ms 拿一次锁，`bt_svc`（prio 5）
   实测连续 5s 抢不到（`lock timeout (control path)`），导致输出采样率改不动
   （44.1k 生产者 + 48k 编码器 → ring 永远喂不满）。→ ① ring 发送移出锁外；
   ② 输出采样率变更改成**挂起值，由生产者自己在下一块 PCM 前应用**；
   ③ 控制路径取锁改成 5s 上限 + 打印持锁任务名。
4. **DAC→蓝牙切换时 `i2s_channel_write(portMAX_DELAY)` 会卡死**
   `audio_pcm_stop()` 会禁用 I2S 通道；解码任务若正好在一次 write 里，
   `portMAX_DELAY` 等不到 DMA 完成信号 → 解码任务永久卡住（同样表现为
   "进度条不动"）。→ I2S 写等待改成 200ms；超时按"短写"处理并继续
   （**不能**把错误往上传，否则 `mp3_play` 会判"数据损坏"直接停曲）。
5. （小坑）`esp_sbc_enc_get_frame_size()` 和 `esp_audio_enc_open()` 返回的
   通用句柄**不配对**（2.6.2 实测返回 `in=0 / out=垃圾`）→ 用
   `esp_audio_enc_get_frame_size()`，失败时按 SBC 规范自己算。
6. **Sink 解码循环必须自己推进输入指针**
   `esp_audio_dec_process()` 只写 `raw.consumed`（本帧吃掉的字节数），**不会**
   移动 `raw.buffer/raw.len`；调用方必须 `buffer += consumed; len -= consumed;`。
   忘记这一步 → 同一个 SBC 帧被反复解码到输出缓冲填满 —— 真机听感是
   **"一连串音调/滴滴声、音量跟着音乐走、暂停就消失"**（2026-11-24 里世界
   蓝牙接收实测）。这个坑很隐蔽：`derr 0`、`under 0`、水位正常，只有听感不对。

### 9.8 真机验证结果（2026-11-24，debug）

- 表世界 A2DP Source：主动连接 / 耳机回连都正常出声；`bt_sbc_enc` 每 2s 一行
  `sent ≈ 48000 smp/s、under 0、fail 0、err 0`；44.1k 源 → 48k 输出时
  `bt_audio` 重采样正常；暂停/继续、切歌（suspend→start 预填充）无异常。
- 里世界 A2DP Sink：手机连接后正常出声、**无周期性爆音**；`SEP 0 registered
  (SBC 44.1k only)`、`audio cfg: SBC 44100`、`stream start: 44100 Hz` 均出现，实测
  每秒日志：`fs 44100, fsum ≈ 44500, pkt_f 768..1024, derr 0, under 0, wr 10..22ms,
  sw 0, enc 1666/24576, drop 0`。手机端**不需要**再去开发者选项设 44.1k。
- EarFun（只宣告非 SBC 单 SEP 的耳机）：**主动连接仍然失败**（SDP 都能过，
  失败在编码能力协商），回连正常——与本次迁移无关，见 `BLUETOOTH_AUDIO.md` §9。
- 固件体积：debug 3,452,480 B / release 3,400,864 B（0x33E2A0），factory 4MB 余 19%。

### 9.9 遗留与风险

- **强行 48k 的手机**：SEP 已锁 44.1k，但若某台设备无视 SDP 仍发 48k，
  解码器会如实按 48k 跑，仍会出现 6.7% 供给缺口（周期性欠载）。日志会打
  `peer streams 48000 Hz (SEP locked 44.1k)`。彻底解只能做重采样/时钟补偿，
  当前不做。
- **只宣告非 SBC 单 SEP 的耳机**（EarFun 那类，见 `BLUETOOTH_AUDIO.md` §9）：
  仍然连不上——原因是**对端不摆 SBC**，与内置/外置 codec 无关。external codec
  带来的新可能：既然编码在应用层，可以再注册一个 **AAC SEP** 并用
  `esp_aac_enc` 自己编 AAC-LC，这样"aptX 关掉（只报 AAC）"的耳机就能连。
  需要额外的许可证/体积/验证评估，**列为后续可选**，不在本次范围。
- **音频回调里的所有权**：Sink 必须 `esp_a2d_audio_buff_free()`；Source 发送
  失败时必须自己 `esp_a2d_audio_buff_free()`。这两处弄错会按包泄漏 BT 堆。
- **固件体积**：debug 3,452,480 B（0x34B240），factory 4MB 余 18%；比迁移前
  只多约 10KB（只链接了 SBC 编解码器）。

## 10. 2026-11-24 长跑稳定性：漂移微调、队列死锁与 poke

A2DP Source（表世界推歌给耳机）连续播放 15~20 分钟的稳定性问题。三组现象、两次
错误假设、一次反例实验，最后落到"应用层必须自己 poke 协议栈"这一条。

### 10.1 三组真机现象（EarFun，48k，5 帧/包，mtu 666）

| 现象 | 日志表现 |
|---|---|
| 播放几分钟后"卡一下" | 日志里**什么都没有**（`under 0、fail 0、err 0`） |
| 偶发"完全停止" | `audio tx queue overflow: 28` 连续刷几百 ms，然后彻底静音 |
| 手动暂停→继续才恢复 | `media suspend ack` / `media start ack` 后立刻 `sent ≈ 48000` |
| **越放越频繁** | 15 分钟内 `recover` 从 0 涨到 3 |

### 10.2 错误假设一：把"发送被拒"当成时钟漂移（`trim` 棘轮）

最初的设计：`esp_a2d_source_audio_data_send()` 被拒 ⇒ 说明我们比耳机快 ⇒
`trim -= 20ppm`。真机长测 15 分钟的 `trim` 轨迹（`bt_longrun_20261124_164249.log`）：

```
0 → -20 → -35 → -50 → -70 → -85 → -100 → -120 → -125 → -140 → -160 → -175 ppm
```

**每一次降档都精确对应一次切歌**，日志三段式（以 t=99.2s 为例）：

```
I (99260) mp3_player: track finished (reason=1), waiting for next request
W (99268) BT_APPL: btc_a2dp_source_enqueue_audio_frame try to send data when tx flush enable
W (99280) bt_sbc_enc: rate trim -> -20 ppm (send rejected)      ← 错的结论
I (99309) bt_service: media suspend ack: ok
I (99321) bt_sbc_enc: encoder stop
```

原因：切歌要走 suspend→start，`btc_a2dp_source_set_tx_flush(TRUE)` 一置位，
在途包立即被拒。`btc_a2dp_source_enqueue_audio_frame()` 对**两种完全不同的
原因**都返回 `FALSE`，应用层拿不到错误码：

- `try to send data when tx flush enable` —— **我们自己**刚请求的 SUSPEND；
- `audio tx queue overflow: 28` —— 队列真的满，才是"我们比耳机快"。

修正：**只认"持续"失败**。切歌那 3 次失败总共约 15ms，队列满/链路卡住是几百 ms
级，`ENC_TRIM_STALL_MS = 150` 一句话就能把两者分开。

### 10.3 内置 A2DP Source 是怎么做的（`components/bt/.../btc_a2dp_source.c`）

这是 external codec 之前的官方实现，也是"旧版本"的参考答案：

| 环节 | 内置实现 | external codec 路径（我们最初） |
|---|---|---|
| 节奏 | `BTC_MEDIA_TIME_TICK_MS` 周期 alarm，按**实测** `us_this_tick` 折算本 tick 应发帧数（`pcm.counter += bytes_per_tick * us_this_tick / tick_us`） | 自建任务按 `esp_timer` 墙钟累计欠账（等价） |
| 每 tick 帧数 | 被 `MAX_OUTPUT_A2DP_SRC_FRAME_QUEUE_SZ - fixed_queue_length(TxAaQ)` 夹取，满了就少发 | "一包在途"（更保守，等价） |
| **队列满时** | `btc_a2dp_source_prep_2_send()` 先 `while (len > MAX - nb_frame) fixed_queue_dequeue() + osi_free()` —— **丢最老的包腾位置，永不阻塞生产者** | 入队失败就重试**同一个包**，永不丢 |
| **唤醒发送路径** | `btc_a2dp_source_send_aa_frame()` 末尾**无条件** `bta_av_ci_src_data_ready()` | 只有 `esp_a2d_source_audio_data_send()` **入队成功**时才由协议栈内部顺带调一次 |
| 欠载 | `pcm.counter` 把没发出去的字节加回去，不补静音、不追赶 | 补静音（`under` 计数） |
| 时钟补偿 | **没有**（同样是裸墙钟） | `trim`（见 10.2，已修正为只在持续失败时触发） |

结论：内置实现的第 3、4 条是**设计上的解耦**——"队列满"和"谁来触发发送"互不影响；
external codec 的 API 把这两件事绑在了一起，而绑错了方向。

### 10.4 死锁链条（本轮的真根因）

1. BTA 层那个 **28 槽**（≈370ms）队列 `audio_tx_q`，唯一的消费者是
   `bta_av_co_audio_src_data_path()` → `btc_a2dp_source_audio_readbuf()`。
2. 消费者由 **`BTA_AV_SRC_DATA_READY_EVT` 事件驱动**：`bta_av_data_path()`
   **一次只取一包**，而且开头就是 `if (p_scb->cong) return;`（L2CAP 拥塞时连
   取都不取）；`bta_av_clr_cong()` 清标志时**自己不会再去取包**。
3. 在 external codec 路径里，唯一的 poke 来源是"**我们入队成功**"。
4. 于是：队列一顶到 28 → 我们的入队必然被拒 → 再没有任何 poke → BTA 永久静止
   → `audio_tx_q` 里那 28 包永远发不出去。**这就是"完全停止"**，而且不需要
   链路真的坏掉，任何一次瞬态拥塞（L2CAP 排空慢 370ms）都会走到这个状态，
   所以**越放越频繁**。
5. 唯一的既有出路是 400ms 看门狗 `SUSPEND+START`：`btc_a2dp_source_tx_stop()`
   会 `btc_a2dp_source_tx_flush()` 整个队列，等于用户手动"暂停→继续"。

### 10.5 反例实验：无条件高频 poke 反而更糟

按内置实现"每个媒体 tick 无条件 poke"照搬，`ENC_POKE_GAP_US` 取 5ms（200 次/秒）：

```
pkt 33, sent 10560 smp/s, fail 240, ring 99%, wait 50ms, poke 209, recover 0
pkt 25, sent  8000 smp/s, fail 242, ring 99%, wait 70ms, poke 218, recover 0
```

吞吐崩到 **19%**（应 48000 smp/s），队列从开机起就满。推断原因：
`bta_av_ci_src_data_ready()` 走 `bta_sys_sendmsg()`，和"L2CAP 写完 / 清拥塞标志"
事件**同一条 BTA 消息队列**，高频 poke 造成队头阻塞，清拥塞反而更慢 → 排水从
75 包/秒掉到 16 包/秒。

**最终只保留"入队被拒时 20ms poke"（50 次/秒，与内置 tick 同量级）**：正常播放
时 `poke 0`（零成本），只有队列真满了才用它把死锁解开。50 次/秒排空 28 包约
560ms，比 400ms 看门狗略慢，属于"先解死锁、再靠看门狗兜底"。

### 10.6 ring 水位的价值（另一位开发者提示的检查点）

`bt_audio_ring_frames()` 加进统计行后看到的第一个事实：**`ring 99~100%` 常驻**。
解码器比实时快，`bt_audio_write()` 一直被 ring 反向限速，ring 实际是 1.1s 的
**前置**缓冲，不是"排空型"抖动缓冲。这条观测的判读价值：

- 所有队列满/卡死都**不是欠载**造成的（`under` 恒 0），可以把方向锁定在
  "消费端发不出去"；
- 卡死期间 `bt_audio_write()` 会在 300ms 超时后丢帧（日志
  `bt_audio: ringbuf full, drop 512 frames`），也就是卡死会**顺带吃掉音频**。

### 10.7 统计行字段与判读（`bt_sbc_enc`，每 2s 一行）

```
pkt 304, sent 48000 smp/s (fs 48000), under 0, fail 0, err 0,
48000 Hz bp 52, 5 f/pkt, trim +0ppm, ring 99%, wait 0ms, poke 0, recover 0, delay 0.0ms
```

| 字段 | 含义 | 判读 |
|---|---|---|
| `sent` | 实际送出的采样数/秒 | 应 ≈ `fs`；明显偏低 = 链路发不出去 |
| `under` | 补静音的采样帧数 | >0 = 生产者（ring）跟不上；ring 满时会恒 0 |
| `fail` | 入队被拒次数 | 几包 = 切歌过渡；几十~几百 = 队列满/卡住 |
| `trim` | 漂移微调（ppm，负=比标称慢，上限 0） | 稳定在 0 ± 20 即正常；持续负值 = 真的比耳机快 |
| `ring` | PCM 前置缓冲水位 | 常驻 99~100% 正常；掉到低位才说明欠载 |
| `wait` | 本周期内单包最长等待 | 0 = 正常；几十 ms = 队列在满；≈400ms = 已卡死 |
| `poke` | 被拒期间 poke 协议栈的次数 | 卡死时应 >0；若 >0 仍卡死 → L2CAP 真拥塞 |
| `recover` | 累计 `SUSPEND+START` 自愈次数 | 长期应为 0 |
| `delay` | 耳机上报的缓冲延迟（1/10ms） | EarFun 不支持 Delay Reporting，恒 0.0 |

### 10.8 本轮改动清单（`bt_sbc_encoder.c` / `bt_audio.[ch]`）

1. `trim` 降档改为**只在持续 ≥150ms 发不出去**时触发；上回调快（20s/次）、
   区间收紧到 `[-100, 0]` ppm（晶振失配不可能超过 100ppm，原 −400 只会掩盖 bug）。
2. 新增 `poke`：入队被拒期间每 20ms 调一次 `bta_av_ci_src_data_ready(0x40)`，
   把"排水"从"入队成功"解耦（符号在 libbt.a 里，内部头文件不在 main 的 include
   路径，故在 .c 里自行声明；`BTA_AV_CHNL_AUDIO = 0x40`，**不是 0**）。
3. 新增 `bt_audio_ring_frames()` 与统计字段 `ring / wait / poke`。
4. 看门狗告警提前到 150ms（原来 500ms 永远打不出来，因为 400ms 就自愈了）。

### 10.9 待验证

- 长测 30~60 分钟：`recover` 是否保持 0、`trim` 是否稳定在 0 附近、`poke` 是否
  只在瞬间出现。
- 若仍出现 `recover` 且该窗口 `poke > 0`：说明 poke 拉不动，L2CAP/ACL 是真的
  拥塞 → 下一步应把看门狗从 400ms 缩到 250ms，缩短可听缺口。
- 若 `recover` 归零但仍偶发"卡一下"且当时 `wait 0 / fail 0 / ring 100%`：
  说明缺口在**我方之外**（射频重传或耳机自身 JB 欠载），只能靠缩短重传/换耳机
  对比验证，应用层无动作可做。


