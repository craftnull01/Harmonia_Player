<!-- SPDX-FileCopyrightText: 2026 ZYFDroid -->
<!-- SPDX-License-Identifier: Unlicense -->

# 把安装器改造成自己项目的刷入工具（详细指南）

> 面向：想用这套安装器给自己设备做「一键刷入工具」的人。
> 安装器实现细节见仓库的 `ideas_and_exps/INSTALLER_TOOL.md`；源码就在本目录
> （`related_project/NightPlayerInstaller/`）。
> 许可：**安装器的代码、配置与文档是 Unlicense**（公共领域，拿去改/商用/闭源都行，不用署名）；
> **NightPlayer 的图标、界面素材与设计稿是 MIT**（详见 §11，换成自己的素材即可）。

---

## 0. 你能到手什么

一套已经调好的 Windows 桌面安装器，你只需要提供**内容**：

| 已经有了（不用写） | 你要提供 |
|---|---|
| 五页流程（欢迎 → 连接 → 确认 → 安装 → 完成） | 图标 `.ico` |
| 串口快照检测、手动选串口、刷新 | 两张图（品牌图 + 接线示意图） |
| 探测/刷写/进度/日志、错误翻译、自绘对话框 | 文案（改 JSON，不用写代码） |
| 单 exe（net48 / WPF，用户机器不用装 .NET SDK） | 固件包 `manifest.json`（写或让脚本生成） |
| `--selftest` / `--simulate` / `--screenshots` 自检 | `esptool.exe`（独立分发） |

> 刷写引擎是 **esptool**（不内嵌进 exe）：安装器只负责界面 + 拼命令行 + 解析输出。
> 因此你的芯片只要 esptool 支持，安装器就能刷。

---

## 1. 五分钟最小改造（TL;DR）

```powershell
# 1) 整目录复制到你的仓库（建议保留目录名，脚本里的相对路径都按它算）
xcopy /E /I related_project\NightPlayerInstaller C:\myproj\Installer

# 2) 改 3 个地方：
#    C:\myproj\Installer\NightPlayerInstaller\branding.json   ← 文案/设备名/exe 名
#    C:\myproj\Installer\NightPlayerInstaller\Assets\          ← 图标 + 两张图
#    C:\myproj\Installer\NightPlayerInstaller\NightPlayerInstaller.csproj ← 产物名/产品信息

# 3) 构建
dotnet build C:\myproj\Installer\NightPlayerInstaller\NightPlayerInstaller.csproj -c Release

# 4) 自检（不需要固件包也能跑，会用临时假包）
C:\myproj\Installer\NightPlayerInstaller\bin\Release\NightPlayerInstaller.exe --selftest
```

`--selftest` 期望看到这几行（全部 `[PASS]`，最后 `SELFTEST OK`）：

```
[PASS] 品牌配置：目标设备名非空
[PASS] 品牌配置：设备确认文案里带设备名
[PASS] 品牌图素材可加载
[PASS] 连接示意图可加载
[PASS] 窗口/exe 图标可加载
  图标      : 256x256
```

接着准备 `firmware/`（见 §5），再按 `§9` 逐项验证。

**只改 `branding.json` 里最少这几项就能看变化：**

```json
{
  "installer_exe_name": "MyDevice安装工具.exe",
  "target_device_name": "MyDevice",
  "connection_guide": "请将 {device} 用 USB-C 线连到电脑，然后点「下一步」。"
}
```

其余字段都有内置默认值（通用中文文案），可以先不写。

---

## 2. 目录里有什么（换项目要动哪些）

