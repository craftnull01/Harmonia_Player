# 里世界扩展：蓝牙接收 + USB 声卡（DAC 模式）

> 2026-11 新增。目标：让里世界（WiFi对时 / USB传歌 所在的分支）再提供两种
> "把播放器当 DAC 用"的模式：
> 1. **蓝牙接收**（A2DP Sink）：手机/电脑连上来放歌；
> 2. **USB 声卡**（UAC2）：电脑把本机识别成 48k/24bit 立体声播放设备。
>
> 两个模式共用**一套独立的 DAC EQ**（与表世界播放器的 EQ 互不影响），
> 音量各记一套；蓝牙已连接时持有**唤醒锁**，不会被"息屏 10 分钟无操作"关机。

---

## 1. 用户需求与最终行为

| 项 | 行为 |
|---|---|
| 蓝牙接收 | 播放器作为 A2DP **Sink**，广播名沿用 `NightPlayer FPNPro`；手机/电脑搜索连接即可放歌 |
| 蓝牙绝对音量 | AVRCP **TG** 接收 `SetAbsoluteVolume` → 直接写 DAC 音量（0~30 档） |
| 蓝牙控制 | AVRCP **CT** 向手机发 播放/暂停/上一曲/下一曲；拉取 歌曲名/艺术家/播放状态 |
| 蓝牙界面 | 连接状态、歌曲名/艺术家、播放状态、三个控制按钮、音量、EQ 按钮、回到表世界 |
| USB 声卡 | UAC2 扬声器：48 kHz / 24 bit（32bit 子槽）/ 立体声；无麦克风 |
| USB 声卡界面 | 启动/等待电脑/已连接/播放中 状态、格式提示、音量、EQ、回到表世界 |
| EQ | 蓝牙接收与 USB 声卡**共用一套**独立 EQ（`.eq` 文件，NVS `dac_eq*`） |
| 音量记忆 | 蓝牙接收一套（`dac_btvol`）、USB 声卡一套（`dac_uacvol`） |
| 唤醒锁 | 蓝牙**已连接**期间持有 `POWER_WAKE_LOCK_BT_LINK`：跳过"息屏+未充电超时关机"；自动息屏照常 |
| 进出方式 | 两个模式都是**进入后只能重启回表世界**（TinyUSB 只能安装一次；蓝牙栈也不再退出，简化状态机） |
| 物理按键 | 蓝牙接收模式按播放器习惯：亮屏 上键=音量+1/下键=音量-1/下键长按=音量-10；息屏 上键=播放暂停/下键=下一曲/下键长按=上一曲；上键长按仍是关机 |
| 图标 | 先用 LVGL 自带：`LV_SYMBOL_BLUETOOTH` / `LV_SYMBOL_VOLUME_MAX` |

---

## 2. 架构：把"特殊情况"收敛成可扩展的维度

这次刻意没有为每个功能复制一套栈管理，而是先抽公共底座：

```
蓝牙
  bt_stack.c            协议栈底座：控制器/Bluedroid/GAP/配对/扫描模式/
                        AVRCP 音量映射（表世界与里世界共用）
  bt_service.c          Source 策略（表世界）：A2DP Source + AVRCP CT 绝对音量
  bt_sink_service.c     Sink 策略（里世界）：A2DP Sink + AVRCP CT/TG + 元数据

USB
  usb_device.c          设备栈管理器：TinyUSB 只安装一次，记录模式
  usb_msc.c             MSC 策略（USB 传歌）
  usb_uac.c             UAC2 策略（USB 声卡）

电源
  power_service.c       唤醒锁**位掩码**：POWER_WAKE_LOCK_BT_LINK /
                        POWER_WAKE_LOCK_USB_AUDIO …，任一置位就跳过超时关机

配置
  config_store.c        DAC 模式枚举（BT/UAC）：音量 per-mode，EQ 共用
```

### 2.1 蓝牙角色

`bt_stack_start(role, hooks)` 负责：

1. `esp_bt_controller_init/enable(CLASSIC_BT)`；
2. `esp_bluedroid_init/enable`；GAP 回调注册（SSP 确认、legacy PIN、ACL 日志）；
3. 调用 `hooks->register_callbacks()`，让策略在 profile init **之前**注册
   A2DP/AVRCP 回调（顺序与拆分前一致）；
4. AVRCP CT init（两个角色都要）；Sink 额外 `esp_avrc_tg_init()` +
   `esp_avrc_tg_set_rn_evt_cap(VOLUME_CHANGE)`（告诉主机支持绝对音量）；
5. `esp_a2d_source_init()` 或 `esp_a2d_sink_init()`。

`bt_stack_stop()` 负责顺序纪律（踩坑记录）：AVRCP CT deinit **先于** A2DP
profile deinit，再留 300ms 给 BTC 任务，最后关 Bluedroid/控制器。

