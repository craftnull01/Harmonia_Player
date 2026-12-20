# tools/font —— NPF1 全字库的生成 / 校验工具

配套文档：`ideas_and_exps/NPF_FONT.md`（LVGL 9.4 可行性、NPF1 格式、刷写与实测数据）、
`ideas_and_exps/FONT_PIPELINE_PYTHON.md`（**纯 Python 打包链的迁移研究与实测**）、
`ideas_and_exps/FONT_SYMBOLS.md`（字库里有哪些符号、缺字显示成什么）；
调研背景：`ideas_and_exps/BINFONT_RESEARCH.md`（官方 bin loader 为什么不能直接用、体积账）。

这些脚本**不属于固件构建链**，`idfc build` 时不会运行。产物 `spiffs/system.npf`
**不入库**（源字体/图标/规则全部入库，一条命令可重建），固件运行期由
`main/core/fonts/font_npf.c` mmap 直读。

| 脚本 | 用途 | 依赖 |
|---|---|---|
| **`npf_build.py`** | **推荐入口**：固定源字体 `assets/font/system.ttf` + `assets/icons/*.png` → 栅格化 → **NPF1 镜像 + GMP1 规则段 + `font_icons.h` + 自检**，一条命令；不再需要 Node | **Pillow** |
| `ttf_min.py` | 极小 TTF 解析（cmap 4/12、head/hhea/OS-2/maxp/post），供 `npf_build.py` 用；不需要 fontTools | 无（标准库） |
| `npf_icons.py` | 图标 PNG → 2bpp 字形（alpha 当墨迹）+ 分配 PUA 码位（`assets/icons/icons.csv`）+ 生成 `main/core/fonts/font_icons.h` | **Pillow** |
| `npf_set_map.py` | 把 `spiffs/font_replacement.csv` 编译成 **GMP1 替换规则段**追加到现有镜像（不重烘位图，秒级）；`npf_build.py` 内部直接复用 | 无（标准库） |
| `npf_verify.py` | 按 LVGL 9.4 `get_glyph_dsc_id()` 的逻辑在 Python 里复算 NPF1 的 cmap 查找，并可与 TTF cmap 交叉核对覆盖（推荐每次生成后都跑） | `fonttools`（只在使用 `--ttf` 时需要） |
| `npf_symbols.py` | 扫镜像的**符号覆盖**：按 Unicode 区块统计可绘制码位、打印可直接复制的字符清单、可选出样张 PNG（`FONT_SYMBOLS.md` 的数据来源） | 无（`--png` 需 Pillow） |
| `gap_scan.py` | 扫曲库的显示文本（目录/文件名/`.pl`/`.npd` 的 title+subtitle），统计 NPF 缺字并给出替代建议 | 无（标准库） |
| `font_meta.py` | 【legacy】从 TTF 提取元数据 + 生成 `lv_font_conv -r` 的区间清单（旧 Node 流程的第一步） | `pip install fonttools` |
| `bin_font_parse.py` | 【legacy】解析 lv_font_conv 的 bin：表布局、每字形位宽、体积账 | 无（标准库） |
| `bin_font_prebake.py` | 【legacy】bin → NPF1（`npf_build.py` 出现前的主路径，保留用于复现历史镜像） | 无（标准库） |

## 依赖安装

```powershell
# 新流程只要 Pillow（光栅化内部就是 FreeType）
python -m pip install pillow

# 仅 legacy 流程 / npf_verify --ttf 交叉核对才需要：
#   npm install --prefix tempdir\fontconv --cache tempdir\npm-cache lv_font_conv   (Node)
#   python -m pip install --target tempdir\pylib fonttools
```

## 生成 `spiffs/system.npf`（24px 全字库 + 图标，纯 Python）

```powershell
# 一条命令：字体栅格化 + 图标 → PUA 码位 + NPF1 组装 + GMP1 规则段 + 头文件 + 自检
# （源字体固定 assets/font/system.ttf，没有"选字体"参数）
python tools/font/npf_build.py

# 子集快速验证（不写图标/规则/头文件）
python tools/font/npf_build.py --out tempdir\t.npf --sample 2000

# 只烘字体、不动图标资源与头文件
python tools/font/npf_build.py --no-icons
```

**图标流程**：把白色 + alpha 的 PNG 丢进 `assets/icons/`，跑上面的命令即可。工具按 **PNG
自身尺寸 1:1** 烘成 2bpp 字形、分配 U+E000 起的 PUA 码位（记录在 `assets/icons/icons.csv`，
删图标不回收码位），并生成 `main/core/fonts/font_icons.h`：

