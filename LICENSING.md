# 许可证说明（Licensing）

本项目采用 **MIT + Unlicense 混合许可**：**播放器应用层**（界面、操作逻辑、播放逻辑、
音乐库/封面/播放列表、文档等）保持 **MIT**；**底层硬件驱动、通用能力、
音频处理框架、蓝牙、USB 音频、WAV 读取、字体打包脚本、电脑版一键刷入工具的代码/配置/文档**
采用 **Unlicense**（公共领域）。安装器里的 **NightPlayer 图标、界面素材、设计稿与界面截图
是品牌资产，仍按 MIT**。

一句话记法：

> **想做自己的固件？底层驱动和音频框架尽管拿走（Unlicense，无需署名）。
> 想给自己的设备做安装器？安装器的代码与文档尽管拿走（Unlicense）；
> NightPlayer 的图标/图片/设计稿是 MIT（换成自己的素材即可）。
> 想复用播放器的界面/交互/播放逻辑？请保留 MIT 版权声明。**

`LICENSE` 仍是 MIT 正文；Unlicense 正文在 `LICENSES/Unlicense.txt`。
机器可读的逐文件声明见根目录 `REUSE.toml`，可运行
`python tools/license/spdx_check.py` 自查。

> 本文件本身是文档，按 MIT 分发（仓库里 `*.md` 都是 MIT，例外是安装器目录里的
> `README.md` 与 `REUSE_GUIDE.md`——它们随安装器按 Unlicense 分发）。

---

## 1. 为什么这样分

- **底层代码复用价值最高**：CS43131 / I²S / RTC / PMU / 屏幕旋转 / 蓝牙 / USB 声卡
  这些驱动和通用能力，别人做自己的播放器固件时可以直接拿去用。Unlicense 不要求署名，
  也不要求开源衍生作品，最符合"鼓励别人用这些代码开发自己的固件"的目标。
- **播放器特色用 MIT，同样鼓励二次开发**：界面设计、操作逻辑、播放逻辑、歌单/封面/扫描策略
  都可以自由使用、修改、再发布甚至商用；MIT 与 Unlicense 一样鼓励二次开发，唯一要求是
  **声明原作者与原始项目**（保留版权与许可声明）。
- **第三方不动**：解码库、组件、原厂移植层继续按它们自己的许可分发（见 §4）。

---

## 2. 精确范围

### 2.1 Unlicense（公共领域，无需署名）

| 路径 | 内容 |
| --- | --- |
| `main/core/hardware/axp2101.[ch]`、`battery.[ch]`、`boot_reason.[ch]`、`button_service.[ch]`、`display.[ch]`、`rtc.[ch]`、`touch.[ch]` | PMU / 电池 / 开机原因 / 按键 / 显示 / RTC / 触摸驱动 |
| `main/core/hardware/audio/audio.[ch]`、`cs43131.[ch]`、`eq.[ch]`、`resampler.[ch]`、`mp3_player.[ch]`、`bt_audio.[ch]`、`bt_a2dp_encoder.[ch]` | 音频处理框架：I²S 输出路由、CS43131、EQ、重采样、播放引擎、蓝牙音频输出与 SBC/AAC 编码 |
| `main/core/hardware/bt/bt_stack.[ch]`、`bt_service.[ch]`、`bt_sink_service.[ch]` | 蓝牙底座 / A2DP Source / A2DP Sink |
| `main/core/audio_decoders/wav_decoder.[ch]` | WAV（RIFF/WAVE）读取与位宽转换（**仅 WAV**；其余解码见 §2.2） |
| `main/core/audio_decoders/audio_codec_registry.[ch]` | 解码统一门面 + 静态注册表 + 各格式包装层（各格式实现本身的许可见 §2.2 / §3） |
| `main/core/music/lyrics.[ch]` | LRC 歌词文件查找/读取/解析、双行合并（**通用能力**；播放页歌词层 UI 见 §2.2） |
| `main/core/system/fw_switch.[ch]`、`usb_device.[ch]`、`usb_msc.[ch]`、`usb_uac.[ch]`、`usb_trace.[ch]` | RTC 世界切换、USB 设备栈 / MSC / UAC2 / 追踪 |
| `main/usb_tusb_config/tusb_config.h` | TinyUSB UAC2 配置 overlay |
| `main/core/storage/bt_store.[ch]`、`config_store.[ch]` | 蓝牙配对存储、NVS 配置读写（通用能力） |
| `main/core/network/wifi_time_sync.[ch]` | WiFi 对时 |
| `main/core/utils/deep_worker.[ch]`、`fake_shutdown.[ch]`、`mem_trace.[ch]`、`monkey_test.[ch]`、`performance_monitor.[ch]`、`power_service.[ch]`、`task_psram.[ch]` | 通用任务/电源/调试基础设施 |
| `main/core/ui/click_wheel.[ch]`、`lvgl_mem.[ch]`、`lvgl_ppa_accel.[ch]`、`lvgl_ppa_rotate.[ch]`、`touch_test.[ch]`、`virtual_list.[ch]` | 屏幕旋转、PPA 混合、LVGL 内存、虚拟列表、ClickWheel 构件、触摸测试 |
| `main/core/fonts/font_npf.[ch]`、`system_font.[ch]` | NPF 字体解析/加载（字体**渲染**；字体数据见 §4） |
| `tools/font/*.py` | 字体打包脚本（TTF→NPF1、图标烘焙、替换规则、校验） |
| `related_project/NightPlayerInstaller/**`（除下面的品牌素材）、`tools/pack_installer.py` | 电脑版一键刷入工具的**代码/配置/文档**：C#/WPF 安装器源码、`branding.json`、README、`REUSE_GUIDE.md`、安装包打包脚本 |