### 2.1.1 CoD：为什么把本机声明成耳机（2026-11-25）

Bluedroid 注册 A2DP Sink 时会把本机 Class of Device **强制**写成
`Audio/Video + Loudspeaker`（IDF `bta_av_main.c` 的 `bta_av_api_register()`：
`cod.minor = BTM_COD_MINOR_LOUDSPEAKER`）。手机和电脑都按 CoD 的
Major/Minor 字段选设备图标（微软的 BR/EDR 外设图标映射、Android 的
`BluetoothClass`），所以「蓝牙接收」在两端都被显示成**音响**而不是耳机。

修法：`bt_stack_start()` 在 `esp_a2d_sink_init()` 之后、300ms 异步等待
结束时调用 `bt_stack_set_headphones_cod()`，覆盖成
`major=AV(4) / minor=Headphones(0x06) / service=Audio|Rendering`。

两个坑：

- **时序**：`esp_a2d_sink_init()` 只是把消息投给 BTC 任务，真正的
  `BTA_AvRegister` 稍后才执行并把 CoD 改回 Loudspeaker。必须等注册完成
  再设，当前放在 `bt_stack_start()` 末尾的 `vTaskDelay(300)` 之后
  （真机日志顺序：`stack up (sink)` → `cod set to headphones` →
  `SEP 0 registered`）。
- **对端缓存**：Windows/Android 会缓存配对时的设备属性，改 CoD 后要
  「删除设备 → 重新配对」才刷新图标；iOS 14.4+ 还能在设备详情里手动
  把「设备类型」改成耳机。

CoD 不持久化（controller 运行时属性），每次 `bt_stack_start()` 都会重设；
Source 角色不设，保持 Bluedroid 的 `Unclassified` 默认（表世界发歌时
不会显示成音响）。

**实测（2026-11-25）**：Windows 删除设备并重新配对后，蓝牙列表已显示
耳机图标（日志 `cod set to headphones (major 4, minor 0x06, service 0x120)`）。

### 2.2 蓝牙接收的数据通路（2026-11-24：external codec + 应用层解码）

```
手机 SBC ──A2DP──► Bluedroid（external codec：只做 AVDTP/L2CAP，不解码）
                      │  esp_a2d_sink_register_audio_data_callback(原始 SBC 帧)
                      ▼
              sink_fifo_push()（24KB PSRAM 环形缓冲，整包入队，≈800ms）
                      ▼
              bt_sink_play 任务（PSRAM 栈 12KB）
                  esp_sbc_dec_decode() 逐帧解 → int16→float → audio_pcm_write()
                      ▼
              EQ（里世界 DAC EQ）+ 回放增益(1.0) + I2S → CS43131
```

- **Sink SEP 只声明 44.1 kHz**（`sink_register_sbc_sep()`，`max_bitpool=250`）。
  ⚠ 2026-11-24 起这句话是**真的**：external codec 模式下 SEP 会写进 SDP，
  手机/电脑只能按 44.1k 建流（内置模式该 API 是空操作，以前靠手机开发者
  选项手设 44.1k）。为什么必须 44.1k：48 kHz 下一包 20ms 需要 960 样本
  = 7.5 个 SBC 帧，而一包只能装整数帧，部分手机每包只发 7 帧（896 样本），
  实测只送来约 **44800 样本/秒**，低于本地 I2S 固定的 48000/秒 → DMA 被持续
  抽干 → 周期性爆音。44.1 kHz 下 7 帧正好对应 20.3ms，供给与本地时钟对齐。
  完整调查过程见 `A2DP_SINK_CRACKLE.md`（§9 是本次落地方案）。
- 起播预填 **2 个 A2DP 包**（≈40ms 音频）：`audio_pcm_start()` 会先用静音
  preload 整条 I2S DMA（8×511 帧 ≈85ms），预填只需保证第一包解完能连续写。
- 环形缓冲水位用**自己维护的原子计数**（`s_rb_bytes` / `s_rb_pkts`），不能用
  `SINK_ENC_RB_BYTES - xRingbufferGetCurFreeSize()`：后者返回的是"当前能写入的
  最大单个 item 大小"（受 wrap 与 `xMaxItemSize` 夹取），多个 item 时会显著
  偏小、把水位算高，导致预填判断提前放行。
- 采样率：**取自解码器回报的 `esp_audio_dec_info_t.sample_rate`**（即 SBC
  帧头里的真实采样率）。⚠ Sink 侧 `ESP_A2D_AUDIO_CFG_EVT` **依然收不到**（真机
  `ofs` 恒 0，Source 侧才收得到），所以解码器是唯一可靠来源。