| 路径 | 作用 | 换项目要改吗 |
|---|---|---|
| `NightPlayerInstaller.csproj` | 工程定义（net48 / WPF / 单 exe / 图标 / 资源） | **是**（产物名、产品信息、图标、资源清单） |
| `branding.json` | 品牌默认值（标题、设备名、文案、素材路径） | **是** |
| `Assets/icon.ico` | exe 文件图标 + 窗口图标 | **是** |
| `Assets/nightplayer_banner.png` | 欢迎页/完成页左侧品牌图 | **是**（或改配置指向新文件名） |
| `Assets/img_flip_usbc.png` | 连接页插线示意图 | **是**（同上） |
| `App.xaml` | 配色、控件样式（按钮/勾选框/进度条/字体） | 想换配色才改 |
| `App.xaml.cs` | 启动入口 + 命令行开关（`--selftest` 等） | 一般不动 |
| `Core/FirmwarePackage.cs` | 解析/校验 `manifest.json` | 一般不动 |
| `Core/Json.cs` | 极简 JSON 解析（不依赖 System.Web） | 不动 |
| `Core/InstallerBranding.cs` | 品牌配置 + `{占位符}` 展开 | 加字段才动 |
| `Core/AssetLoader.cs` | 图片加载（资源或包内文件） | 不动 |
| `Core/SerialPorts.cs` | 串口枚举 + `VID_303A` 过滤 | **换 USB 串口芯片厂商要改** |
| `Core/EsptoolRunner.cs` | 定位 esptool、拼 `write-flash` 参数、跑进程 | 一般不动 |
| `Core/InstallSession.cs` | 探测/刷写/进度换算/错误翻译 | **换芯片要改**（见 §7） |
| `Core/SelfTest.cs` / `ScreenshotMode.cs` / `Diagnostics.cs` | 自检 / 截图 / 命令行诊断 | 一般不动 |
| `ViewModels/MainViewModel.cs` | 页面状态机、绑定数据 | 改流程才动 |
| `Views/*.xaml` | 五页界面 + 自绘对话框 | 改布局才动 |
| `build.cmd` | 本目录一键构建（`dotnet build -c Release`） | 不需要 |

> 内部程序集名（`AssemblyName`）建议**保持 ASCII**：MSBuild 的中间路径用 ASCII 更稳；
> 给用户看的中文 exe 名交给打包脚本改（见 §6），或自行复制改名。

---

## 3. `branding.json` 完整字段

文件位置：本目录下的 `NightPlayerInstaller/branding.json`
（csproj 里以 `<Resource Include="branding.json" />` 编进 exe，作为「manifest 没写 installer 段」时的兜底）。

| 字段 | 默认值 | 说明 |
|---|---|---|
| `installer_exe_name` | `NightPlayer安装工具.exe` | **只在打包时用**：exe 文件名与包目录名；不写进 manifest |
| `window_title` | `{product} 固件安装工具` | 窗口标题 |
| `target_device_name` | `FakePodNano Pro` | 目标设备名，`{device}` 展开成它 |
| `icon` | `/Assets/icon.ico` | 窗口图标 |
| `banner_image` | `/Assets/nightplayer_banner.png` | 欢迎页/完成页左侧品牌图 |
| `connection_guide_image` | `/Assets/img_flip_usbc.png` | 连接页示意图 |
| `connection_guide` | 请将 {device} 插入到电脑… | 连接页说明文字（`\n` 换行） |
| `welcome_title` | `安装 {product} 固件` | 欢迎页标题 |
| `welcome_body` | 开始安装前，建议拔掉电脑上的… | 欢迎页正文 |
| `connect_title` | `将 {device} 连接到电脑` | 连接页标题 |
| `connect_waiting` | `正在等待 {device}…` | 等待设备时的状态行 |
| `confirm_title` | `确认端口信息` | 确认页标题 |
| `ack_settings` | 我确认刷入可能会丢失… | 勾选框②（**必须勾**才能刷） |
| `ack_device` | `我确认连接的设备是 {device}` | 勾选框①（**必须勾**才能刷） |
| `erase_nvs` | `清空 NVS 分区（删除 {product} 的设置数据）` | 勾选框③（可选） |
| `probe_confirm` | 将读取 {port} 上的芯片信息… | 点「下一步」时的确认框 |
| `finish_title` | `安装完成` | 完成页标题 |
| `finish_body` | `设备已经重启到新固件。` | 完成页正文 |

以 `_` 开头的键（如 `_comment`）只当文件内注释，打包时会被过滤掉。

