# 字体打包迁到纯 Python（Node + lv_font_conv 已去掉）

> 2026-11-23。起因：查"字体里有哪些符号"（`FONT_SYMBOLS.md`）+ 想往字库里补图标，
> 发现整条打包链卡在 `node + lv_font_conv` 上（手工 `--range`、产物是中间 bin）。
> 本文档记录**迁移的可行性研究、设计、实测数据与迁移步骤**。
>
> 工具：`tools/font/npf_build.py`（入口）、`tools/font/ttf_min.py`（TTF 解析）、
> `tools/font/npf_icons.py`（PNG 图标 → 字形 + 生成头文件）。

---

## 1. 结论

**可以，而且比原方案更快更简单。** 一条命令：
`assets/font/system.ttf` + `assets/icons/*.png` → **NPF1 镜像 + GMP1 规则段 + `font_icons.h`**。
不再需要 Node / lv_font_conv / fontTools；唯一依赖是 **Pillow**（光栅化内部就是 FreeType，
与 lv_font_conv 同一套引擎）。

实测对比（2026-11-23，同机，源字体 `assets/font/system.ttf`）：

| 项目 | 旧（lv_font_conv） | 新（npf_build.py） | 结论 |
|---|---|---|---|
| 镜像（含 GMP1） | 4,653,500 B | **4,464,040 B** | 小 **189,460 B（−4.1%）** |
| 字形数 | 34,462 | 34,477（+15 图标） | 一致 + 图标 |
| 可查码位 | 34,460 | 34,475 | 旧的全部都在，新增 U+E000–U+E00E（图标） |
| 行高 / 基线 | 32 / 7 | 32 / 7 | **一致**（UI 布局零改动） |
| 下划线 pos/thk、kern_scale | 1 / 0 / 16 | 1 / 0 / 16 | 一致 |
| cmap 条数 | 183 | 160 | 更少，运行期 **内部 RAM −552 B**（见 §4.3） |
| 位图区 | 4,096,970 B | 3,908,251 B | 紧 4.7%（AA 边被量化掉） |
| GMP1 规则段 | 15 range / 14 repl / 10 zero，default gid 4127 | **完全相同** | `npf_set_map.py` 复用，gid 重新解析后仍指到「囗」 |
| 构建耗时 | 分钟级（Node + 34k 字形） | **4.0 s**（栅格化 2.4 s + 自检 1.6 s） | — |
| 总墨量比（新/旧，共有码位） | — | **1.0015** | 笔画粗细一致 |
| box 完全一致 / ofs 完全一致 | — | 26.8% / 38.1% | 其余差 1px（AA 阈值），见 §6 |

同一段文字用新旧镜像渲染出来**肉眼无法区分**（`tempdir/font_compare_old_new.png`）。

## 2. 为什么能这么简单

原流程三段：`font_meta.py`（fontTools 提 cmap/区间）→ `lv_font_conv`（Node 栅格化成 bin）
→ `bin_font_prebake.py`（bin → NPF1）。只有**栅格化**必须靠 FreeType，其余都是字节处理：

- **TTF 解析** → `ttf_min.py`（~180 行，纯标准库）：cmap format 4/12、head/hhea/OS-2/maxp/post。
- **栅格化** → `PIL.ImageFont.getmask(ch, mode="L", anchor="ls")`：`anchor="ls"` 直接给
  "笔位在基线"的坐标系，省掉 ascent/descent 换算。
- **2bpp 量化** → `(v*3+127)//255` → 0..3（墨量比 1.0015 就是等价性证据）。
- **NPF1 组装** → 直接写 dsc/cmap/位图（`FACE_FMT`/`CMAP_FMT` 与 `bin_font_prebake.py`、
  `font_npf.c` 逐字节对齐）。

顺带的好处：**没有中间 bin**，cmap 直接从字体读，不用手工喂 `--range`。

## 3. 度量口径（踩过的坑）

`font_npf.c` 只认 `LV_FONT_FMT_TXT_LARGE` 的 16B `glyph_dsc`：