> 解码器的**格式包装层目前全部写在 `audio_codec_registry.c` 内**（随该文件按 Unlicense）。
> 如果以后把某个格式的包装层拆成独立文件，拆出去的文件按 **MIT** 处理并登记到 §2.2
> （只有注册表本体保持 Unlicense）。

这些文件**文件头都有两行 SPDX**：

```c
// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense
```

### 2.2 MIT（保持原许可，文件不改）

| 路径 | 内容 |
| --- | --- |
| `main/ui/**` | 全部界面：主页/目录/歌曲/正在播放（含播放页歌词层）/播放设置、控制中心、状态栏、设置菜单、九宫格、更多功能页、按键映射、Toast、弹窗 |
| `main/core/player/**` | 播放控制、循环、断点续播、无限确定性随机 |
| `main/core/music/**` | `.npd` 元数据、封面读取（内嵌/同目录/默认图）；`lyrics.[ch]` 除外（见 §2.1） |
| `main/core/image/**` | 封面 JPEG（硬件/软件）、默认封面素材与 RGB565 渲染 |
| `main/core/fonts/font_icons.h` | 图标码位表（界面素材，生成物） |
| `related_project/NightPlayerInstaller/assets/**`、`.../NightPlayerInstaller/Assets/**`、`fakepodnano_installer_artdesign.pptx`、`.../docs/**` | 安装器里的 NightPlayer 品牌素材：`icon.ico`、品牌图、接线示意图、设计稿 pptx、界面截图（**品牌资产，仍按 MIT**） |
| `main/core/hardware/sd_card.[ch]`、`pldata.[ch]` | SD 卡、播放列表缓存 |
| `main/core/storage/playlist*`、`config_slots.[ch]`、`cdrom_tool.[ch]` | 播放列表扫描/存储、配置槽位、CDROM 工具 |
| `main/core/system/inner_world_app.[ch]` | 「更多功能」应用装配（WiFi/USB/DAC 模式入口） |
| `main/core/audio_decoders/aac_decoder.[ch]`、`adts_parser.[ch]`、`mp4_demux.[ch]` | AAC/ADTS/MP4 解析与格式会话（**解码相关不改许可**） |
| `main/core/ui/global_style.[ch]` | 全局界面样式/跑马灯节奏（界面设计） |
| `main/core/utils/sleep_timer.[ch]`、`quiet_mode.[ch]` | 睡眠定时、安静模式（播放器操作逻辑） |
| `main/main.c`、`main/CMakeLists.txt`、`main/Kconfig.projbuild`、`main/idf_component.yml` | 入口装配与构建配置 |
| `tools/**`（除 `tools/font/*.py` 与 `tools/pack_installer.py`） | 全量固件打包、cdrom 打包、许可检查工具 |
| `related_project/MP3InfoScanner2/**` | 电脑端信息扫描工具（`NightPlayerNanoInfoScanner`，纯 C#） |
| `README.md`、`AGENTS.md`、`CHANGELOG.md`、`LICENSING.md`、`ideas_and_exps/**`、`tools/font/README.md` | 文档 |
| `assets/icons/**`、`readme_res/**`、`EQ文件计算表格.xlsx`、`spiffs/font_replacement.csv` | 界面素材、文档图片、数据表 |
| `CMakeLists.txt`、`partitions.csv`、`sdkconfig.defaults*`、`idfc_buildconfig.json`、`dependencies.lock`、`.gitignore`、`.clangd`、`StartIDFCServer.cmd`、`REUSE.toml` | 构建/仓库配置 |