### 3.1 占位符

| 占位符 | 展开成 | 来源 |
|---|---|---|
| `{product}` | 固件产品名 | `manifest.product` |
| `{device}` | 目标设备名 | `target_device_name` |
| `{version}` | 版本号（含 build_type） | `manifest.version` / `build_type` |
| `{chip}` | 芯片的人类可读名（`esp32s31` → `ESP32-S31`） | `manifest.chip` |
| `{port}` | 串口名（`COM11`） | 仅 `probe_confirm` 用到 |

占位符是**英文半角花括号**；写错（比如全角 `｛device｝`）会原样显示。

### 3.2 两层配置的优先级

```
branding.json（编进 exe 的默认值）
        ↓ 被覆盖
manifest.json 的 "installer" 段（打包时由脚本写入，也可以事后手改）
```

所以：**同一个 exe 可以服务多个固件包**——包里 `manifest.installer` 写什么就显示什么；
一个字段不写就沿用 exe 内置默认。

---

## 4. 换素材：规格与做法

| 素材 | 现在用的尺寸 | 显示方式 | 建议 |
|---|---|---|---|
| `icon.ico` | 256×256 基准，含 16/24/32/48/256 五档 | exe 文件图标 + 窗口图标（取最大帧） | 必须是**多尺寸 `.ico`**；用 PNG 直接改名会构建失败 |
| `nightplayer_banner.png` | 432×719（竖图，RGBA） | 左侧 180px 宽**纯黑**栏，等比缩放居中 | 深色/透明底、竖构图；主体别贴边（会被裁边） |
| `img_flip_usbc.png` | 928×677（约 4:3，RGBA） | 连接页固定宽度 320px，等比缩放 | 想换接线图就保持 4:3 左右，别带太厚的外框（界面不再套边框） |

### 4.1 从 PNG 生成多尺寸 ICO

```powershell
python -c "from PIL import Image; Image.open('logo.png').convert('RGBA').save('icon.ico', sizes=[(16,16),(24,24),(32,32),(48,48),(256,256)])"
```

（需要 Pillow；没有的话用 ImageMagick：`magick logo.png -define icon:auto-resize=256,48,32,24,16 icon.ico`）

生成后替换 `NightPlayerInstaller/Assets/icon.ico`。csproj 里已经有：

```xml
<ApplicationIcon>Assets\icon.ico</ApplicationIcon>   <!-- exe 文件图标 -->
<Resource Include="Assets\icon.ico" />               <!-- 窗口图标（Icon 绑定） -->
```

### 4.2 素材路径的两种写法

| 写法 | 例子 | 含义 |
|---|---|---|
| `/Assets/xxx.png` | `/Assets/banner.png` | 编进 exe 的 WPF 资源（要同时在 csproj 的 `<Resource>` 里） |
| 相对/绝对文件路径 | `branding/banner.png` | 按**包根目录**找文件；不重新编译也能换图 |

加载失败时界面**不会报错**，只是不显示那张图/窗口退回 exe 自带图标——
所以改完图片一定跑一次 `--selftest`（会明确告诉你哪张加载不了）。

---

## 5. 适配你的固件包（`manifest.json`）

### 5.1 最小可用 manifest

```json
{
  "schema": 1,
  "product": "MyDevice",
  "version": "1.0.0",
  "chip": "esp32s3",
  "flash": { "mode": "dio", "freq": "80m", "size": "8MB" },
  "esptool": { "path": "esptool.exe" },
  "steps": [
    { "id": "bootloader",      "title": "bootloader", "offset": "0x0",    "file": "bootloader.bin" },
    { "id": "partition-table", "title": "分区表",     "offset": "0x8000", "file": "partition-table.bin" },
    { "id": "factory",         "title": "主固件",     "offset": "0x10000","file": "app.bin" }
  ],
  "installer": { "target_device_name": "MyDevice" }
}
```