| 字段 | 口径 | 本工具怎么算 |
|---|---|---|
| `adv_w` | 1/16 px 定点，运行期 `(adv+8)>>4` | `round(getlength(ch) * 16)` |
| `box_w/box_h` | 2bpp 量化后墨迹的紧框 | `point(quant).getbbox()` |
| `ofs_x` | 笔位 → 位图左边 | `bbox_ls[0] + crop_x0` |
| `ofs_y` | **位图底边相对基线**（正 = 基线以上） | `-(bbox_ls[1] + crop_y1)` |
| 行高 | `ascent + descent` | `floor(hhea.asc * size / upem) + ceil(-hhea.desc * size / upem)` |
| 基线 | `descent` | 同上 |

用现镜像 32/7 反推验证过（DroidSansFallback：upem 256、hhea 267/−68 → 24px 得 25+7=32、基线 7）。
**行高/基线必须保住**：UI 里大量固定高度容器按 32 排。

`bpp` 只能是 2：`npf_repl_get_glyph_dsc` 把 `format` 写死 `LV_FONT_GLYPH_FORMAT_A2`。

## 4. 设计

### 4.1 一条命令，源字体固定

```powershell
# 生成 spiffs/system.npf（字体 + 图标 + 规则段 + 头文件），并自检
python tools/font/npf_build.py

# 子集快速验证（不写图标/规则/头文件，产物只用来试格式）
python tools/font/npf_build.py --out tempdir\t.npf --sample 2000

# 只烘字体、不碰图标资源与头文件
python tools/font/npf_build.py --no-icons
```

源字体**没有参数**，固定 `assets/font/system.ttf`（`BASE_TTF` 常量）——避免"这次用哪个字体"
的隐性状态。要换基础字库就改这个常量 + 重新生成，且需要一并更新 `FONT_SYMBOLS.md` 的覆盖表。

### 4.2 图标：PNG → 字形 → 头文件（`npf_icons.py`）

约定：

| 项目 | 取值 | 说明 |
|---|---|---|
| 源 | `assets/icons/*.png`（也吃 `.webp`/`.bmp`） | 用 **alpha 通道**当墨迹，RGB 只影响预览 |
| 尺寸 | **跟随 PNG 自身尺寸（1:1 不缩放）** | 默认上限 = 行高（32px），超过直接报错；`--icon-size` 可强制缩放、`--icon-max` 可放宽上限 |
| 码位 | **U+E000 起**（`--icon-base`） | PUA：基础字库与 montserrat 的 `LV_SYMBOL_*` 都不占这段，互不遮挡 |
| 分配 | `assets/icons/icons.csv` 记录 | 删图标**不回收**码位，避免已有引用串位 |
| 对齐 | `--icon-align center`（默认）/ `baseline` | center = 在 32px 行盒里垂直居中 |
| advance | 缩放后的**名义宽度**（保留 PNG 自带的左右留白） | 图标之间间距一致，不会挤在文字上 |

分配与头文件：

```c
/* U+E000  ic_more.png */
#define ICON_MORE "\xEE\x80\x80"
/* U+E001  ic_sleep_timer.png */
#define ICON_SLEEP_TIMER "\xEE\x80\x81"
/* U+E002  ic_brightness.png */
#define ICON_BRIGHTNESS "\xEE\x80\x82"
/* U+E003  ic_eq.png */
#define ICON_EQ "\xEE\x80\x83"
```

生成到 `main/core/fonts/font_icons.h`（宏名 = 去掉 `ic_` 前缀后大写），用法：

```c
#include "core/fonts/font_icons.h"
lv_label_set_text(label, ICON_MORE " 设置");     // 注意：label 必须用 UI_SYSTEM_FONT
```

实测（当前四个图标，源图都是 28×28，PNG 里的透明留白不同所以墨迹 24~28px）：
`ic_more` 26×26、`ic_sleep_timer` 28×28、`ic_brightness` 26×26、`ic_eq` 24×24，
advance 统一 28px；四个图标合计 **+1,139 B**（dsc 64 B + 位图 678 B + cmap 微调）。

限制与注意：

