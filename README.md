![FAKE POD NANO PRO S31](docs/images/fake-pod-nano-pro-s31.png)

## 简介

FAKE POD NANO PRO 是 OSPTEK 推出的口袋 Hi-Fi 开发套件，本仓库对应 ESP32-S31 版本（FAKE POD NANO PRO S31）。

整机以 ESP32-S31 为主控，搭载 Cirrus Logic CS43131 解码耳放芯片和一块 460 × 460 圆角 AMOLED 触摸屏。它可以从 TF 卡播放 MP3 / FLAC 本地音乐，有线输出按音源采样率直通、不重采样；也可以作为 USB 声卡、USB 读卡器，或作为蓝牙音频接收端 / 发送端使用。机身为 CNC 阳极氧化铝外壳。

## 典型用途

- 便携本地音乐播放器
- USB 解码耳放
- 蓝牙音频接收器 / 发射器
- 视频、图片、电子书等多媒体小终端
- 基于 ESP32-S31 的音频与图形界面二次开发

## 硬件规格

| 项目 | 参数 |
| --- | --- |
| 主控 | ESP32-S31（支持经典蓝牙音频、PPA 硬件图形加速） |
| 显示屏 | 460 × 460 AMOLED，CO5300 驱动，QSPI 接口 |
| 触摸 | CST820 电容触摸 |
| 音频 | Cirrus Logic CS43131 DAC + 耳放，硬件音量控制，24.576 MHz 晶振；本板最高 96 kHz |
| 存储 | TF 卡（4-bit SDMMC） |
| 麦克风 | PDM 麦克风 |
| 惯性传感器 | QMI8658 六轴 IMU（加速度计 + 陀螺仪） |
| 电源管理 | AXP2101 |
| RTC 时钟 | PCF85063 |
| USB | 正反插：默认方向为 USB 串口（日志、烧录），翻面后为 USB 声卡（UAC）/ USB 存储（MSC） |
| 按键 | 上方电源键（AXP2101）、下方按键（GPIO） |
| 外壳 | CNC 阳极氧化铝 |

# Harmonia Player

> 当前正式版本：**Harmonia Player v3.1.7**（2026-12-29） · [发布说明](RELEASE_NOTES_3.1.7.md)

基于 ESP32-S31 / FakePodNano Pro 的 Harmonia Grid 4.0
界面与音频优化工程。硬件、分区、字体包和原始播放器模块沿用上游，界面层重写为
460×460 暖纸底 / 墨黑 / 信号橙的风格，并使用中文界面与四套本地点阵字库。
播放页中央频谱随 33ms 主定时器实时刷新：Q4 定点平滑、独立重力峰值帽与局部
像素重绘；底部波形保持 220ms 门槛步进（实际约 231ms / 4.3Hz）。主 UI 定时器
保持 33ms，音频解码与播放路径独立运行。

播放页手势：
上缘下滑拉出控制中心，控制中心内任意位置上滑收回；
左缘右滑拉出曲库抽屉，仅从右侧露出的抽屉外区域左滑收回；
下缘上滑拉出歌词，歌词内任意位置下滑收回。
三个抽屉均双向实时跟手：正向拉开超过 130px 松手展开；已展开后反向推回超过115px 松手收回，未超过阈值（含拖到一半再反向拉回）则弹回完全展开。
控制中心与歌词的55px反向边缘热区只需3px即可起手；曲库内部横滑与点击露出区不再返回。

主界面当前为「格式 / 标题 / 电量」三格信息：小标题贴各自区域左上角，格式与歌曲
主信息放大到 1.5 倍。格式区第一行显示当前编码，第二行显示 `24bit/44.1kHz`；
曲名去掉扩展名、超长时横向滚动，第二行的 TRACK 与格式详情在各自区域底部对齐。
电量只保留真实百分比，不再显示充放电状态。频谱脚注和滤波/增益已移除，时间字号
放大 30%。上一首 / 播放 / 下一首是同一中轴上的 70 / 84 / 70px 墨黑方框，框就是
点击区；音量数字与下一首等高中轴对齐并贴右栏左侧，不带百分号。
曲库的「文件夹 / 全部曲目」页签放大 1.5 倍，默认进入全部曲目，歌曲行删除了右侧
目录路径并将标题列向右加宽。歌词删除顶部歌曲信息，整屏居中滚动；中英混排按参考
在首个汉字前换行，同一句行距 2px、相邻两句间隔 18px，长句按实际高度自动折行。
控制中心顶部为大号时间、半字号中文日期和右侧百分比电量。日期下方三格为蓝牙、
播放模式（随机 / 顺序 / 单曲）和音效（原声 / 流行 / 古典，复用既有音效预设），
整格点击切换并实时刷新；蓝牙是二态开关，使用统一橙/黑滑块，播放模式与音效是
多选状态，仅用文字表达当前值。底栏为设置、睡眠（关 / 15m / 30m / 45m / 60m /
120m）、输出（耳机 / 线路）和时钟，点时钟进入 EVA 待机表盘；自动息屏也先进入
表盘。睡眠倒计时只受切换时长或关闭影响，不受其它操作干扰。

点「设置」进入 Harmonia 系统设置：固定 3×3 九宫格提供播放、音频输出、蓝牙、
显示、电源管理、主题、飞地、关于八个入口；子页统一为中文标题 + 英文副标题 +
右侧方框返回键，所有选项都接真实的音频/显示/电源/存储后端。全界面所有二态
开关（确定性随机、解除音量限制、蓝牙、电池健康保护）统一为 35×17 的方角滑块：
开启是信号橙实心轨道 + 靠右白块，关闭是空心墨线轨道 + 靠左黑块（夜墨主题跟随
主题取色），点击仍作用于整行或整格。首次开机的「快速入门说明」已移除，用户直接
进入主界面；开机只恢复上次歌曲与进度，默认保持暂停，不自动出声。