- `offset` 按**你的芯片/分区表**填（ESP32 经典是 bootloader `0x1000`，S3 是 `0x0`）；
- `size` 可以省略（安装器按文件实际大小补），`sha256` 可以省略（省略＝不做内容校验，**不推荐**）；
- 写在 `firmware/manifest.json`，`file` 相对 **manifest 所在目录**。

### 5.2 字段一览

| 字段 | 必填 | 说明 |
|---|---|---|
| `schema` | ✓ | 目前只认 `1`；写更大值安装器会提示「请更新安装器」 |
| `product` | ✓ | 产品名，`{product}` 用它 |
| `version` | ✓ | 版本号 |
| `build_type` |  | 显示成「版本（build_type）」 |
| `built_at` |  | 只用于展示/说明文件 |
| `chip` | ✓ | esptool 的芯片名（`esp32s31`/`esp32s3`/`esp32c6`…） |
| `flash.mode/freq/size` | ✓ | 直接传给 `write-flash --flash-mode/--flash-freq/--flash-size` |
| `flash.baud` |  | `0`（默认）= 不传 `--baud` |
| `esptool.path` |  | 默认 `esptool.exe`；见 §5.4 的查找顺序 |
| `esptool.min_version` |  | 仅提示用，不做硬校验 |
| `steps[]` | ✓ | 刷写步骤，按 `offset` 升序执行 |
| `steps[].fill` |  | `"0xFF"` = 没有源文件，安装器现场生成全 0xFF 文件（擦分区用） |
| `factory_reset.steps[]` |  | 勾选「清空 …」时**额外**追加的步骤（一般就是 `fill` 的 nvs） |
| `installer` |  | 品牌配置覆盖，见 §3 |

### 5.3 目录约定与查找顺序

安装器按这个顺序找 manifest（`FirmwarePackage.Locate`）：

```
<exe 目录>\firmware\manifest.json
<exe 目录>\..\firmware\manifest.json
<exe 目录>\..\..\firmware\manifest.json
<exe 目录>\manifest.json
```

文件名也认 `firmware.json`。所以最省事的发布布局就是：

```
MyDevice安装工具_1.0.0\
├── MyDevice安装工具.exe
├── 安装说明.txt
├── tools\esptool.exe
└── firmware\manifest.json + *.bin
```

### 5.4 esptool 查找顺序

```
--esptool 参数（开发用）
→ manifest.esptool.path 相对 firmware\ / 包根 / 包根\tools\
→ 包根\tools\esptool.exe
→ 包根\esptool.exe
→ <exe 目录>\esptool.exe、<exe 目录>\tools\esptool.exe
→ 系统 PATH
```

正式包**一定**把 esptool 放 `tools\esptool.exe`（esptool 是 GPL-2.0，作为独立程序随包分发，
不要塞进你的 exe 里）。版本要能识别你的芯片（`esp32s31` 需要 5.6+）。

---

## 6. 用打包脚本（可选，但强烈建议）

`tools/pack_installer.py`（仓库根的 `tools/`）是给 NightPlayer 写的示例，思路可以直接抄：

| 它做的事 | 你要改的地方 |
|---|---|
| 构建安装器（`dotnet build`，没 dotnet 时找 MSBuild） | 一般不用改 |
| 从 `branding.json` 取 exe 文件名 / 包目录名 / 品牌段 | 不用改（改 branding.json 即可） |
| 从 `build/<variant>/flasher_args.json` 取 bootloader/分区表/app 偏移 | 改成你构建系统的产物（或直接手写偏移表） |
| 从 `partitions.csv` 取 cdrom/font/nvs 偏移与大小 | 改成你的分区表 |
| 校验 magic（`0xE9`/`AA 50`/`NPCD`/`NPF1`）与分区容量 | 只保留你要的校验 |
| 每个文件算 `sha256`、写 `manifest.json` | 保留（这是防半截下载/改包的关键） |
| 生成 `安装说明.txt`（含手动刷入命令）+ 打 zip + `.sha256` | 改文案里的产品名即可 |

只想要「构建 + 打 zip」时：