- **尺寸跟随图片**：烘进镜像的墨迹就是 PNG 里的不透明像素，1:1 不缩放（边缘最干净）。
  超过上限（默认行高 32px）的图会**直接报错**并给出文件/尺寸，避免默默缩小或压到相邻行。
- **2bpp 单色**：彩色图标不要走这条路（用 `lv_img` + 索引色素材，参考默认封面的做法）；
  纯色 + alpha 的白色图标（当前四个就是这样）最合适。
- **必须 24px 字体**：`font_icons.h` 里的宏是 PUA 码位，只有 `UI_SYSTEM_FONT`（NPF 24px）
  有这个字形；20px 内嵌字体没有，`:smiley` 之类不会显示。
- **字体与头文件必须一起更新**：宏里是真实码位，换了字体镜像没换头文件就会错位；
  这也是把两者放在同一条命令里生成的原因。

#### 4.2.1 图标能有多大（行高约束）

NPF 24px 的行盒是 **32px = ascent 25 + descent 7**，图标只要**墨迹**落在行盒内就不会
和上下行打架（LVGL 不裁剪字形，超出行盒的部分会压到相邻行）：

| 对齐方式 | 墨迹底边（相对基线） | 高度上限 | 28px 时 |
|---|---|---|---|
| `center`（默认） | `9 - h/2` | **h ≤ 32**（上下各 0 余量） | h=28 → 底 −5、顶 +23，上下各余 **2px** ✅ |
| `baseline` | 0（贴基线） | h ≤ 25（否则顶部超过 ascent） | h=28 → 顶部溢出 3px ❌ |

所以 **28×28 可以放**（`center` 对齐，`ofs_y = -5`，上下各余 2px）；硬上限是 32（0 余量，不建议）。
工具默认就拿**图片自身尺寸**当上限比较，超过 `--icon-max`（默认 = 行高）**直接报错**：

```
图标 assets/icons/ic_huge.png 是 40x40px，超过上限 32px（= 行高 32，再大就会压到相邻行）。
请把图缩到 ≤32px；确实要放宽用 --icon-max。
```

需要缩放时仍可显式指定（`--icon-size 28` 或 `--icon-trim` 先裁透明边再缩），但**默认 1:1**，
因为缩放会引入插值、2bpp 量化后边缘会变糊。当前四个图标就是 28×28 源图、1:1 烘进去的
（PNG 自带留白不同，墨迹 24~28px）。

控制中心的亮度/音量图标位置已在 `notification_panel.c` 里改成**按 glyph_dsc 现算**
（`pad -= base_line + ofs_y`），所以换图标尺寸不用再改 UI 里的魔法常数。

### 4.3 cmap 规划（条数直接换内部 RAM）

- 优先 **FORMAT0_TINY**（连续段，零额外列表）；当前字库 269 个连续段，超过 `cmap_num`
  的 u8 上限 255，必须合并。
- **关键约束**：运行期 `font_npf.c` 把 `cmap_num` 个 `lv_font_fmt_txt_cmap_t`（24B/条）
  分配在**内部 RAM**，而开机末期内部 RAM 只剩几 KB。默认合并到 **160 条**
  （旧镜像 183 条 → 省 552 B RAM，flash 只多 ~400 B）。
- 合并策略：按"最便宜"反复合并相邻段，代价 = `min(跨度, 4×字形数)` 字节；跨度 ≤255 且
  ≤256 字形时用 **FORMAT0_FULL**（1B/码位），否则 **SPARSE_FULL**（4B/码位）。
  实测权衡（`--max-cmaps` 可调）：

  | cmap 条数 | 列表占 flash | 运行期内部 RAM |
  |---|---|---|
  | 269（不合并） | 0 B | 6,456 B |
  | 183（= 旧镜像） | 296 B | 4,392 B |
  | 250 | 51 B | 6,000 B |
  | **160（新默认）** | **426 B** | **3,840 B** |
  | 120 | 698 B | 2,880 B |
  | 96 | 892 B | 2,304 B |

### 4.4 规则段：复用而不是重写