```c
#define ICON_MORE "\xEE\x80\x80"      /* U+E000 ic_more.png */
lv_label_set_text(label, ICON_MORE " 设置");   /* label 必须用 UI_SYSTEM_FONT */
```

**尺寸规则**：图标多大就烘多大，不缩放；超过 `--icon-max`（默认 = 行高 32px）的图**直接报错**
并指出文件名/尺寸（行高约束见 `FONT_PIPELINE_PYTHON.md` §4.2.1）。要强制缩放用 `--icon-size N`，
要裁掉 PNG 透明边用 `--icon-trim`。

当前产物（**纯 Python 重烘版**，2026-11-23）：**4,464,040 B**，34,477 个字形
（34,461 字体 + 15 图标 + gid0）、160 个 cmap、行高 32、基线 7，末尾 392 B 的 GMP1。
旧 Node 流程产物是 4,653,500 B / 183 个 cmap，两者渲染无肉眼差异、墨量比 1.0015
（数据见 `FONT_PIPELINE_PYTHON.md`）。

### 旧流程（legacy，仅用于复现历史镜像）

```powershell
# 0) 源字体：assets/font/system.ttf（更早的提交里在 spiffs/system.ttf）
# 1) cmap → 区间清单
python tools/font/font_meta.py assets/font/system.ttf --outdir tempdir
# 2) 栅格化（必须 --no-compress：本项目没开 LV_USE_FONT_COMPRESSED）
$ranges = Get-Content tempdir\font_ranges.txt
$argv = @('--font','assets/font/system.ttf','--size','24','--bpp','2','--no-compress',
          '--format','bin','-o','tempdir\all24_bpp2.bin')
foreach ($r in $ranges) { $argv += '--range'; $argv += $r }
& tempdir\fontconv\node_modules\.bin\lv_font_conv.cmd @argv
# 3) 预烘焙 + 规则段
python tools/font/bin_font_prebake.py tempdir\all24_bpp2.bin spiffs\system.npf `
    --map spiffs\font_replacement.csv
```

## 替换规则（GMP1 段）

缺字默认画 1px 细方框。规则源文件是 `spiffs/font_replacement.csv`（人可读、入库）：

```csv
repl,0x301C,0xFF5E,〜 → ～
range,0x0080,0x024F,0x25A1,拉丁 → □
zero,0xFE00,0xFE0F,变体选择符不占位
default,0x56D7,兜底 → 囗
```

```powershell
# 只改规则（不重烘位图）：秒级，镜像 +~400B
python tools/font/npf_set_map.py --npf spiffs\system.npf --csv spiffs\font_replacement.csv

# 曲库缺字统计（给出建议规则）
python tools/font/gap_scan.py --root Q:\MP3Player --npf spiffs\system.npf
```

规则优先级 `zero > repl > range > default`，目标码位必须在镜像里有字形（工具会校验）。
固件侧只做通用查表，具体映射全部在镜像里，详见 `NPF_FONT.md` §3.3。

## NPF1 实现范围

- **单 face**：格式头预留 `face_count` 与 48B face 记录（当前只放 24px；20px 小字体仍编译进固件）；
- 只接受未压缩 bin（`compression_id=0`）；
- kern 默认丢弃（运行期不解析，`--keep-kern` 仅把原始段搬进镜像，运行时仍忽略）；
- 校验方式：重新解析产物，把每个字形的 `adv_w/box/ofs` 与位图字节与源 bin 解码结果逐字节比对，
  并检查每条 cmap 记录的偏移落在列表区内；
- 格式与 LVGL 9.4 结构体的对应关系、`_Static_assert` 约束见 `NPF_FONT.md` §2；改格式必须同时改
  `bin_font_prebake.py` 与 `main/core/fonts/font_npf.c`（并升 `NPF_VERSION`）。
- `npf_verify.py` 默认按 LVGL 9.4 语义复算（`rcp >= range_length`；FORMAT0_FULL 的
  ofs==0 表示"本子表没有"并继续查）；需要对照 8.4 的 `rcp > range_length` 旧行为时用
  `gid_of(cp, legacy84=True)`。两条分支共用同一份镜像，GMP1 段对 8.4 透明。

## 安全提示

- `tempdir/` 是中间产物的家（已 gitignore）；`spiffs/system.npf` **不入库**（生成产物，
  新克隆/发布前先 `python tools/font/npf_build.py`），源字体与许可在
  `assets/font/`（`system.ttf` + `DroidSansFallback-LICENSE.txt`，许可必须随发布包一起给）；
- 生成后先确认镜像 < 6 MiB（超了就调大 `font` 分区并等量缩小 `ota_0`，**`nvs`/`phy_init` 不要动**），
  再按 `ideas_and_exps/FONT_FLASH.md` 刷到 `0x600000`。