```powershell
python tools/pack_installer.py -t release --skip-build
# 常用参数：--esptool <路径>  --version 1.0.0  --no-font  --no-cdrom  --no-zip
```

不写 Python 也完全可以：手工维护 `firmware\manifest.json`，用任意压缩工具打 zip。
`sha256` 建议用 `certutil -hashfile <文件> SHA256` 或 PowerShell 的 `Get-FileHash` 生成。

---

## 7. 换芯片 / 换设备识别（少数要改代码的地方）

### 7.1 芯片型号

| 位置 | 改什么 |
|---|---|
| `manifest.chip` | 填 esptool 的芯片名（`esp32s3` 等），`--chip` 参数与 `{chip}` 都从这来 |
| `Core/InstallSession.cs` → `ProbeAsync` | `isS31` 白名单：把 `"ESP32-S31"`/`"ESP32S31"` 换成你的型号；不匹配就拒绝刷写（防刷错设备） |
| `Core/InstallSession.cs` → `TranslateError` | 文案已经用 `{chip}`/`{device}`，一般不用动 |
| `Core/InstallSession.cs` → `SimulatedDeviceSession` | 假日志里的 `ESP32-S31` / `ChipDescription`（只影响 `--simulate` 与截图） |
| `ViewModels/MainViewModel.cs` → `PreviewFill` | 截图用的 `ChipText`（只影响 `--screenshots`） |

### 7.2 串口自动识别

等待页判断「是不是我的设备」靠 `PortEntry.IsEspressif`：

```csharp
Vid == "303A" || DeviceId 里含 "VID_303A"    // Espressif 原生 USB-Serial/JTAG
```

- 你的板子如果是 **Espressif 原生 USB**（S3/C3/C6/S31…）→ 不用改；
- 如果是 **CH340 / CP210x / FTDI** 等 USB 转串口 → 把 VID 换成对应值
  （CH340 `1A86`、CP210x `10C4`、FTDI `0403`；同一个 VID 下有多种设备的话再加 PID 判断）；
- 懒得改代码也行：用户勾「手动选择设备」→ 下拉框选串口 → 下一步（WMI 不可用时也能用）。

### 7.3 不需要「清空设置」怎么办

第三个勾选框是「清空 NVS」语义，对应 `manifest.factory_reset.steps`。如果你的设备没有
这个分区，两种做法：

1. 给 `factory_reset.steps` 一个真正要擦的分区（比如 `fill: "0xFF"` 的 userdata 分区），
   并把 `branding.erase_nvs` 文案改成「清空用户数据」；
2. 完全不要这个功能：删掉 manifest 的 `factory_reset`，并在 `Views/ConfirmPage.xaml`
   里删掉第三个 `CheckBox`（`MainViewModel.EraseNvs` 可以留着不用）。

---

## 8. 界面能改到什么程度

| 想改的 | 怎么改 | 要写代码吗 |
|---|---|---|
| 窗口标题、设备名、各页文案、三个勾选框文字 | `branding.json` / `manifest.installer` | 否 |
| 图标、品牌图、接线示意图 | 换 `Assets/` 文件或配置指向包内文件 | 否 |
| 主色、字体、圆角、按钮高度 | `App.xaml` 的 `AccentBrush` / `AppFont` / 样式 | 否（XAML） |
| 窗口尺寸（760×500，不可拉伸） | `Views/MainWindow.xaml` 的 `Width/Height/ResizeMode` | 否（XAML） |
| 五页顺序、加页、改校验逻辑 | `MainViewModel` + `Views/*.xaml` | 是（C#） |
| 分区/刷写内容 | `manifest.json` | 否 |
| 芯片白名单、VID 过滤、esptool 参数 | 见 §7 | 是（少量 C#） |

> 改配色/控件时注意：`App.xaml` 里的**隐式 `TextBlock` 样式不要设 `Foreground`**，
> 否则会盖掉按钮模板里的白字（蓝底按钮变灰字），这是踩过的坑。

---

## 9. 验证清单（改完照着跑）