- 短暂欠载（50ms 收不到包）时补 128 帧静音，保持 I2S 连续；
- 环形缓冲满时丢整包（不反压 A2DP 任务）；连接后向对端报 130ms 渲染延迟。

### 2.3 蓝牙音量的两条方向

| 方向 | 路径 | 行为 |
|---|---|---|
| 手机调音量 | AVRCP TG `ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT` | 0~127 → 0~30 档 → `audio_set_volume_level()`；不回发命令 |
| 本机调音量 | 按键 / 界面 | 写 DAC → 通过 AVRCP CT `SetAbsoluteVolume` 同步给手机（若手机是 TG） |

音量落盘延后：`sink_apply_volume()` 只写 DAC + 置 `s_vol_dirty`，
`bt_sink_poll()`（UI 500ms 定时器、LVGL 任务内部栈）才 `config_store_set_dac_volume()`。
原因：回调运行在 A2DP/AVRCP 任务，`nvs_commit` 会关 5~20ms 外部缓存，
可能造成蓝牙丢包。

### 2.4 AVRCP 元数据

- 连接后：注册 `PLAY_STATUS_CHANGE`、`TRACK_CHANGE` 通知 + `GetPlayStatus` +
  `GetElementAttributes(TITLE|ARTIST|ALBUM)`；
- 通知是一次性的：每次响应后立即重新注册；
- 切歌（TRACK_CHANGE）清空旧曲名并重新拉元数据；
- 字符串读写都在 `s_info_mux` 临界区内拷贝，UI 用 `bt_sink_get_media()` 取快照。

### 2.5 USB 声卡

- 描述符：`TUD_AUDIO20_SPEAKER_STEREO_FB_DESCRIPTOR`（来自 TinyUSB 示例的
  宏，复制到 `main/core/system/uac_descriptors.h`，MIT）；
- FS 配置：EP OUT 392B / 1ms；HS 配置：EP OUT 56B / 125us；feedback IN 4B；
- 产品名 `NightPlayer FPNPro`，VID 0x303A / PID 0x8003（与 MSC 区分）；
  ⚠ **iProduct 与 AC 控制接口的 iInterface（字符串索引 4）必须是同一个名字**：
  Windows 的 UAC2 驱动把"声音设置里的播放设备名"取自 AC 接口字符串，两者不一致
  会出现"设备管理器一个名、声音设置另一个名"（曾显示 `NightPlayer FPNPro USB DAC`）。
  `usb_uac.c` 现在用 `UAC_PRODUCT_NAME` 一个常量喂 2/4/5 三个字符串（与 oto-clock
  的 UAC 同一做法）；若电脑上仍是旧名字，是 Windows 按 VID/PID/序列号缓存了旧实例，
  需要在设备管理器里卸载该设备（或改序列号字符串）再重新识别；
- 音量：Feature Unit 范围 -50..0 dB（1/256 dB 步进）↔ DAC 0~30 档；
- 静音：`audio_set_volume_level(0)`，取消静音恢复记忆档位；
- 数据：`tud_audio_n_available/read` → 最多 480 帧一块 → **24bit in 32bit 的对齐
  自动判定**（左对齐 `>>8` / 右对齐原样 / 满 32 位按 2^-31，见 §7.1）→ float →
  `audio_pcm_write()`（EQ 生效）；
- 软件 FIFO **8192 B（21 ms）**，`fifo_threshold` 半满（见 §7.9）；
- feedback 用 `AUDIO_FEEDBACK_METHOD_FIFO_COUNT`（TinyUSB 内部按 FIFO 水位
  调节主机发送速率，不需要 SOF 中断）；
- 类控制请求（音量/静音/时钟）**必须先按实体 ID 分派**（见 §7.8）；
- 诊断：`idfc build -qc USB_TRACE` + 下次开机打印轨迹/每秒统计（见 §7.10）。

### 2.6 TinyUSB 的 UAC2 配置（overlay 注入，2026-11-24 起）

**现状**：`main/usb_tusb_config/tusb_config.h` = `#include_next "tusb_config.h"`（吃进
esp_tinyusb 组件自带的那份）+ 追加 `CFG_TUD_AUDIO=1`、48k/24in32/2ch、EP 大小
392/56、FIFO 8192、feedback；`main/CMakeLists.txt` 用
`target_include_directories(... BEFORE PRIVATE)` 把它注入
**`espressif__tinyusb`、`espressif__esp_tinyusb`、main 三个目标**。
原来的 `patches/esp_tinyusb_uac/`（整份文件回写补丁）**已删除**。

验证方式（都应成立）：
- configure 日志出现 `-- tusb_config overlay -> espressif__tinyusb` /
  `-> espressif__esp_tinyusb`；
