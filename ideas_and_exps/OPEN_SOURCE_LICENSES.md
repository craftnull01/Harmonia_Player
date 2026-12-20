# 第三方组件（固件内许可清单）

> 2026-11-17 实现；2026-11-24 补 `esp_audio_codec` 与本地显示/触摸组件；
> 2026-11-25 移除 BASS 条目（电脑版工具 v2 改为纯 C# 实现）；
> 2026-11-26 本固件拆成「应用层 MIT / 底层 Unlicense」两条，共 **19 项**。
> 入口：**设置 → 关于 →「第三方组件」**。

## 1. 是什么

表世界固件的「关于」页新增一个全屏对话框，列出固件里实际用到的第三方开源
组件及各自的**许可证全文**（英文原文）。内容全部**硬编码在固件里**
（`main/ui/settings/settings_page_license.c`），不依赖 SD 卡或任何分区——
换卡、无卡、字体缺失都能正常查看。

为什么要做：MIT / BSD-3-Clause / Apache-2.0 / RPSL / Espressif Modified MIT 都要求
**二进制分发**时保留版权声明与许可文本（Apache-2.0 还要求给出许可证副本），固件
作为二进制发布，必须在设备上（或随附文档中）提供这些声明。

> 本固件自 2026-11-26 起是 **MIT + Unlicense 混合许可**（仓库说明见
> `LICENSING.md`）：应用层（界面/操作/播放逻辑、音乐库、文档）是 MIT；
> 底层（硬件驱动、音频框架、蓝牙、USB、WAV 读取、字体脚本）是 **Unlicense**。
> 所以清单里本固件有两条，底层正文用 `LIC_UNLICENSE` 表。

> ⚠ `esp_audio_codec` 用的是 **Espressif Modified MIT**（`LicenseRef-Espressif-Modified-MIT`），
> 不是标准 MIT：只允许与乐鑫产品一起使用，禁止把源码/二进制再分发到非乐鑫平台。
> 该组件以预编译库形式提供（`managed_components/` 不入库），固件内条目是最终用户
> 唯一能看到这份声明的地方，**不要删**。

> ⚠ **BASS 已从清单移除（2026-11-25）**：电脑版扫描工具 v2
> （`related_project/MP3InfoScanner2/`，纯 C# / WPF）不再内嵌 BASS，因此固件
> 不再需要披露它。**旧版本仍在使用 BASS**：v1 工具（WinForms）内嵌
> BASS / BASS.NET / BASS Tags（Un4seen Developments，闭源），**仍包含 v1 exe 的
> 旧固件镜像 / 旧 cdrom 分区**继续受原许可约束——**非商业免费，商业分发需向
> un4seen 购买授权**。仅分发本项目源码、或只分发 2026-11-25 之后的新镜像，
> 不受该限制影响；v1 源码与许可原文见 git 历史。

## 2. 界面形态

- **全屏**对话框（460×460 铺满，纯黑背景），**底部没有按钮**；左上角只有一个
  返回按钮：列表视图时 = 关闭回「关于」，详情视图时 = 返回列表。
- 列表视图顶部**只有对话框标题**，下面是组件列表（名称 / 许可证短名 / 箭头），
  可上下滚动；列表顺序：解码库 → 界面/框架 → 乐享托管组件 → 资源与自身。
- 点列表项进入**详情**：顶部只显示**组件名称**（黄色）；「组件是什么、什么
  协议、作者/版权」放在**滚动容器开头**（自动换行，不用跑马灯），后面接
  许可证全文。
- 关闭后回到设置菜单原页面（「关于」），不会重置菜单导航。

### 字体与跑马灯

- **中文一律用完整字体 `UI_SYSTEM_FONT`**（NPF1 全字库，24px）：标题、组件名、
  中文说明、许可证行（"许可证：…"）。20px 内嵌字体 `UI_SMALL_FONT` 只覆盖
  部分汉字，写中文会缺字。
- **许可证正文用 20px 内嵌字体 `UI_SMALL_FONT`**（纯英文；每行能放更多字符、
  滚动更快）。因此**正文里不要写中文**（minimp3 的 CC0 段已改为英文）。
- 详情里的信息行与正文段落一律 **`LV_LABEL_LONG_WRAP` 自动换行**，不挂跑马灯。
- 只有两处超宽时跑马灯（与目录/歌曲列表同一套全局节奏，
  `core/ui/global_style.h`）：列表行的项目名、详情顶部组件名。滚动本对话框
  期间统一暂停跑马灯；关闭对话框时把跑马灯切回 CLIP 并 `set_suppressed`，
  隐藏的 label 不再跑动画。

