# MP3InfoScanner2 · NightPlayerNanoInfoScanner v2

> **FakePodNano × NightPlayer — 封面扫描工具（WPF / C# 重写版）**
>
> 扫描音乐库中的 **MP3 / WAV / OGG / FLAC / M4A / AAC**，读取标签与内嵌封面，生成固件使用的
> `.ecov/<相对路径>.npd`（标题 / 副标题 / 回放增益 / 460×460 JPEG 封面）；
> 可选把标签里的**内嵌歌词**（ID3 USLT/SYLT、Vorbis LYRICS、MP4 ©lyr）提取成
> `.ecov/<相对路径>.lrc` 供播放器显示。
>
> v2 不再依赖 BASS（闭源、需商业授权），全部标签解析与封面归一化都用 C# 自研实现。

![主界面](docs/ui-main.png)

---

## 与 v1（已移除的 BASS/WinForms 版）的差异

| 项目 | v1 | v2 |
|---|---|---|
| UI | WinForms（.NET Framework 4.8） | **WPF**（MVVM，无 WinForms 依赖） |
| 标签解析 | BASS + BASS.NET + `tags` 插件（闭源） | **纯 C# 自研解析**（ID3v2/ID3v1/RIFF） |
| 封面 | BASS 取图 → GDI+ 460×460 | 直接解析 `APIC`/`PIC` → GDI+ 460×460 |
| 分发 | 单 exe（把 bass.dll/tags.dll 内嵌 + 释放到 `%TEMP%`） | 单 exe（无原生 DLL、无释放临时文件） |
| 授权 | 非商业免费，商业分发需向 un4seen 购买 BASS 授权 | 无 BASS，无第三方运行时依赖 |
| 构建 | `packages.config` + Costura/Fody | SDK-style csproj + `msbuild /restore` |
| 模式 | 扫描并保存 / 仅测试标签 | 扫描并保存 / 仅体检 / **只提取歌词**（对比基线保留内核，UI 不暴露） |
| 写盘 | 直接覆盖 | **原子写**（temp + Replace），保留源文件 mtime 供增量 |
| 副标题 | 只有艺术家或只有专辑时写成空串（三目运算符反了） | 已修正：取存在的那个字段 |
| 产物名 | `NightPlayerNanoInfoScanner.exe` | 同名（可直接替换固件 cdrom 分区里的旧 exe） |

---

## 构建

### 要求

- Windows 10 / 11（.NET Framework 4.8 系统自带）
- Visual Studio 2022 17.8+ 或 VS 2026，安装 **.NET 桌面开发**（含 MSBuild + .NET SDK）
- 目标框架 `net48`（SDK-style WPF；首次构建需要 `/restore` 生成 assets，工程没有外部 NuGet 包）

### 命令行

```bat
build.cmd
```

或手动：

```powershell
"C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe" `
    MP3InfoScanner2.sln /restore /p:Configuration=Release
