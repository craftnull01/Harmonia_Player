# Harmonia Player

面向 **FakePodNano Pro（ESP32‑S31 + CS43131）** 的开源音乐播放器固件。

ESP-IDF 6.1 · ESP32‑S31 · 460×460 AMOLED · CS43131 · 版本 `2.0.4.8`

> ⚠ 仅适用于 **FakePodNano Pro（ESP32‑S31 + CS43131 版）**，460×460 AMOLED 触摸屏、上下双物理按键、TF 卡槽、16MB Flash。
> 不适用于初代 **FakePodNano（ESP32‑S3）**，也不适用于 **PCM5102** 音频芯片版本。

---

## 主要特性

**播放与曲库**

- 支持 MP3、FLAC、OGG Vorbis、WAV、AAC‑LC（`.m4a` / `.aac`）。
- 文件夹浏览、歌曲列表、`.pl` 文本歌单；按数字 → 英文 → 中文拼音首字母 → 其它字符排序。
- `.npd` 元数据、内嵌/同目录 JPEG 封面；内置歌词、同目录 `.lrc`、`.ecov` 下 `.lrc`。
- 全部循环 / 单曲循环 / 列表循环；顺序播放；确定性随机播放（支持断点续播）。
- 歌词显示层：中英双行、淡入淡出、超宽行滚动、行高动画。

**界面与交互**

- 四页滑动主界面：目录 / 歌曲 / 正在播放 / 播放设置。
- 下拉控制中心：时间日期、电量、蓝牙、媒体信息、亮度/音量竖条、设置入口。
- **EVA 风格时钟表盘**：标准作战 / 紧急事态 / 初号机觉醒三套主题，背景 JPEG 嵌入固件、开机后台解码到 PSRAM；IMU 驱动双通道波形；低电量（<20% 且未充电）自动进入紧急事态。
- 播放设置页九宫格：播放模式 / 顺序随机 / 睡眠定时 / 歌词开关 / 音效方案 / 时钟 / 更多功能。

**音频硬件**

- CS43131 耳放 + I²S 输出。
- 输出模式：耳机、线路 1.73V、直通 1.73V（数字音量锁定 0 dB）。
- 耳机增益 0.5V / 1.0V / 1.73V；五档 DAC 过采样滤波；解除音量限制（高风险，需确认）。
- 内置音效方案：原声直出、润泽人声、古典交响。

**蓝牙**

- 经典蓝牙音频 A2DP Source（SBC 优先，AAC‑LC 兜底）。
- 最多保存 5 台设备，各自记忆音量与睡眠免打扰；已配对设备可主动回连。
- 打开蓝牙后 3 分钟未连接自动关闭；支持安静模式（保持连接进入低功耗）。

**更多功能**

- **USB 声卡**：UAC2 48kHz / 24bit 立体声，主机音量映射到 DAC 音量。
- **USB 传歌**：TinyUSB MSC，把 TF 卡作为 U 盘暴露给电脑。
- 「更多功能」与日常播放器是互斥运行分支，切换需重启，退出可以随时重启回到播放器。

**电源与续航**

- 时钟表盘锁屏；自动息屏、暂停播放自动关机、低电保护。
- Tickless idle + 目标低功耗态自动 light sleep；按键空闲时中断等待、活跃期 20ms 轮询。
- 电池健康保护（约 80%–90% 停止充电）；AXP2101 电量融合计算。

**可定制**

- 开机画面从 TF 卡读取 `/sdcard/pic/startup.jpg`（**必须 JPG**），无需重编固件。
- 系统字体为 font 分区的 NPF1 位图全字库；仓库提供纯 Python 字体/图标打包工具。

---

## 硬件要求

| 部件 | 规格 |
|---|---|
| 主控 | ESP32‑S31（RISC‑V，双核 320MHz + LP core） |
| Flash / PSRAM | 16MB Flash / 16MB Octal PSRAM（200MHz） |
| 屏幕 | CO5300 AMOLED，460×460，QSPI |
| 触摸 | CST820（I²C0） |
| 音频 DAC | CS43131（I²C1 + I²S1，24.576MHz 板载晶振） |
| 电源 / 时钟 | AXP2101（电源管理、电源键）、PCF85063A（RTC） |
| 加速度计 | QMI8658（时钟波形与姿态输入） |
| 存储 | TF 卡，SDMMC 4-bit，FAT32 / exFAT |