### 性能注意（改 UI 前必读）

- 详情正文按**段落拆成多个 label**（`oss_para_t` 数组），不是一整块长文本：
  滚动时每个 label 行数很少，LVGL 不用每帧从第一行扫到可见行。
- 列表与详情是**两个容器**，切换只改 `LV_OBJ_FLAG_HIDDEN`，不重建整份列表。
- 全屏根容器挂 **`lv_scr_act()`（屏幕层）**并 `lv_obj_move_foreground()`：
  不能挂 `lv_layer_top()`——LVGL 的覆盖判定只在当前屏幕子树里找全屏不透明
  对象，顶层对象会让下层整屏每帧重绘（见 `ui/bt_settings.c` 顶部注释与
  `DONE_PLANS.md` 第 38 点）。
- 关闭时 `lv_obj_clean()` 详情容器，释放许可证长文本的 LVGL 拷贝；
  列表保留（20 行，下次打开秒开）。

## 3. 数据组织

`settings_page_license.c` 里两张表：

```c
/* 正文：按段落存放，heading=true 用黄色大字作小标题 */
typedef struct { const char *text; bool heading; } oss_para_t;

/* 项目：名称 / 中文说明 / 许可证短名 / 版权行 / 正文表（NULL 结尾） */
static const oss_item_t OSS_ITEMS[] = { ... };
```

许可证正文表按许可证种类共享（**同一份文本只存一次**，减小 rodata）：

| 表 | 内容 | 使用它的项目 |
|---|---|---|
| `LIC_MIT` | MIT 正文（不含版权行） | LVGL、FreeRTOS、TinyUSB、本固件（应用层） |
| `LIC_UNLICENSE` | Unlicense（公共领域）全文 | 本固件（底层） |
| `LIC_BSD3` | BSD 3-Clause 正文 | libogg、Tremor |
| `LIC_APACHE2` | Apache License 2.0 全文 | ESP-IDF、esp-dsp、esp_jpeg、esp_lcd_touch、**esp_lcd_qspi_amoled、esp_lcd_touch_cst820/cst816/chsc6417**、esp_tinyusb、Droid Sans Fallback |
| `LIC_CC0` | CC0 1.0 声明 + 全文链接 | minimp3 |
| `LIC_DR_FLAC` | Unlicense + MIT-0（双许可两种都列） | dr_flac |
| `LIC_RPSL` | RPSL 1.0：Object Code Notice（Exhibit A）+ 源代码可得性声明 + 全文在仓库内的路径 | libhelix-aac |
| `LIC_ESPRESSIF_MODIFIED_MIT` | Espressif Modified MIT 全文（短，无版权行） | esp_audio_codec |

> RPSL 与 **Espressif Modified MIT** 是仅有的两种**非 OSI 开源许可证**的条目：
> RPSL（第 2.1(e) 条）只要求二进制分发时在"about"处放 Exhibit A 的 Object Code
> Notice、并说明源代码按 RPSL 可得，因此正文只收这几段，不塞 518 行全文
> （全文在 `components/libhelix-aac/LICENSE.RPSL`，约 30KB，进固件纯属白占 flash）；
> Espressif Modified MIT 全文本身很短（只比 MIT 多三条限制），直接收全文。

版权行不进共享表：由每个项目的 `copyright` 字段提供，详情页渲染在正文最前。
这样 Apache-2.0 全文只占一份（约 11KB），不会按项目重复。

> 已验证：在 `build/debug/FakePodNanoNightPlayer.elf` 里搜 Apache 特征串
> （`APPENDIX: How to apply the Apache License...`、
> `TERMS AND CONDITIONS FOR USE...`）各只出现 **1 次**，说明 8 个 Apache
> 条目确实共用同一份文本；MIT 开头句出现 2 次（MIT 表 + dr_flac 的 MIT-0 段，
> 两段本就是不同许可证的正文）。

## 4. 当前清单（19 项）