安全飞地支持 `USB声卡`、`USB存储`、`录音机` 与 `Wi-Fi传歌`：录音机从板载 PDM 麦克风采集
16 kHz 单声道 IMA-ADPCM WAV，保存到 SD 卡根目录的 `record/`，支持暂停、续录、
列表点播、进度拖动和删除。WiFi 传歌会开启本地热点 `Harmonia-HiFi`，用手机
扫码连接后在浏览器访问 `http://192.168.4.1`，即可把 FLAC / MP3 / WAV / AAC /
OGG / M4A / LRC 文件上传到 SD 卡根目录，并可在网页中查看或删除这些文件。
待机表盘提供「黑胶唱机 / 标准作战 / 初号机觉醒」；
黑胶唱机以秒点、分点和当前小时刻度显示时间，且不参与点击轮换。

v3.1.5 修复蓝牙开关的生命周期和音频内存余量：关闭蓝牙时先等 A2DP Source 真正
反初始化完成，再关闭协议栈；启动失败会正确回滚开关状态。LVGL 绘制缓冲调至
屏幕高度的 1/16，为蓝牙控制器、SD 卡与音频让出 DMA 内存。真机复测播放在线
5 秒发送 202 包，丢包、错误、欠载均为 0，播放中关蓝牙及连续三次开关均正常。

## 文档

- [交互界面、频谱通路与验证记录](ideas_and_exps/HARMONIA_UI_AUDIO.md)

## 构建

本机通过 `G:\work\esp\activate-idf.ps1` 激活 ESP-IDF 6.1 工具链，在本目录执行：

```powershell
. 'G:\work\esp\activate-idf.ps1'
$env:PYTHONUTF8 = '1'

# release（显式把 SDKCONFIG 放到目标目录，并每次指定 release defaults，
# 避免根目录已有 sdkconfig 的开关覆盖 release 配置）
python "$env:IDF_PATH\tools\idf.py" -B build/release `
  -DSDKCONFIG=G:/work/Harmonia_Player/build/release/sdkconfig `
  -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.release" build
```

本项目只构建并输出 release 固件，不输出 debug 固件。产物为
`build/release/Harmonia_Player.bin`。**v3.1.3 起分区表有变化**：为容纳 Wi-Fi
传歌（热点、HTTP 服务和二维码），factory 区由 `0x400000` 扩为 `0x5F0000`。
从 v3.1.2 或更早版本升级时不能只写旧布局下的应用；请整片刷写完整镜像，或
先写新分区表、再写应用（后者保留 NVS 设置与位于 `0x600000` 的字体分区）：

```powershell
python -m esptool --chip esp32s31 -b 460800 -p COM3 `
  write-flash 0x8000 build/release/partition_table/partition-table.bin
python -m esptool --chip esp32s31 -b 460800 -p COM3 `
  write-flash 0x10000 build/release/Harmonia_Player.bin
```

新分区表下的后续同版本小更新仍可只写 factory 区。新设备、完整恢复或不确定
当前分区表时，优先刷写下方完整固件；从 `0x0` 整片写入会清空 NVS 设置。

首次给全新设备刷机时，还须按上游文档写 bootloader、分区表与
`spiffs/system.npf`；只更新本工程固件时不需要重刷字体或 NVS。

### 完整固件（每次交付都要输出）

每次修改完成并按 release 构建、真机验证后，在项目根目录执行：

```powershell
$env:PYTHONUTF8 = '1'
python tools/make_full_firmware.py
```

脚本从 `build/release/flasher_args.json` 与 `partitions.csv` 读取真实偏移，
把 bootloader、分区表、`Harmonia_Player.bin` 和 `spiffs/system.npf` 合并为
16 MiB 的 `dist/Harmonia_Player_release_full.bin`，同时校验魔法数、数据段、
字体、未使用区域并输出 `.sha256`。未使用的 `cdrom` 与 `coredump` 区域保持
0xFF。完整镜像从 `0x0` 整片烧录会清空 NVS（设置恢复默认）；播放列表在 SD 卡，
不受影响：

```powershell
python -m esptool --chip esp32s31 -b 460800 -p COM3 write_flash 0x0 dist\Harmonia_Player_release_full.bin
```

## 关键源文件

- `main/ui/main_ui.c`：Harmonia Grid 4.0 界面、手势、浮层与数据接线。
- `main/ui/app.c`：UI 启动入口。
- `main/ui/harmonia_fonts/`：中文 16px、数字 48px、等宽 14px、微型 10px 字库及 NPF 全字库兜底。
- `main/core/hardware/audio/harmonia_spectrum.c/.h`：PCM 只读采样与 26 段 FFT。
- `main/core/hardware/audio/audio.c`：音频写入前挂接采样点。
- `main/core/hardware/audio/mp3_player.c`：解码/播放任务优先级。
- `components/harmonia_wifi_transfer/`：本地热点、HTTP 文件管理/上传与 Wi-Fi 任务封装。
- `main/ui/wifi_transfer_ui.c/.h`：安全飞地内的 WiFi 传歌页面、双二维码、进度与返回确认。
- `partitions.csv`：v3.1.3 起的分区布局（factory 扩容；NVS、字体分区保留原位）。