```

产物：

```
NightPlayerNanoInfoScanner\bin\Release\net48\
├── NightPlayerNanoInfoScanner.exe        # ~250 KB，单文件
└── NightPlayerNanoInfoScanner.exe.config
```

> 调试构建把 `Configuration` 换成 `Debug` 即可。工程使用 `Assets/app.ico` 作为图标。

---

## 使用

1. 双击 `NightPlayerNanoInfoScanner.exe`。
2. 选择音乐库根目录：点「浏览…」、直接把文件夹拖进窗口，或手动粘贴路径。
   - 程序会记住上次选择；
   - **便携用法**：如果 exe 所在目录里已经有 `.ecov`（例如整个工具放在 SD 卡根目录），
     启动时自动把 exe 所在目录填为音乐库。
3. 选择模式：
   - **扫描并保存**（默认）：增量写入 `<音乐库>\.ecov\`；`.npd` 比源文件新（5 秒容差）就跳过。
     勾选「提取内嵌歌词」时，**只在该文件的 `.npd` 需要生成/重写时**才读标签里的歌词并写 `.lrc`
     （被增量跳过的文件不会为了歌词再读一遍）。
   - **仅体检**：只逐首解析标签/封面并给出警告，不写任何文件。
   - **只提取歌词**：只把内嵌歌词写成 `.ecov` 下的 `.lrc`，不写 `.npd`、不解码封面，速度很快；
     已有 `.lrc` 且比源文件新时同样增量跳过。
4. 勾选「全量重扫」可忽略增量，全部重写（歌词模式下会重新提取并覆盖 `.lrc`）。
5. 扫描中可随时「停止」；关闭窗口会先确认。已写入的 `.npd` 是原子写，不会留下半截文件。
6. 扫描顺序与原版一致：**普通递归遍历，同一目录内按名称排序（文件与子目录一起排），逐个串行处理**。
   这样日志顺序稳定、机械硬盘/SD 卡不会因随机 I/O 抖动，封面预览也不会每首歌都刷新。

界面元素：

- 左侧：封面预览 + 当前曲目标题/副标题/回放增益/格式/路径；
- 右上：进度、已用时间/预估剩余、写入/跳过/警告/失败计数；
- 右下：运行日志（可按「只看警告 / 只看错误」过滤、清空、保存）；
- 顶部「写入 WiFi 对时信息」：把 WiFi 名称/密码/NTP 写进 `<音乐库>\.ecov\wifi.txt`，
  与旧工具行为一致，供播放器「安全飞地 → WiFi 对时」读取；
- 所有提示/确认框都是自绘 WPF 对话框（居中于父窗口），不再用系统 MessageBox 的经典样式。

![WiFi 对时配置](docs/ui-wifi.png)

---

## 输出格式（`.npd`）

与固件 `main/core/music/song_meta.c` 一一对应，二进制小端：

| 顺序 | 字段 | 类型 | 说明 |
|---|---|---|---|
| 1 | 标题 | `uint32 长度 + UTF-8` | ID3 标题；缺失时回退文件名 |
| 2 | 副标题 | `uint32 长度 + UTF-8` | `艺术家 - 专辑`；缺一个就只写另一个；都缺写 `Various Artist` |
| 3 | 回放增益 | `uint32` | `10^(dB/20) × 65536`（Q16）；无 `REPLAYGAIN_TRACK_GAIN` 时兜底 −6 dB |
| 4 | 封面 | `uint32 长度 + JPEG` | 460×460，JPEG（GDI+ 默认质量）；0 表示无封面 |

写盘细节：

- 文本按固件上限截断到 512 UTF-8 字节（不切断半个字符）；
- 封面超过 256 KB 时逐级降低 JPEG 质量（正常 460×460 封面约 35–120 KB）；
- `.npd` 的 mtime 对齐源音频文件，下次扫描即可增量跳过；
- 目录结构与源曲库镜像：`/sdcard/abc/x.mp3` → `/sdcard/.ecov/abc/x.mp3.npd`。

---

## 内嵌歌词（`.lrc`）

固件只显示**带时间标签**的 LRC（`[mm:ss.xx]`，见 `main/core/music/lyrics.c`），所以工具只提取
“能用的”歌词：

| 来源 | 处理 |
|---|---|
| ID3v2 `SYLT`（同步歌词） | 时间戳为毫秒时逐条转成 `[mm:ss.xx]`；MPEG 帧序号（format=1）无法换算，跳过并记 note |
| ID3v2 `USLT`（非同步歌词） | 很多标签编辑器直接存整份 LRC 文本，带时间标签就原样保留 |
| ID3v2 `TXXX:LYRICS` 等 | `LYRICS` / `LYRIC` / `UNSYNCEDLYRICS` / `SYNCEDLYRICS` 兜底 |
| FLAC / OGG Vorbis comment | `LYRICS` / `UNSYNCEDLYRICS` / `SYNCEDLYRICS` / `LYRIC` |
| M4A `©lyr` | 文本原样读取 |

- **输出**：`.ecov\<相对路径>.lrc`，与 `.npd` 的目录结构完全一致（`/sdcard/a/b.mp3` →
  `/sdcard/.ecov/a/b.lrc`）；UTF-8 无 BOM、LF 换行，mtime 对齐源文件供增量。
- **没有时间标签的歌词会跳过**（纯文本歌词在固件里显示不出来），并在日志/`lyricslog.txt`
  里记一条 `[WARN] 内嵌歌词无时间标签（USLT:chi），已跳过：<文件>`。
- 一份标签里有多条歌词时，优先“带时间标签”的，再优先中文（chi/zho/cmn），最后按帧顺序。
- 超过固件上限（256KB / 8192 条）时按整行截断并记警告；**工具不会删除**已有的 `.lrc`
  （标签里没有歌词时就保持原样，避免误删手工整理的歌词）。
- 「只提取歌词」模式默认写 `<音乐库>\.ecov\lyricslog.txt`，不会覆盖「扫描并保存」的 `scanlog.txt`。
- 回归脚本：`python tests/make_lyrics_test_files.py` 生成 `tests/lib`（只有标签、没有音频的合成文件：
  USLT / UTF-16 USLT / SYLT / TXXX / FLAC / M4A / 纯文本），用「只提取歌词」扫到任意目录后，
  `python tests/check_lrc.py <输出目录>` 按固件边界校验产物。

---

## 当前支持的格式

### MP3

- **ID3v2.2 / 2.3 / 2.4**：`TIT2`/`TT2`、`TPE1`/`TP1`、`TALB`/`TAL`、`APIC`/`PIC`、`TXXX`、
  `USLT`/`ULT`、`SYLT`/`SLT`；
- 处理 tag/frame 级 unsynchronisation、extended header、v2.4 syncsafe 帧长（含把错误写成
  普通 32 位的兼容路径）、UTF-16 BOM / UTF-16BE / UTF-8 / ISO-8859-1；
- 同一 ID3v2 里可以有多条 `TXXX`（曲库里有些文件第一条是空帧，ReplayGain 在后面）；
- **ID3v1 / 1.1** 作为缺失字段的兜底；
- 内嵌封面取第一条可成功解码的 `APIC`/`PIC`（最多尝试 8 条）。

### WAV

- 按 RIFF 块顺序遍历（**WAV 的 `ID3 ` 块常在 `data` 之后**，不能只读文件头）；
- 优先读 `ID3 ` / `id3 ` 块（ID3v2.3/2.4，字段与 MP3 相同）；
- 其次读 `LIST/INFO`：`INAM`（标题）、`IART`（艺术家）、`IPRD`（专辑）；
- INFO 文本编码启发式：BOM → 严格 UTF-8 → 本地 ANSI（中文 Windows 即 GBK）。

### OGG（Vorbis / Opus）

- 解析 Ogg 页 → 按逻辑流重组包 → 取 `\x03vorbis` / `OpusTags` comment 包；
- Vorbis comment：`TITLE` / `ARTIST` / `ALBUM`、`REPLAYGAIN_TRACK_GAIN`、
  `LYRICS` / `UNSYNCEDLYRICS` / `SYNCEDLYRICS`；
- 封面：`METADATA_BLOCK_PICTURE`（base64 FLAC PICTURE），兼容旧的 `COVERART` + `COVERARTMIME`。

### FLAC

- `fLaC` 元数据块：`VORBIS_COMMENT`（标题/艺术家/专辑/ReplayGain）与 `PICTURE`（封面）；
- 少数文件前面带 ID3v2，也兼容；
- 注：旧工具（BASS 配置）**完全没有读取 FLAC 标签**，所以 TestLibrary2 里 FLAC 的标题/副标题/
  增益/封面都会与旧 `.npd` 不同——这是新工具补上的能力。

### M4A（MP4 容器）

- `moov → udta → meta → ilst`：`©nam` / `©ART` / `©alb` / `©lyr`、`covr`（JPEG/PNG）；
- ReplayGain：`----:com.apple.iTunes:REPLAYGAIN_TRACK_GAIN`（freeform atom）；
- 旧工具没有提取 M4A 的 `covr` 封面，新工具会补上。

### AAC（ADTS 裸流）

- 读文件头的 ID3v2（`TIT2`/`TPE1`/`TALB`/`APIC`/`TXXX`），与 MP3 共用解析器；
- 没有 ID3 的纯 ADTS 流没有标签，按文件名/默认值处理。

> **后缀与内容不一致的文件不处理**：读取器严格按扩展名选择（例如把 MP3 内容改名成
> `05_fake_mp3.m4a`）。播放器同样按扩展名/容器选择解码器，这类文件本来就读不出来，
> 工具不为它们做内容嗅探。

### 尚未实现（后续路线图）

- **APEv2 标签**（部分 foobar2000/MP3Gain 文件把 ReplayGain 写在这里）。
- **响度计算**（见下节）；当前 ReplayGain 仍按标签读取，缺失时兜底 −6 dB。

---

## 基线回归结果（2026-11-25）

在真实曲库 `Q:\MP3Player` 上全量扫描，与旧工具生成的 `.ecov` 基线逐字节比较。
曲库：**5833 个 MP3 + 5 个 WAV = 5838 个 `.npd`**。

| 项目 | 结果 |
|---|---|
| 标题 | **5838 / 5838 完全一致** |
| 回放增益 | 5835 完全一致；3 个差 **±1 LSB**（BASS 侧浮点取整差异，≈0.000015 dB） |
| 封面 | **5825 个字节完全一致**；13 个两边都无封面；存在性/像素差异 **0** |
| 副标题 | 287 个旧工具 bug 修复（旧版只取到空串），其余一致 |
| **`.npd` 整体** | **5549 个逐字节相同**，289 个差异全部来自上述“287 副标题修复 + 3 个 ±1 LSB”（1 首同时命中） |
| `scanlog.txt` | **与基线逐字节相同**（1043 B，13 条无封面 WARN；改为串行递归后顺序仍一致） |
| 性能 | 串行全量写盘约 **121 s**（8 线程并行版约 89 s；现已按原版顺序改为串行） |

`tempdir\TestLibrary2`（113 MP3 + 42 WAV + 22 OGG + 13 FLAC + 12 M4A + 5 AAC = 207 个文件）
在 `rsgain` 响度扫描后用旧工具重新生成过 `.npd`，也做了逐字节对比：

| 格式 | 文件数 | 逐字节相同 | 说明 |
|---|---:|---:|---|
| OGG | 22 | **22** | 标题/副标题/增益/封面全部与基线一致（含 7 个封面字节相同） |
| AAC | 5 | **5** | ID3 APIC / 标签完全一致 |
| MP3 | 113 | 107 | 5 个旧工具副标题 bug 修复 + 1 个 ±1 LSB 增益 |
| M4A | 12 | 4 | 7 个补上 `covr` 封面；`05_fake_mp3.m4a` 内容其实是 MP3，按约定不处理 |
| FLAC | 13 | 2 | 旧工具完全没读 FLAC；新工具读出 Vorbis comment + PICTURE（标题/副标题/增益/封面） |
| WAV | 42 | 6 | 36 个标题/副标题差异是旧工具把 UTF-8 RIFF INFO 当 Latin-1 的乱码，新工具输出正确中文 |
| **合计** | **207** | **146** | 61 个差异全部可解释为“修复旧 bug / 补上旧工具不支持的能力” |

警告数：旧扫描日志 130 条，新工具 116 条（少掉的 15 条正是 FLAC/M4A 现在能读到的
ReplayGain/封面；多出的 1 条是内容不匹配的 `05_fake_mp3.m4a` 无增益）。

> 复现方式：保留旧 `.ecov` 作为基线，用 `Core/Npd/NpdComparer` 做逐项/逐字节比较
> （开发期的对比模式仍保留在扫描内核里，只是不在 UI 暴露）。

---

## 实现要点 / 踩坑记录

1. **GDI+ 默认 JPEG 质量不是 75**：`Bitmap.Save(stream, ImageFormat.Jpeg)` 的默认质量约 90；
   显式传 `EncoderParameter(Quality, 75)` 会让同一张封面从 ~72 KB 掉到 ~44 KB，
   与既有 `.npd` 全部对不上。要复刻旧产物就必须用默认 `Save`。
2. **多 `TXXX` 帧**：不能只取第一条；曲库里存在“空 TXXX + REPLAYGAIN_TRACK_GAIN”的文件。
3. **UTF-16 TXXX 的分隔符是对齐的 2 个 0 字节**，不能按单字节 0x00 切分，否则描述/值会错位。
4. **WAV 标签在 `data` 之后**：必须按 RIFF chunk 头 seek 跳过几十 MB 的 `data`，不能只读前几 KB。
5. **BASS 的显示归一化**（为了与既有 `.npd` 对齐，v2 复刻了其中无害的两条）：
   - 标题首尾的双引号会被去掉（艺术家/专辑的引号保留）；
   - 艺术家里的 `/` 会变成 `; `（专辑里的 `/` 保留）。
6. **旧工具的副标题 bug 不复刻**：`isAlbumNull ? album : artist` 写反了，导致只有艺术家或
   只有专辑时副标题为空；v2 取存在的那个字段。
7. **原子写**：先写 `.tmp`，再 `File.Replace`（FAT/exFAT 回退删除+改名），最后对齐 mtime；
   扫描中断不会留下半截 `.npd`。
8. **串行但顺序稳定**：按“目录内名称排序 + 递归”遍历，逐文件串行处理；警告按遍历顺序
   写进 `scanlog.txt`，与旧工具的顺序一致。封面预览在 UI 侧按 ~350 ms 节流，不逐首刷新。
9. **增量容差**：旧代码用 `TimeSpan.Seconds`（会丢分钟/小时），v2 用 `TotalSeconds > 5`。
10. **单 exe**：WPF + .NET Framework 4.8，无原生 DLL、无 NuGet 运行时依赖；
    文件夹选择用 `IFileOpenDialog`（`FOS_PICKFOLDERS`）COM 互操作，不引 WinForms。

---

## 关于“Windows 自带 API 能不能替代自研解析”

结论：**不能**（已实测/查文档）：

- **Shell 属性系统**（`IPropertyStore` / `SHGetPropertyStoreFromParsingName`）能读
  `System.Title`、`System.Music.Artist/AlbumTitle`、码率/采样率/时长，也能拿封面流；
  但 **读不到 ReplayGain / LUFS / true peak**——Windows 的属性处理器根本不解析
  `TXXX:REPLAYGAIN_*`，`System.Audio.PeakValue` 对 MP3/FLAC/WAV 实测为空。
- Shell 对 **WAV 的 RIFF INFO 覆盖不全**（实测标题/专辑为空），封面流的格式/尺寸也不可控；
  不适合当批量扫描的主数据源。
- **Media Foundation** 是系统自带里唯一靠谱的“解码到 PCM”方案（MP3/WAV 原生支持），
  但没有响度元数据；如果 v2 要算响度，需要 MF `IMFSourceReader` 解 float32 +
  自研 EBU R128（K-weighting、400 ms 块、-70 LUFS / -10 LU 门限）。

因此 v2 的标签/封面全部自研；响度计算作为独立功能留到下一版（当前 ReplayGain 仍按标签读取，
缺失时兜底 −6 dB，与旧工具一致）。

---

## 目录结构

```
MP3InfoScanner2/
├── MP3InfoScanner2.sln
├── build.cmd                     # vswhere 找 MSBuild + /restore
├── .gitignore
├── docs/                         # 界面截图
└── NightPlayerNanoInfoScanner/
    ├── NightPlayerNanoInfoScanner.csproj   # net48 + UseWPF，AssemblyName 沿用旧名
    ├── app.manifest                        # PerMonitorV2 DPI
    ├── Assets/app.ico
    ├── App.xaml / App.xaml.cs              # 全局样式、启动
    ├── Core/
    │   ├── Models/                         # AudioTagInfo、ScanOptions、日志级别
    │   ├── Id3/                            # ID3v2 解析、文本/图片/TXXX/歌词、ID3v1
    │   ├── Wav/                            # RIFF 块遍历 + LIST/INFO
    │   ├── Tags/                           # Vorbis comment、FLAC PICTURE、Vorbis 歌词
    │   ├── Lyrics/                         # LRC 识别/规范化/固件上限截断
    │   ├── Formats/                        # MP3/WAV/OGG/FLAC/M4A/AAC 读取器、注册表
    │   ├── Imaging/                        # 460×460 封面归一化、像素 MAE
    │   ├── Npd/                            # .npd 读写、对比
    │   ├── Scan/                           # 递归串行扫描器、统计、scanlog
    │   └── Util/                           # 路径过滤、UTF-8 截断、原子写、BASS 显示归一化
    ├── Services/                           # 设置、WiFi 配置、文件夹选择器
    ├── ViewModels/                         # MainViewModel、LogItem、命令
    └── Views/                              # MainWindow、WifiConfigWindow、转换器
```

---

## 许可与分发

- 本工具源码遵循 FakePodNanoNightPlayer 项目自身许可；**不含 BASS / BASS.NET / tags.dll**，
  因此不再受 un4seen 商业授权约束。
- 产物可复制为固件 `cdrom` 分区使用的 `spiffs/NightPlayerNanoInfoScanner.exe`，
  再运行 `python tools/pack_cdrom.py` 生成 `spiffs/cdrom.bin`（详见 `ideas_and_exps/CDROM_TOOL.md`）。
- 旧版（BASS/WinForms）实现已从仓库移除；需要对照或还原时从 git 历史取。