| 项目 | 版本/用途 | 许可证 | 版权行 |
|---|---|---|---|
| dr_flac | FLAC 解码 0.13.5 | Public Domain / MIT-0 | Copyright 2023 David Reid |
| libogg | Ogg 容器（Xiph.Org） | BSD-3-Clause | Copyright (c) 2002, Xiph.org Foundation |
| Tremor | Ogg Vorbis 定点解码（libvorbisidec） | BSD-3-Clause | 同上 |
| minimp3 | MP3 解码 | CC0 1.0 | lieff 等（github.com/lieff/minimp3） |
| libhelix-aac | AAC-LC 定点解码（m4a/aac，Helix DNA Client） | RPSL-1.0 / RCSL-1.0 | Copyright (c) 1995-2002 RealNetworks, Inc. |
| LVGL | 图形界面 9.4.0 | MIT | Copyright (c) 2025 LVGL Kft |
| ESP-IDF | 开发框架 6.1 | Apache-2.0 | Copyright 2015-2026 Espressif |
| FreeRTOS | 实时内核 | MIT | Copyright (C) 2020 Amazon.com, Inc. |
| **esp_audio_codec** | A2DP SBC 编解码 2.6.2（表世界发送 / 里世界接收） | **Espressif Modified MIT** | Copyright (c) 2025 Espressif |
| esp-dsp | DSP 数学库 1.8.2 | Apache-2.0 | Copyright 2018-2024 Espressif |
| esp_jpeg | JPEG 解码 1.3.1 | Apache-2.0 | Copyright 2015-2024 Espressif |
| esp_lcd_touch | 触摸框架 1.2.1 | Apache-2.0 | Copyright 2021-2024 Espressif |
| **esp_lcd_qspi_amoled** | QSPI AMOLED 显示驱动（本地组件） | Apache-2.0 | Copyright 2023 Espressif |
| **esp_lcd_touch_cst820 / cst816 / chsc6417** | 触摸驱动（本地组件） | Apache-2.0 | Copyright 2015-2023 Espressif |
| esp_tinyusb | USB 设备框架 2.4.0（仅里世界） | Apache-2.0 | Copyright 2020-2024 Espressif |
| TinyUSB | USB 设备栈 0.21.0（仅里世界） | MIT | Copyright (c) 2012-2026, hathach；UAC2 描述符 (c) 2023 HiFiPhile |
| Droid Sans Fallback | 系统字体（NPF 字库来源） | Apache-2.0 | Copyright (C) 2012 The Android Open Source Project |
| FakePodNanoNightPlayer（应用层） | 本固件：界面/操作/播放逻辑、音乐库、文档、工具 | MIT | Copyright (c) 2026 ZYFDroid |
| FakePodNanoNightPlayer（底层） | 本固件：硬件驱动/音频框架/蓝牙/USB/WAV、字体脚本 | Unlicense | Copyright (c) 2026 ZYFDroid; 2026 sAkura-IO |

> 里世界固件不含设置菜单（`main/CMakeLists.txt` 只把 settings 编进
> `MAIN_SRCS_PLAYER`），所以这张表只进表世界 factory 镜像。

## 5. 新增第三方库时怎么改

1. 确认许可证种类：
   - 已有同种许可证 → 直接复用 `LIC_*` 表，只加一条 `OSS_ITEMS`；
   - 新许可证 → 新建一份 `oss_para_t` 表（英文原文、按段落、数组以
     `{ NULL, false }` 结尾）。
   - ⚠ **Espressif Modified MIT 不是标准 MIT**，不要复用 `LIC_MIT`；它只允许
     与乐鑫产品一起使用，禁止再分发到非乐鑫平台。
   - ⚠ `esp_audio_codec` 是预编译库（`managed_components/` 不入库），固件内条目
     是它唯一的许可证声明载体，升级/替换该组件时不要顺手删掉。
   - 💡 电脑版工具自 2026-11-25 起是纯 C# 实现（`related_project/MP3InfoScanner2/`），
     **不再需要**为它维护清单条目；只有回退到旧的 BASS/WinForms 版 v1 时，
     才需要恢复 `LIC_BASS` 与商业限制说明（参考 git 历史）。
2. 在 `OSS_ITEMS` 里按分组位置插入：`名称 / 中文说明（带版本）/ 许可证短名 /
   版权行 / 正文表`。
3. 文本要求：英文原文；段内**不要硬换行**（交给 LVGL 按空格断行）；
   引号写成 `\"`；不要改动法律文本措辞。
4. 若该库只编进里世界固件（`MAIN_SRCS_SYNC`），在中文说明里标注
   「仅里世界固件」——表世界镜像里仍有这条声明，不算错，但说明要准确。
5. 同步更新本文件的第 4 节清单。

## 6. 源码位置

- 界面与数据：`main/ui/settings/settings_page_license.c`（unity build 片段，
  **不要**加进 `main/CMakeLists.txt`）。
- 入口行：`main/ui/settings/settings_page_about.c` 的 `about_page_build()`。
- 片段顺序与前向声明：`main/ui/settings/settings_main.c`。