- `managed_components/espressif__esp_tinyusb/include/tusb_config.h` 里**没有**
  `CFG_TUD_AUDIO`（我们不再动托管组件）；
- `riscv32-esp-elf-nm -S FakePodNanoNightPlayer.elf | grep ep_out_sw_buf` →
  `00002000`（8192，说明 audio 类本体真的按我们的配置编译了）。

**为什么 UAC 要自己配（2026-11-24 调查结论）**：

1. `esp_tinyusb`（本项目 `^2.0.1~1`，实际 2.4.0）的 Kconfig **只有**
   CDC/MSC/MTP/HID/MIDI/VENDOR/DFU/BTH/NET，**没有 AUDIO** —— 不是我们漏看。
   TinyUSB 本体是支持的（`class/audio/audio_device.c`，UAC1/UAC2 + 反馈端点 +
   `uac2_speaker_fb` 等示例），但 `CFG_TUD_AUDIO_FUNC_1_*` 是一大组**编译期**
   参数（通道数/位深/EP 大小/FIFO 深度/反馈方法），没法做成 Kconfig 开关，
   于是 Espressif 把 UAC 做成了**独立组件** `espressif/usb_device_uac`。
2. `tusb_config.h` 本来就设计成"由上层提供"：`esp_tinyusb` 自己的 CMakeLists 里就是
   ```cmake
   # Pass tusb_config.h from this component to TinyUSB
   target_include_directories(${tusb_lib} PRIVATE "include")
   ```
   —— 把本组件的 `include/` 注入到 `espressif__tinyusb` 的 include 路径里。
   `usb_device_uac` 用的是同一招（`target_include_directories(${tusb_lib} PUBLIC
   "${COMPONENT_DIR}/tusb" "${COMPONENT_DIR}/tusb_uac")` + `target_sources`），
   oto-clock 的 `main/CMakeLists.txt` 也是同一招（它不依赖 esp_tinyusb，直接用
   `espressif/tinyusb` + 自己的 `usb/tusb_config.h`）。所以 overlay 注入是官方认可
   的形态，比"改托管组件里那份文件"更正规。
3. ⚠ 三个目标必须看到同一份配置（否则 `CFG_TUD_*` 会出现两套定义）。这就是为什么
   注入时三个目标都加、且用 `BEFORE` 抢在组件自带目录之前。

**官方组件 `espressif/usb_device_uac` 的情况（2026-11-24 查证）**：

| 项 | 1.2.3（oto-clock 钉的版本） | 1.3.2（当前最新） |
|---|---|---|
| 协议 | UAC2（`UAC2_ENTITY_CLOCK` 等） | 同，UAC2 |
| 依赖 | `espressif/tinyusb ^0.17.0~2` | `espressif/tinyusb ^0.19.0~3` |
| 目标 | s2 / s3 / p4 | s2 / s3 / p4 / **p31(s31)** / h4 |
| 位深 | **没有选项**（描述符写死） | `UAC_BIT_RESOLUTION` 可选 16 / 24-in-24 / **24-in-32** / 32 |
| 通道/采样率 | Kconfig 可配（spk ≤8 / mic ≤4） | 同 |
| 反馈 | FIFO_COUNT + 可配 `SPK_INTERVAL_MS` | 同 + `CFG_TUD_AUDIO_ENABLE_FEEDBACK_FORMAT_CORRECTION` |
| 架构 | 自带 TinyUSB 任务 + SPK/MIC 任务，`output_cb(buf,len)` 推 PCM | 同（`skip_tinyusb_init` 可用于"项目自己装栈"） |

它的 OUT FIFO 尺寸是 `EP_SZ_OUT × (SPK_INTERVAL_MS+1)`，EP 按**1 ms 包**算
（48k/24in32/2ch → 392 B），默认 10 ms → **4312 B ≈ 11 ms**。我们用 4096 B
（10.7 ms）实测**仍爆音**、8192 B（21 ms）正常 → 若日后迁到该组件，要把
`UAC_SPK_INTERVAL_MS` 提到 ~20。这也说明"10 ms 缓冲"在 HS + Windows 上不够。

**结论**：短期/中期都继续用现在的 UAC2（已调好）+ overlay 注入；只有当需要
麦克风/多声道、或想把这套类请求/任务维护交给官方时，才值得迁到
`usb_device_uac` 1.3.2（与 esp_tinyusb 共存需 `skip_tinyusb_init = true`，
并与本项目的 `audio_pcm_write`/EQ 对接；USB 传歌的改造清单另见对话记录/
`firmware` 迁移评估）。

---

## 3. 配置与 NVS