| # | 做什么 | 期望 |
|---|---|---|
| 1 | `dotnet build ... -c Release` | 0 警告 0 错误；`bin\Release` 只有一个 exe（附带的 `.exe.config` 可不分发） |
| 2 | `...\NightPlayerInstaller.exe --selftest` | 全部 `[PASS]`，`SELFTEST OK`；品牌配置/三张素材/图标都有检查 |
| 3 | `--screenshots <目录>` | 五个页面 PNG；日志里有 `窗口图标：256x256（来自品牌配置）` |
| 4 | `--simulate` | 窗口标题带「（模拟模式）」，五页能走完、进度到 100% |
| 5 | 打包后**在包根目录**跑 `--selftest` | 真实 manifest 的每段都 `[PASS]`，段数与固件一致 |
| 6 | 真机 `--probe COMx` | 打印你的芯片型号；不是目标芯片会被拒绝 |
| 7 | 真机 `--flash COMx`（可选 `--erase-nvs`） | 每段 `Hash of data verified.`，设备自动重启 |
| 8 | 资源管理器看 exe 图标 | 是你换的图标（还可在窗口标题栏/任务栏确认） |

`--selftest` / `--probe` / `--flash` 的日志固定写到 `%TEMP%\NightPlayerInstaller_*.log`；
`--screenshots` 写到 `%TEMP%\NightPlayerInstaller_screenshots.log`。

---

## 10. 常见坑

1. **只拷 exe 就发出去** → 用户运行后提示「请先解压整个压缩包」：必须连 `firmware\` 一起。
2. **改了文案没生效** → 优先看 `manifest.installer`：它会覆盖 `branding.json`；
   改完 manifest 要重新打开安装器。
3. **图片路径写错不报错** → 只是不显示（退回内置图）。跑 `--selftest` 看「素材可加载」。
4. **`icon.ico` 用了单尺寸或 PNG 改名** → 构建报错；按 §4.1 生成多尺寸 ICO。
5. **`sha256` 忘记重算** → 安装器报「文件校验失败」；改过 bin 就重新生成或删掉该字段。
6. **`offset` 按错芯片填** → 轻则启动失败，重则刷坏设备；先确认自己芯片的 bootloader 偏移。
7. **esptool 太旧** → `Invalid value for '--chip'`；用能识别你芯片的版本（S31 需 5.6+）。
8. **esptool 被塞进 exe / 一起编译** → 不要（GPL-2.0 独立程序，随包分发即可）。
9. **杀毒软件误报 esptool.exe** → PyInstaller 单文件常见误报；把 `tools\` 加白名单或换官方发行版。
10. **中文路径 + `cmd /c start`** → 启动参数可能丢失；用 PowerShell 直接调用或双击。
11. **需要 .NET Framework 4.8** → Win10 1903+ / Win11 自带；Win7 需单独安装。
12. **改 `App.xaml` 后按钮字变灰** → 见 §8 的隐式 `TextBlock` 提醒。

---

## 11. 许可

| 内容 | 许可 | 你要做什么 |
|---|---|---|
| 安装器代码（`*.cs` / `*.xaml` / `*.csproj` / `app.manifest`） | Unlicense | 什么都不用做 |
| 配置（`branding.json`）与文档（`README.md`、本指南） | Unlicense | 什么都不用做 |
| 仓库根的 `tools/pack_installer.py` | Unlicense | 什么都不用做 |
| **NightPlayer 的图标与界面素材**：`assets/**`、`NightPlayerInstaller/Assets/**`（`icon.ico`、banner、接线图）、`fakepodnano_installer_artdesign.pptx`、`docs/**` 截图 | **MIT** | 继续用就保留版权与许可声明（`LICENSES/MIT.txt`）；换成你自己的素材则不受限制 |

- 你换进去的图标/图片/文案，版权归你自己。
- 例外：**esptool** 是 GPL-2.0（独立程序，随包分发不传染你的代码）；WPF/.NET 是微软的运行时组件。
- 一句话：**工具拿走随便用；NightPlayer 的品牌视觉别直接搬**（要搬就保留 MIT 声明）。