这些文件**不加 SPDX 头**（保持原样），由 `REUSE.toml` 按路径统一声明为 MIT。

### 2.3 例外：原厂 `lvgl_port.[ch]`

`main/core/ui/lvgl_port.[ch]` 来自原厂固件适配，**来源许可未单独声明**。
本次**不改动、不纳入**本项目的 MIT/Unlicense 授权，在 `REUSE.toml` 中标记为
`LicenseRef-Unknown`。若要把它也放开，需先确认其来源与授权。

---

## 3. 第三方组件的许可不变

| 组件 | 位置 | 许可 |
| --- | --- | --- |
| RealNetworks Helix AAC | `components/libhelix-aac/` | RPSL-1.0 / RCSL-1.0 |
| libogg / Tremor | `components/libogg/`、`components/tremor/` | BSD-3-Clause |
| minimp3 | `main/core/audio_decoders/minimp3*.{h,c}` | CC0-1.0 |
| dr_flac | `main/core/audio_decoders/dr_flac*.{h,c}` | Unlicense / MIT-0 |
| TinyUSB UAC2 描述符模板 | `main/core/system/uac_descriptors.h` | MIT（HiFiPhile） |
| QSPI AMOLED / 触摸驱动 | `components/esp_lcd_qspi_amoled/`、`components/esp_lcd_touch_*/` | Apache-2.0 |
| ESP-IDF fork（psram/system/spi_flash） | `components/esp_psram/`、`esp_system/`、`spi_flash/` | Apache-2.0 |
| 托管组件补丁 | `patches/lvgl_fast_mem_decl/`、`patches/esp_tinyusb_audio_psram/` | MIT（LVGL / TinyUSB） |
| 触摸框架补丁 | `patches/esp_lcd_touch_deps/` | Apache-2.0 |
| 系统字体 Droid Sans Fallback | `assets/font/system.ttf`、`main/core/fonts/system_*_font.c`、`spiffs/system.npf` | Apache-2.0（字体栅格化产物） |
| esp_audio_codec / LVGL / TinyUSB / ESP-IDF 等 | `managed_components/`（不入库） | 各自许可（`esp_audio_codec` 为 Espressif Modified MIT） |

固件里的「设置 → 关于 → 第三方组件」列出了实际编入镜像的组件与许可证正文；
对应文档是 `ideas_and_exps/OPEN_SOURCE_LICENSES.md`。

---

## 4. 驱动/组件里的"自写文件"

以下文件位于第三方目录，但**是本项目自己写的**，按 MIT 处理（不改、不加头）：

- `components/libogg/CMakeLists.txt`
- `components/libogg/include/ogg/config_types.h`
- `components/libogg/include/ogg/ogg_alloc.h`
- `components/libogg/src/ogg_psram_alloc.c`
- `components/tremor/CMakeLists.txt`
- `components/libhelix-aac/CMakeLists.txt`
- `components/libhelix-aac/include/Arduino.h`

上游逐字未改的源码保持原许可，**不要**给它们加本项目的 SPDX 头。

---

## 5. 机器可读声明与检查

### 5.1 规则

- **只有 Unlicense 文件**在文件头写 SPDX（两行，见 §2.1）；
- 安装器目录（`related_project/NightPlayerInstaller/`）同时登记两条 annotation：
  代码/配置/文档 **Unlicense**、品牌素材 **MIT**（`assets/**`、`Assets/**`、
  `docs/**`、设计稿 pptx）。素材是二进制写不了注释，只能靠 annotation；
  源码/文档则同时带 SPDX 头（复制出仓库后仍能自证）；
- 其余所有文件（MIT / 第三方 / 原厂 / 素材）由根目录 **`REUSE.toml`** 按路径声明；
- `REUSE.toml` 的匹配规则：**最长路径模式优先**；同一文件被两条同长度模式命中且许可
  不同 → 视为矛盾；文件头与 `REUSE.toml` 的许可不一致 → 视为矛盾；
- 不能写注释的文件（`.png` / `.npf` / `.csv` / `.json` / `.xlsx` / `.ttf`）只能靠
  `REUSE.toml` 声明。

### 5.2 检查工具

```powershell
python tools/license/spdx_check.py          # 检查：未标注、矛盾、未知标识
python tools/license/spdx_check.py --json   # 机器可读输出
```

检查范围是 **`git ls-files --cached --others --exclude-standard`**（即未被
`.gitignore` 忽略的文件），会排除 `LICENSES/` 与 `LICENSE`/`COPYING*` 等许可正文。
发现问题的退出码为 1，可直接接进 CI。

---