引脚映射、电气参数和原厂资料整理见 [`ideas_and_exps/reference_docs/hardware_v1.md`](ideas_and_exps/reference_docs/hardware_v1.md)。

---

## 快速上手

1. 准备一张 **FAT32 或 exFAT** 格式的 TF 卡，把 MP3 / FLAC / OGG / WAV / AAC 音乐拷进卡里（可任意建文件夹，`.` 开头的隐藏目录会被跳过）。
2. 插卡开机，设备首次会递归扫描音乐并生成曲库缓存 `/sdcard/.ecov/pldata.bin`。
3. 首次进入系统会出现「快速入门说明」引导页；点「不再提示」后跳过。
4. 左右滑动切换四个主页面，从屏幕顶部下拉打开控制中心，右上角齿轮进入设置。

### TF 卡目录

| 路径 | 说明 |
|---|---|
| 任意普通目录 | 音频文件：`.mp3` / `.flac` / `.ogg` / `.wav` / `.m4a` / `.aac` |
| `/sdcard/.ecov/pldata.bin` | 曲库缓存，自动生成，**不要手动编辑** |
| `/sdcard/.ecov/<相对路径>.npd` | 可选，歌曲元数据与提取封面（由电脑工具生成） |
| 同目录同名 `.lrc` 或 `/sdcard/.ecov/.../*.lrc` | 可选，UTF‑8、≤256KB 歌词；音频内置歌词优先 |
| `*.pl` | 可选，UTF‑8 文本歌单，每行一条相对 TF 卡根目录的音频路径 |
| 同目录 `cover.jpg` / `folder.jpg` 等 | 可选，JPEG 封面（不支持 PNG） |
| `/sdcard/pic/startup.jpg` | 可选，开机画面（JPG/JPEG，建议 460×460；不支持 PNG） |

> 完整说明、设置项、常见问题见 **[使用说明及注意事项.md](使用说明及注意事项.md)**。

### 按键

| 状态 | 操作 | 功能 |
|---|---|---|
| 亮屏 | 上键短按 | 音量 +1 |
| 亮屏 | 下键短按 | 音量 −1 |
| 亮屏 | 下键长按 | 音量 −10 |
| 亮屏 | 上键长按 | 关机 |
| 亮屏 | 上键 + 下键同时按 | 息屏（黑屏） |
| 息屏 | 上键短按 | 播放 / 暂停 |
| 息屏 | 下键短按 | 下一曲 |
| 息屏 | 下键长按 | 上一曲 |
| 息屏 / 时钟锁屏 | 上键 + 下键同时按 | 亮屏并退出锁屏，回到正常界面 |
| 上键长按 | 任意状态 | 关机 |

- 触摸：左右滑动换页；点击封面切换标题栏/播放控制显隐；下拉打开控制中心。
- 时钟锁屏显示时**单击屏幕只切换 NORMAL / AWAKENING 主题**，不重置时钟熄屏倒计时；单键无效（上键长按仍可关机）。
- 开机后 1.2 秒内的按键会被忽略，避免长按开机余波误触。

---

## 构建

### 环境要求

- **ESP-IDF 6.1**（当前工程固定目标 `esp32s31`，使用 RISC‑V 工具链）。
- Windows PowerShell / Linux / macOS 均可；确保已执行 IDF 环境激活。
- 生成字库需要 Python 的 **Pillow**：`python -m pip install pillow`。

> **exFAT 支持**：ESP-IDF 默认关闭 exFAT，需要编辑 IDF 本体
> `$IDF_PATH/components/fatfs/src/ffconf.h`，将 `FF_FS_EXFAT` 设为 `1`。
> 不修改时 exFAT 卡无法挂载；FAT32 卡不受影响。

首次配置时，ESP-IDF 组件管理器会按 `dependencies.lock` 恢复 `managed_components/`（LVGL 9.4.0、esp_audio_codec、TinyUSB 等），无需手动下载。

### 1. 生成系统字体

仓库不包含生成产物 `spiffs/system.npf`，构建前先运行：

```sh
python -m pip install pillow
python tools/font/npf_build.py --line-height 32 --base-line 7
```

该命令读取 `assets/font/system.ttf` 与 `assets/icons/*.png`，生成 `spiffs/system.npf`（NPF1 全字库 + 图标）及 `main/core/fonts/font_icons.h`。字体工具细节见 [`tools/font/README.md`](tools/font/README.md)。