| 键 | 类型 | 说明 |
|---|---|---|
| `dac_btvol` | u8 | 蓝牙接收音量档（0~30，默认 16） |
| `dac_uacvol` | u8 | USB 声卡音量档（0~30，默认 16） |
| `dac_eqname` | str | DAC EQ 预设文件名（空 = 无 EQ） |
| `dac_eqdata` | blob(128B) | DAC EQ 参数（`eq_preset_t`） |

全部走 `config_store.c`（唯一 NVS 写入口），**不进配置槽位**，与播放器音量/EQ 隔离。

---

## 4. 电源策略

- 里世界原本就有"息屏 + 未充电 + 不在播放 → 10 分钟 PMU 关机"（`power_service`）；
- 新增唤醒锁位掩码：`power_service_wake_lock(lock, on)`；
  - `POWER_WAKE_LOCK_BT_LINK`：A2DP 连接成功置位、断开/停止清除；
  - `POWER_WAKE_LOCK_USB_AUDIO`：预留（USB 声卡接电脑时 AXP2101 判定充电中，
    本身不会触发超时关机，故当前未使用）；
- 自动息屏照常（30 秒无操作），息屏后音频继续播放；
- 息屏时 CPU 频率：蓝牙接收/ USB 声卡流开始时置 `POWER_PERF_BT_AUDIO/USB_AUDIO`
  → 80MHz 提到 160MHz（SBC 解码 + EQ + I2S / USB + EQ + I2S）。

---

## 5. 文件清单

| 文件 | 作用 |
|---|---|
| `main/core/hardware/bt/bt_stack.[ch]` | 蓝牙协议栈底座（新增） |
| `main/core/hardware/bt/bt_sink_service.[ch]` | 蓝牙接收（新增） |
| `main/core/hardware/bt/bt_service.c` | 改为使用 bt_stack（Source 策略） |
| `main/core/system/usb_device.[ch]` | USB 设备栈管理器（新增） |
| `main/core/system/usb_uac.[ch]` | USB 声卡（新增） |
| `main/core/system/uac_descriptors.h` | UAC2 描述符宏（TinyUSB 示例，MIT） |
| `main/core/system/usb_trace.[ch]` | **USB 事件轨迹**（RTC 不初始化内存 + 下次开机补打串口，quickconfig `USB_TRACE`）—— 串口与 USB 共用管脚，枚举期的日志只能靠它带出来 |
| `main/core/system/usb_msc.c` | 改用 usb_device_install |
| `main/core/utils/power_service.[ch]` | 唤醒锁位掩码 + `POWER_PERF_USB_AUDIO` |
| `main/core/storage/config_store.[ch]` | DAC 模式音量/EQ |
| `main/ui/inner_world_ui.[ch]` | **「更多功能」两页骨架 + 九宫格 + 模式管理 + 控制中心音量钩子**（2026-11 重构） |
| `main/ui/inner_world_play.[ch]` | **第 2 页「播放控制」**（默认封面 + 标题栏 + 播放器同款控制栏，2026-11 新增） |
| `main/ui/grid_common.[ch]` | **3×3 九宫格构件**（播放设置页与更多功能页共用几何，2026-11 新增） |
| `main/ui/status_bar.[ch]` | **顶部状态栏**（从 `ui/app.c` 抽出，两处共用，2026-11 新增） |
| `main/ui/confirm_dialog.[ch]` | **确认弹窗 + 全屏加载层**（两个世界共用，2026-11 新增） |
| `main/ui/notification_panel.[ch]` | 控制中心加上 `notif_cfg_t`（dac_mode + 音量钩子），两处共用一份实现 |
| `main/ui/eq_popup.[ch]` | 新增 DAC 目标（`eq_popup_toggle_for_dac`） |
| `main/core/system/inner_world_app.c` | 按键映射（蓝牙模式）+ bt_sink_init + 默认封面预生成 |
| `main/core/hardware/audio/bt_a2dp_encoder.[ch]` | **A2DP Source 应用层 SBC/AAC 编码器**（2026-12-17 替换原 `bt_sbc_encoder.[ch]`） |
| `main/core/hardware/audio/bt_audio.[ch]` | 删除协议栈拉 PCM 回调，改为 `bt_audio_read_pcm()` 供编码器取数 |
| `main/core/hardware/audio/audio.c` | I2S `auto_clear`（供给停了送静音，见 §8.3） |
| `main/main.c` | 世界分派处的 quickconfig `BOOT_TO_INNER`（原 `SYNC_AUTOSTART` 的 2 秒后重启已删除） |
| `main/CMakeLists.txt` | 源文件分组 + 托管组件补丁集（**IDF 本体补丁回写段已删除**） |
| `main/usb_tusb_config/tusb_config.h` | **UAC2 类配置（overlay 注入，见 §2.6；`patches/esp_tinyusb_uac/` 已删除）** |
| ~~`patches/bt_a2dp_sink_sep/`~~ | **已删除**（2026-11-24）：external codec 模式下 SEP 注册本来就会编译，IDF 保持 pristine |
| `ideas_and_exps/A2DP_SINK_CRACKLE.md` | 爆音调查 + external codec 落地方案（§8/§9） |