`npf_build.py` 直接 `import npf_set_map`，把 `spiffs/font_replacement.csv` 编译成 GMP1
追加到刚生成的镜像。**替换语义与运行期永远同一份实现**，不会出现"打包器和固件两套规则"；
`npf_set_map` 的目标码位存在性校验也继续生效。

## 5. 与现有字体机制的集成点

| 机制 | 集成方式 |
|---|---|
| `range_fallback` / `character_replacement` / 零宽区间 | 同一份 CSV、同一份 `npf_set_map.py`，产出镜像自带 GMP1，规则目标自动校验 |
| 三级回退链（NPF → montserrat_24 → 哑字体） | 运行期不动；图标在 NPF 本体（PUA U+E000+），`LV_SYMBOL_*`（U+F0xx）仍由 montserrat 提供，互不干扰 |
| 图标 | 就是字形：`font_icons.h` 的宏塞进 label 即可，不需要新的渲染路径/图片解码 |
| 行高 / 基线 / 下划线 | 由 hhea+post 复算，产出与旧镜像一致（32/7/1/0） |
| `LV_FONT_FMT_TXT_LARGE` 的 16B dsc | `FACE_FMT`/`CMAP_FMT` 与 `bin_font_prebake.py` 一致，`font_npf.c` 的 `_Static_assert` 不用改 |
| 20px 小字体（`system_smaller_font`） | 不在本工具范围：仍是内嵌 `.c`，只服务状态栏固定文案（见 `FONT_SYMBOLS.md` §3） |
| 符号清单/校验 | `npf_symbols.py`、`npf_verify.py`、`gap_scan.py` 继续可用（都只读镜像） |
| **新增**：遮蔽体检 | 打包后自动报告"CSV 里哪些 `repl` 规则被新字形遮蔽"。当前会报 ➡ / ✖ 两条（它们本来就被本体字形覆盖，属历史遗留，可清理） |

## 6. 已知差异 / 风险

1. **不是逐字节一致**：共有码位里 box 完全一致 26.8%、ofs 一致 38.1%（其余差 1px），
   但总墨量比 **1.0015**，渲染对照图看不出差别。原因：两个 FreeType 配置的 hinting/AA
   阈值不同，量化后边缘像素落在不同档。要求"逐字节一致"做不到，也没必要。
2. **U+00AD（软连字符）**：PIL 不画，新镜像里是空字形；旧镜像有 7×2 的短横。全库仅此 1 个。
3. **Pillow 版本敏感**：换 Pillow/FreeType 版本可能改变边缘像素。约定：**源
   （`system.ttf` + `icons/*.png` + `font_replacement.csv`）入库，产物不入库**——
   换字体/图标后本地重新生成并目视核对；发版用固定环境生成后随发布包分发
   （`spiffs/system.npf` 已在 `.gitignore` 里，`git rm --cached` 于 2026-12-11）。
4. **图标是单色 2bpp**：有渐变/彩色的 PNG 会被压成 4 档灰度，效果差；这类图标请走 `lv_img`。
5. **速度/内存**：34k 字形 4 s、峰值内存约百 MB（先全存内存再落盘），开发机/CI 都够。
6. **许可更简单了**：图标是自己的 PNG，不再需要引入第三方符号字体；基础字库许可仍是
   `assets/font/DroidSansFallback-LICENSE.txt`（Apache-2.0，随发布包给）。

## 7. 迁移步骤（已生成，待真机验证）

1. ✅ 生成新镜像 + 头文件（本次已执行，`spiffs/system.npf` 4,461,516 B）；
2. ⬜ 刷字体：`esptool --chip esp32s31 -p COMx -b 1500000 write_flash 0x600000 spiffs\system.npf`
   （`idfc flash` **不含**字体，见 `FONT_FLASH.md`）；
3. ⬜ 真机回归：主界面/列表长标题/正在播放/设置页、日文歌名（〜→～）、德语名（ä→□）、
   emoji（→囗）、`⭐✅❌`（→★✔✗）；