### 2. 编译

```sh
# Release
idf.py -B build/release \
  -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.release" \
  -D "SDKCONFIG=build/release/sdkconfig" \
  build
```

Debug（性能监视/日志全开）：

```sh
idf.py -B build/debug \
  -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.debug" \
  -D "SDKCONFIG=build/debug/sdkconfig" \
  build
```

Windows 下也可以参考 `tools/_build_release.ps1`，但请先把脚本中的 IDF、Python、工具链路径改为本机路径。使用 `idfc` 的用户可直接执行 `idfc build -t release`。

### 3. 打包全量固件

```sh
python tools/make_full_firmware.py -t release --no-cdrom
```

产物：`dist/Harmonia_Player_release_full.bin`（16MB，包含 bootloader、分区表、app、字体）。

- 当前 `cdrom` 分区功能未使用，仓库不包含 `spiffs/cdrom.bin`，因此打包时加 `--no-cdrom`。
- 打包前必须已存在 `spiffs/system.npf`；`spiffs/system.npf` 是生成产物，已被 `.gitignore` 忽略。

更多分区布局和打包说明见 [`ideas_and_exps/FULL_FIRMWARE.md`](ideas_and_exps/FULL_FIRMWARE.md)。

---

## 烧录

### 全量固件（推荐）

```sh
esptool --chip esp32s31 -p COMx -b 460800 write-flash 0x0 dist/Harmonia_Player_release_full.bin
```

全量写入会清除 NVS（设置、蓝牙配对、播放状态等恢复默认）。全量固件包含正确的 bootloader、分区表和字体分区，适合首次烧录或升级。

### 只刷 app（保留设置与字库）

```sh
esptool --chip esp32s31 -p COMx -b 460800 write-flash 0x10000 build/release/Harmonia_Player.bin
```

仅用于已有正确 bootloader / 分区表 / 字体分区的设备。界面出现方框字时补刷字体：

```sh
esptool --chip esp32s31 -p COMx write-flash 0x600000 spiffs/system.npf
```

> **USB‑C 正反插**：设备 USB 接口一面是 USB 串口（烧录/日志），另一面是 USB 设备模式（USB 声卡/传歌）。如果电脑无法识别 USB 功能或串口，翻转插头重试。

---

## 目录结构

```text
.
├── main/                    # 固件源码
│   ├── core/                # 底层硬件、音频、解码器、存储、字体、图像、播放控制
│   └── ui/                  # LVGL 界面、时钟表盘、设置页、九宫格、控制中心
├── components/              # 本地组件与 IDF fork：AMOLED、触摸驱动、PSRAM/系统/spi_flash、解码库
├── assets/                  # 系统 TTF、图标 PNG、开源字体许可等素材
├── patches/                 # 托管组件构建期补丁（LVGL / TinyUSB / touch）
├── spiffs/                  # 字体替换规则；system.npf 为本地生成产物，不入库
├── tools/                   # 字体打包、全量固件打包、安装器等 PC 工具
├── related_project/         # Windows 端工具：MP3InfoScanner2、NightPlayerInstaller
├── ideas_and_exps/          # 设计文档、实测记录、踩坑调查
├── 使用说明及注意事项.md      # 完整用户手册
├── sdkconfig.defaults*      # ESP-IDF 配置事实源
├── partitions.csv           # 分区表
├── CMakeLists.txt           # 顶层构建配置（固定目标 esp32s31）
└── main/idf_component.yml   # 托管组件依赖
```

---

## 文档