---

## 6. 真机验证清单

### 6.1 蓝牙接收

- [ ] 进入里世界 → 点「蓝牙接收」→ 状态从"正在启动蓝牙"→"等待手机或电脑连接"
- [ ] 手机蓝牙列表能看到 `NightPlayer FPNPro`，配对后显示"已连接：xxx"
- [ ] 手机放歌能出声；界面歌曲名/艺术家更新（部分播放器不推元数据）
- [ ] 手机音量键 → 播放器 DAC 音量变化（界面音量数字同步）
- [ ] 界面 上一曲/播放暂停/下一曲 能控制手机
- [ ] 息屏后音乐继续；10 分钟不操作**不**关机（唤醒锁）
- [ ] 断开手机 → 恢复"等待连接"，可以再次连
- [ ] 切 44.1k 音源不爆音、不变调（采样率重配）

### 6.2 USB 声卡

- [ ] 进入里世界 → 点「USB声卡」→ 电脑出现播放设备 `NightPlayer FPNPro`
- [ ] 电脑播放 48k 音乐出声，**响度正常、连续播 30 秒以上无细碎爆音/卡顿**（2026-11-24 实测通过）
- [ ] 电脑音量滑块 → DAC 音量变化（界面音量同步）；静音/取消静音正常
- [ ] EQ 按钮切换 `.eq`，声音变化；退出重进保持
- [ ] 与蓝牙接收的 EQ 是同一套（蓝牙改 EQ → USB 声卡也是它）
- [ ] 拔插 USB 线后重新识别（不重启设备）

### 6.3 回归

- [ ] 表世界播放器/蓝牙耳机（A2DP Source）一切正常（bt_stack 抽取后）
- [ ] USB 传歌仍能进、能拷歌
- [ ] 里世界 10 分钟关机（无蓝牙/无 USB）仍然生效
- [ ] `idfc build` 无警告；`idfc size` 在 4MB factory 内

---

## 7. 已知风险 / 待验证

1. **24bit in 32bit 子槽对齐（2026-11-24 已改成自动判定）**：不同主机实现不同 ——
   Windows `usbaudio2` 实测是**左对齐**（24 位有效值在 bit31..8、低 8 位恒 0），
   而按 UAC2 条文写"右对齐"（bit23..0 + 符号扩展）。差一个字节就是 48dB：
   写死右对齐 → **全程削波**（第一版真机现象）；写死左对齐 → 几乎听不见。
   `usb_uac.c` 现在在首个**非静音**块按数据特征判一次（低字节恒 0 = 左对齐；
   bit31..24 是 bit23 的符号扩展 = 右对齐；都不是 = 主机发满 32 位）并锁定，
   结果进轨迹（`PCM_ALIGN`/`PCM_PEAK`）。**不要改回写死某一种**。
2. **UAC2 兼容性**：Windows 10/11、macOS、Linux 的内置 UAC2 驱动；极老的
   Windows 7 不支持 UAC2（只能改 UAC1 描述符，暂不做）。
3. **内部 RAM**：Bluedroid + A2DP Sink + AVRCP TG 与 UAC 类都不会同时运行，
   但静态量都占。实测看 `idfc size` 与 `MEM:` 日志；紧张时优先降
   `CONFIG_TINYUSB_MSC_BUFSIZE`。
4. **AVRCP 元数据**：不同手机推送时机差异大；界面显示空是正常降级。
5. **USB 声卡进入后不能退出**：与 USB 传歌一致（TinyUSB 一次性），重启回表世界。
6. **蓝牙接收模式进入后不能退出**：界面只提供"回到表世界"（用户 2026-11 选择）。
7. **点「USB声卡」后几声沙沙声随即重启（2026-11-24 已修）**：`iw_uac_start_task`
   由 `xTaskCreatePinnedToCore()` **动态**创建（栈在内部 RAM），却用
   `task_psram_delete_self()`（内部是 `vTaskDeleteWithCaps`）自删。动态任务没有
   静态栈/TCB 可回收，`xTaskGetStaticBuffers()` 返回 `pdFALSE`，于是命中 IDF
   `esp_additions/idf_additions.c:133`：
   ```
   assert failed: prvTaskDeleteWithCaps (xResult == pdTRUE)
   ```
   真机现象：点进去 → USB 栈装好（日志 "USB audio ready"）→ 播放任务已让 I2S
   起流、DAC 已 unmute → 启动任务收尾时 panic 复位，听感就是"几声沙沙声后重启"。
   **规则**：`task_psram_delete_self()` / `task_psram_delete()` 只能删
   `task_create_psram_stack()` 创建的任务；动态任务照旧 `vTaskDelete(NULL)`。
   同文件的 `iw_usb_start_task`（USB 传歌）本来就是 `vTaskDelete(NULL)`，所以
   传歌一直正常。