4. ✅ 已接入 UI（16 个图标，都是 PNG 原始尺寸 1:1 烘焙）：
   - **设置菜单根页面**（`settings_page_root.c`）：蓝牙 `ICON_BLUETOOTH`、睡眠定时器
     `ICON_SLEEPTIMER_SETTING`（床+月亮，设置入口款）、显示设置 `ICON_BRIGHTNESS`、
     播放设置 `ICON_PLAYBACK_SETTING`、虚拟 ClickWheel `ICON_CLICKWHEEL_FILL`（fill 变体）、
     时间与日期 `ICON_CALENDAR`、关于 `ICON_ABOUT`；关于页「贡献者列表」
     `ICON_CONTRIBUTER`；
   - **蓝牙**：设置菜单入口行、蓝牙设置页「蓝牙」行、蓝牙快速面板标题、控制中心蓝牙圆钮
     都用 `ICON_BLUETOOTH`；**设备行**（已配对设备 / 设备详情页顶行 / 扫描结果 / 快速面板
     设备行）统一用 `ICON_HEADPHONES`（耳机），见 `bt_settings.c`、`bt_quick_panel.c`；
   - **播放设置页**（`settings_page.c`）：睡眠定时 `ICON_SLEEP_TIMER`、EQ `ICON_EQ`、
     扩展功能 `ICON_MORE`、回放增益 `ICON_PLAYBACK_GAIN`、配置切换 `ICON_CONFIG_SLOT`、
     歌词开关 `ICON_LYRICS`（2026-12 新增，词字形 28×28）
     （后两个原来是两行 20px 文字，现改成 **32×32 文字图案 PNG**，烘成 29×29 墨迹的字形）；
   - **控制中心**亮度竖条 `ICON_BRIGHTNESS`（原先是借用的 `LV_SYMBOL_SETTINGS` 齿轮）；
   - **ClickWheel 悬浮按钮**（右下角黄圆）`ICON_CLICKWHEEL`（线条款；设置里那一行用 fill 款）。

   没有对应图标的行（音频输出 / USB传歌 / 电源选项 / 按键帮助 / 电脑版工具 / 重新扫描）
   继续用 `LV_SYMBOL_*`——`settings_main.c`、`bt_settings.c`、`bt_quick_panel.c` 的
   `ICON_FONT` 都已改成 `UI_SYSTEM_FONT`，NPF 没有的码位由 font_npf 的 fallback 链
   （NPF → montserrat_24）接住，两种图标可混用；
5. ⬜ 旧流程（`font_meta.py` / `bin_font_parse.py` / `bin_font_prebake.py`）标注 legacy，
   只在复现历史镜像时用。

## 8. 待办 / 可选改进

- [ ] 记录生成环境（Pillow 版本 + FreeType 版本）到镜像头保留位或旁边的小 JSON，便于复现；
- [ ] `--bpp 1/4` 支持（需同步改 `font_npf.c` 的 format/bpp，暂不做）；
- [ ] 20px 小字体也走同一套工具（现在是内嵌 `.c`）；
- [ ] 图标也支持"彩色走 lv_img"的自动导出（PNG → 索引色素材 + `lv_img_dsc_t`）；
- [ ] 把 `--sample` 扩成"随机 500 字形与旧镜像比对"的回归脚本。

## 9. 命令备忘

```powershell
# 全量重建（字体 + 图标 + 规则段 + 头文件），自动自检 + 遮蔽体检
python tools/font/npf_build.py

# 只烘字体
python tools/font/npf_build.py --no-icons

# 覆盖行高/基线（正常不需要，默认按 hhea 算）
python tools/font/npf_build.py --line-height 32 --base-line 7

# 关掉规则段
python tools/font/npf_build.py --map none

# 图标相关
python tools/font/npf_build.py --icon-size 24 --icon-align center --icon-base 0xE000

# 只看图标会被量成什么样（不写任何文件）
python tools/font/npf_icons.py assets\icons

# 校验产出的覆盖/结构（只读）
python tools/font/npf_symbols.py spiffs/system.npf
python tools/font/npf_verify.py spiffs/system.npf
```