| 文档 | 内容 |
|---|---|
| [`使用说明及注意事项.md`](使用说明及注意事项.md) | 完整用户手册：按键、界面、设置、蓝牙、USB、续航、注意事项、常见问题 |
| [`ideas_and_exps/FULL_FIRMWARE.md`](ideas_and_exps/FULL_FIRMWARE.md) | 全量固件组成、分区偏移、打包流程 |
| [`ideas_and_exps/FONT_PIPELINE_PYTHON.md`](ideas_and_exps/FONT_PIPELINE_PYTHON.md) | 纯 Python 字体打包链与 NPF1 格式 |
| [`tools/font/README.md`](tools/font/README.md) | 字库生成、图标烘焙、替换规则工具 |
| [`ideas_and_exps/BUILD_CONFIG.md`](ideas_and_exps/BUILD_CONFIG.md) | 构建配置与关键选项说明 |
| [`ideas_and_exps/IDF6_MIGRATION.md`](ideas_and_exps/IDF6_MIGRATION.md) | ESP-IDF 6.1 迁移记录（含 exFAT 与 PSRAM 注意事项） |
| [`ideas_and_exps/INNER_WORLD_DAC.md`](ideas_and_exps/INNER_WORLD_DAC.md) | USB 声卡 / USB 传歌（里世界 DAC 模式）设计 |
| [`ideas_and_exps/BLUETOOTH_AUDIO.md`](ideas_and_exps/BLUETOOTH_AUDIO.md) | 蓝牙音频架构与实现记录 |
| [`ideas_and_exps/MULTI_FORMAT_AUDIO.md`](ideas_and_exps/MULTI_FORMAT_AUDIO.md) | 多格式音频解码与封面 |
| [`ideas_and_exps/QYOS_AUDIO_PORT.md`](ideas_and_exps/QYOS_AUDIO_PORT.md) | 输出档位与音效方案移植说明 |
| [`ideas_and_exps/reference_docs/hardware_v1.md`](ideas_and_exps/reference_docs/hardware_v1.md) | 硬件引脚、外设与电气资料整理 |
| [`ideas_and_exps/OPEN_SOURCE_LICENSES.md`](ideas_and_exps/OPEN_SOURCE_LICENSES.md) | 第三方组件许可清单 |

---

## 注意事项

- **听力与设备安全**：
  - 「直通 1.73V」只用于接音箱或外置 DAC，**不要接耳机**；没有耳机放大和爆音保护。
  - 开启「解除音量限制」后满音量可达 0dB，并可能造成听力损伤；开启时设备会先静音，请降低外部音量后再调整。
  - 耳机增益 1.73V 仅建议高阻（≥600Ω）耳机使用；低阻耳机可能失真或损坏。
- **刷机**：本固件只适用于 ESP32‑S31 + CS43131 的 FakePodNano Pro；不要刷到 ESP32‑S3 或 PCM5102 硬件。升级优先使用全量固件。刷机时勿断电。
- **TF 卡**：扫描/写入/播放期间不要拔卡或断电；在电脑上编辑曲库后先安全弹出再插回；取卡前建议先关机。
- **开机图**：只支持 JPG/JPEG；PNG 不会被解码，找不到图片时黑屏正常开机。
- **字体分区**：字体不在 app 内；使用全量固件或单独刷 `spiffs/system.npf`。未刷字体时回退精简字库，非 ASCII 字符可能显示为方框。
- **USB 传歌**：先在电脑上安全弹出磁盘，再退出模式或拔线，避免 FAT 损坏。
- **低电 / 自动关机**：开机 <2% 未充电会提示后关机；使用中 <5% 持续 60 秒自动关机；息屏未播放超过 10 分钟会自动关机（可在配置中关闭或调整）。
- **电池健康保护**：长期开启会让电量不到 100%，属正常现象；建议定期关闭保护充满一次校准电量。

---

## 许可证

本项目采用 **MIT + Unlicense 混合许可**：

- 播放器应用层（界面、操作逻辑、播放逻辑、曲库、文档等）保持 **MIT**。
- 底层硬件驱动、通用能力、音频处理框架、蓝牙/USB 音频、字体打包脚本、电脑版安装器工具等按 **Unlicense（公共领域）** 发布。
- 第三方组件（解码库、LVGL、ESP-IDF 等）保留各自许可。

详见 [`LICENSING.md`](LICENSING.md)、[`LICENSE`](LICENSE)、[`LICENSES/Unlicense.txt`](LICENSES/Unlicense.txt)；逐文件声明见 [`REUSE.toml`](REUSE.toml)。

## 致谢

感谢 NightPlayer / FakePodNano 生态上游与 ZYFDroid 的开源工作，以及 ESP-IDF、LVGL、minimp3、dr_flac、Tremor / libogg、Helix AAC、ESP Audio Codec、TinyUSB、esp-dsp 等所有开源组件和字体素材的作者。

---

*当前固件版本：`2.0.4.8`。界面按钮与行为以实际固件为准，完整操作说明以 [使用说明及注意事项.md](使用说明及注意事项.md) 为准。*