8. **电脑只出现「未知 USB 设备(设备描述符请求失败)」（2026-11-24 已修）**：UAC2 的
   控制选择子**在不同实体上数值重叠**（`audio.h`）：
   `FU_CTRL_MUTE=0x01` vs `CS_CTRL_SAM_FREQ=0x01`、`FU_CTRL_VOLUME=0x02` vs
   `CS_CTRL_CLK_VALID=0x02`。原实现只按选择子分派、没看实体 ID（`wIndex` 高字节），
   于是主机查时钟频率（4 字节）被当成静音回了 1 字节、设采样率被当成静音把 DAC
   静音了 → `usbaudio2` 校验不过、设备不进声音列表。
   **规则**：`tud_audio_set_req_entity_cb` / `tud_audio_get_req_entity_cb` 必须先按
   `UAC2_ENTITY_*`（FU=0x02 / Clock=0x04）分派，再按选择子处理。
9. **能出声但细碎爆音（2026-11-24 已修）**：USB OUT 软件 FIFO 原来只有
   `CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ = 1568`（196 帧 = **4 ms**）。主机包节奏
   /FIFO_COUNT 反馈环一抖就把它顶满或抽空，而 TinyUSB 的 `tu_fifo_write_n()` 满时
   **只写一部分、余下样本整段丢掉** → 等间隔掉样本 = 细碎爆音（低通 EQ 会把爆音
   "压闷"也是这个道理：它是样本级不连续，在数字域）。
   改成 **8192 B（1024 帧 = 21 ms）**，`tud_audio_feedback_params_cb` 的
   `fifo_count.fifo_threshold` 同步给半满（缓冲越深，FIFO_COUNT 的环增益
   `(max-nominal)/threshold` 越低，环越稳）。真机验证数据（每秒一条轨迹）：
   `FIFO_MIN≈500/1024`（稳定在阈值附近）、`SHORT_SEC=0`（I2S 从不短写）、
   `PCM_LEVEL` 0.08~0.54 满幅（无削波），改前听得出的爆音消失。
10. **USB 模式下的日志与调试**：这块板 USB-C 反插是串口（USB-Serial-JTAG）、正插是
    OTG，进 UAC 模式后串口立刻消失，枚举期日志全部丢失；`tools` 里的 coredump
    （`partitions.csv` 的 `coredump` 分区）只对 panic 有效。日常排查用
    `idfc build -qc USB_TRACE` → `main/core/system/usb_trace.[ch]` 把事件与每秒统计
    记进 RTC 不初始化内存，**下次开机（「回到表世界」重启即可，别掉电）**自动打到串口。
    轨迹里 `arg` 是 `实体<<8 | 控制选择子`；每秒统计见第 9 条。

---

## 8. 「更多功能」界面（2026-11 重构，FUTURE_PLAN #59 的最后一批）

界面上**不再出现"里世界/表世界"**（那是开发期叫法）：顶部标题是「更多功能」，
返回按钮是「回到播放器」。功能页由原来的一页九宫格改成**两页左右滑动**，
蓝牙接收与 USB 声卡不再各开一个全屏界面。

### 8.1 结构

```
s_root（透明，全屏）
├── tabview（2 页，隐藏顶部按钮条，内容容器铺不透明黑底）
│   ├── 第 1 页「更多功能」：3×3 九宫格
│   │     1 WiFi对时 / 2 USB传歌 / 3 蓝牙接收 / 4 USB声卡
│   │     9 回到播放器 / 其余空位（原 7 号 EQ 格已删除）
│   └── 第 2 页「播放控制」：默认封面 + 顶部标题栏 + 底部控制栏
└── 状态栏（ui/status_bar.c，半透明黑；作为 s_root 子对象，前置时不会被页面盖住）
    └── 下拉控制中心（ui/notification_panel.c，屏幕层，创建晚于 s_root）
```

### 8.2 两页的交互规则

- **第 2 页与播放器播放页逐项对齐**：标题栏 99 高、控制栏 144 高、75% 半透明黑、
  81×81 透明按钮（间距 8、图标 28px、播放键 32px）、按钮行中心偏移 -24。
- **没有进度条**：DAC 模式没有可拖的播放位置，进度条对象建了但 `HIDDEN`（保留版面），
  **左右时长文字也不显示**；**没有**"10 秒不活动自动隐藏标题栏/控制栏"。