## 6. 固件内的声明

固件「设置 → 关于 → 第三方组件」里，本固件现在有两条：

- `FakePodNanoNightPlayer（应用层）` → MIT
- `FakePodNanoNightPlayer（底层）` → Unlicense

Unlicense 正文直接内置在固件里（`main/ui/settings/settings_page_license.c`），
不依赖 SD 卡或网络。

---

## 7. 新增文件怎么标

| 新文件类型 | 做法 |
| --- | --- |
| 底层驱动 / 通用能力 / 音频框架 / 蓝牙 / USB / WAV | **建议 Unlicense**：文件头加两行 SPDX（照抄邻居） |
| 电脑版安装器 / 可跨项目复用的桌面工具 | **代码/文档建议 Unlicense**（annotation + SPDX 头）；**图标与品牌素材按 MIT**（沿用 §2.2 的默认规则即可） |
| 界面 / 操作 / 播放逻辑 / 音乐库 / 文档 / 工具 | MIT：放在已被 `REUSE.toml` 覆盖的目录即可，不需要加头 |
| 第三方代码 | 保持上游许可；在 `REUSE.toml` 里加一条 annotation，**不要**改它的头 |
| 不能写注释的素材 | 在 `REUSE.toml` 里加 annotation |

**后续开发新的底层功能，也建议按 Unlicense 提交**——这样别人拿去写自己的固件时
不需要逐个文件确认授权。新增 Unlicense 文件后跑一次 `spdx_check.py` 即可。

---

## 8. 贡献者与历史

- 2026-11-26 之前，仓库整体是 MIT。本次把上述底层文件改为 Unlicense 已征得
  相关贡献者 **sAkura-IO** 的同意（其多格式音频/曲库发现 PR 的代码仍在
  `mp3_player`、`audio`、`eq.h`、`power_service`、`task_psram.h`、
  `performance_monitor.c` 中，这些文件头同时保留他的版权行）。
- 2026-11-30 把电脑版一键刷入工具的**代码/配置/文档**（`related_project/NightPlayerInstaller/`
  的源码、`branding.json`、README、`REUSE_GUIDE.md`，以及 `tools/pack_installer.py`）
  从 MIT 改为 **Unlicense**：它是可跨项目复用的部分，改成公共领域后别人可以直接拿去做
  自己设备的安装器（改配置 + 换图标/图片即可）。**NightPlayer 的图标、界面素材、设计稿
  pptx 与界面截图仍是 MIT**（品牌资产，不随工具一起放开）。
- 2026-12-04 新增歌词功能：`main/core/music/lyrics.[ch]`（读取/解析）按 **Unlicense**；
  `main/ui/now_playing_lyrics.[ch]`（播放页歌词层）保持 **MIT**；电脑版扫描工具
  （`related_project/MP3InfoScanner2/**`）**保持不变，仍按 MIT**。
- 更早的发布版本（git 历史 / 旧固件）仍按当时的 MIT 分发；MIT 不可撤回，
  旧版本继续有效。
- 贡献者 **leosongyyy** 引入的 AAC/exFAT/cassette 代码目前已被重写或删除，
  现存代码中已无其行；其贡献记录保留在 git 历史与文档中。

---

## 9. 常见问题

**Q：我拿底层的 `cs43131.c` / `bt_sink_service.c` 做自己的固件，要署名吗？**
不用。Unlicense 不要求署名、不要求开源衍生作品。

**Q：我想把 `related_project/NightPlayerInstaller/` 改成自己设备的安装器，要署名吗？**
代码、配置、文档（含 `REUSE_GUIDE.md`）与打包脚本是 Unlicense，**不用署名**；
但安装器里的 NightPlayer **图标、界面素材、设计稿与界面截图是 MIT**——继续用它们就要保留
版权与许可声明，换成你自己的素材则不受此限制。步骤见
`related_project/NightPlayerInstaller/REUSE_GUIDE.md`。

**Q：我抄了 `main/ui/**` 的界面布局呢？**
MIT 要求保留版权声明与许可正文（`LICENSES/MIT.txt`）。

**Q：为什么 `audio_codec_registry.c` 是 Unlicense，而 `aac_decoder.c` / `mp4_demux.c` 还是 MIT？**
注册表门面、包装层与调度属于音频处理框架，按 Unlicense；AAC/ADTS/MP4 解析与 Helix
组件保持原许可（第三方库不动）。若以后把某个格式的包装层拆成独立文件，拆出去的文件按 MIT。

**Q：`lvgl_port.c` 为什么不在两种许可里？**
它是原厂固件适配文件，来源许可未声明；本项目无权单方面重新授权。