- **底部没有 EQ / 回到播放器按钮**：回到播放器的入口只在功能页 9 号格。
  ⚠ 功能页原来的 7 号格「共享 DAC EQ / 选择 EQ」已于 2026-12-13 按用户要求删除：
  DAC EQ 仍按上次保存的 NVS 配置（`dac_eq*`）生效，只是不再有设置入口
  （播放器侧的 EQ 入口仍在 设置 → 蓝牙设置 页）。
- **音量不在这一页显示**：由下拉控制中心查看/调整，调节时在状态栏时间处短暂显示
  档位（复用 `ui/status_bar_show_volume()` → `ui/clock_display` 临时状态）。
- 进入蓝牙接收 / USB 声卡后：自动切到第 2 页；第 1 页除 EQ 与「回到播放器」外
  全部置灰（50% 透明），点它们只弹 Toast「已进入X，切换需重启」。
- USB 声卡模式下第 2 页三个控制按钮置灰（电脑在放歌，本机只能调音量/EQ）。

### 8.3 文案规则（用户 2026-11 逐条指定，别再自行加状态词）

| 模式 | 主标题 | 副标题 |
|---|---|---|
| 蓝牙接收 · 未连接 | 蓝牙接收 | 未连接 |
| 蓝牙接收 · 连上但没元数据 | 蓝牙接收 | 无媒体信息 |
| 蓝牙接收 · 有 AVRCP 元数据 | 歌曲名 | **只有艺术家**（AVRCP 给什么显示什么，空就留空） |
| USB 声卡 · 未枚举 | USB声卡 | 未连接 |
| USB 声卡 · 枚举但没开流 | USB声卡 | 已连接 |
| USB 声卡 · 正在播放 | USB声卡 | 48000 24bit |

播放/暂停状态**只用按钮图标**表达（▶ / ⏸），不写"播放中/已暂停"。

### 8.4 控制中心（借用表世界的那份实现）

`notification_panel_create(status_bar, cfg)` 增加 `notif_cfg_t`：

- `dac_mode = true` → 蓝牙开关与设置按钮**清掉 `CLICKABLE`** + 50% 透明
  （点了完全没反应：无 Toast、无按下高亮，LVGL 9 里没有 CLICKABLE 就不派发任何事件）；
- `volume_get/set/flush` → 音量竖条作用到 **DAC 当前档位**：
  蓝牙接收时走 `bt_sink_set_volume()`（顺带 AVRCP 绝对音量同步给对端），
  松手写 `dac_btvol`/`dac_uacvol`；**未进入模式时只改 DAC 当前档位、不落盘**
  （进入模式会被该模式记忆的音量覆盖）。拖动期间绝不写 NVS，500ms 定时器兜底补写。
- 亮度竖条与表世界完全一致（`display_set_brightness` + `config_store_set_brightness_deferred`）。

### 8.5 世界切换（重启）流程

- 表世界 → 更多功能：第 4 页「更多功能」格 → 确认弹窗（只说"切换需要重启，
  当前播放会停止"）→ 保存播放现场 → `player_controller_shutdown_audio_for_switch()`
  → 写 RTC 请求位 → 全屏「正在前往更多功能」+ `lv_refr_now()` → 400ms → `esp_restart()`。
- 更多功能 → 播放器：「回到播放器」（9 号格）→ 确认弹窗（USB 传歌中会提醒先安全弹出）
  → `usb_uac_stop()` / `bt_sink_stop()` → `audio_shutdown()`（CS43131 pop-free）
  → 全屏「正在回到播放器」→ `esp_restart()`。
- **加载帧的意义**：AMOLED 在 ESP 复位期间不会被清屏，这一帧会一直留到另一个世界
  画出第一帧，用户看不到黑屏中间态（用户 2026-11 提出的点子）。
- 调试用 quickconfig **`BOOT_TO_INNER`**（在 `app_main` 的世界分派点直接判成里世界，
  不写 RTC、不重启）；旧的 `SYNC_AUTOSTART`（表世界开机 2 秒后写请求位再重启）与
  Kconfig `FIRMWARE_SYNC_AUTOSTART` 都已删除。

### 8.6 拔掉 USB / 蓝牙停供后重复播放最后一小片（2026-11 已修）

I2S 通道默认 `auto_clear = false`：**供给一停，DMA 就把最后约 93 ms 的数据无限重发**。
里世界两个 DAC 模式都会踩到（拔线、电脑暂停、手机断链），表现为"一直重复最后收到
的那一小片音频"。修法：`audio.c` 建通道时 `chan_cfg.auto_clear = true`
（= IDF 6.1 的 `auto_clear_after_cb`，DMA 完成中断里把该缓冲清零），没数据时送静音。
开销是每 ~10ms 一次 4KB memset，可忽略。
