# 电脑版一键刷入工具（NightPlayerInstaller）

> 对应 `FUTURE_PLAN.md` #60「电脑版一键刷入工具」。
> 设计稿：`related_project/NightPlayerInstaller/fakepodnano_installer_artdesign.pptx`（幻灯片 4~8，五页流程）。
> 源码：`related_project/NightPlayerInstaller/`（C# + WPF，net48，单 exe）。
> 打包脚本：`tools/pack_installer.py`。
> 许可：安装器的**代码、配置与文档是 Unlicense**（可直接拿去改成其它项目的安装器）；
> **NightPlayer 的图标、界面素材与设计稿仍是 MIT**（品牌资产，见 §3.2 与 `LICENSING.md`）。
> **想把它改成自己项目的安装器？按 `../related_project/NightPlayerInstaller/REUSE_GUIDE.md` 一步步做。**

---

## 1. 目标

把「下载一个压缩包 → 解压 → 双击 exe → 插上播放器 → 点两下」做成完整链路：

- 用户**不需要**装 Python / ESP-IDF / 驱动（S31 是原生 USB-Serial/JTAG，Win10/11 自带驱动）；
- 刷写内容由**包内 `firmware/manifest.json`** 决定（偏移、文件、sha256、要不要清 NVS），
  改分区/换字体只要重跑打包脚本，安装器不用改；
- **升级默认保留设置**（不动 `nvs`），勾选「清空 NVS」才恢复出厂；
- esptool **不内嵌**进 exe，而是和固件一起放在 `tools/esptool.exe`（GPL 工具与 MIT 代码分开分发）。

## 2. 包结构

```
NightPlayer安装工具_<版本>\
├── NightPlayer安装工具.exe      安装器（放包根目录，用户双击这个）
├── 安装说明.txt
├── tools\
│   └── esptool.exe              刷写引擎（支持 ESP32-S31 的 5.6+）
└── firmware\
    ├── manifest.json
    ├── bootloader.bin     @0x2000
    ├── partition-table.bin@0x8000
    ├── factory.bin        @0x10000   （表世界 + 里世界分支，唯一一份 app）
    ├── cdrom.bin          @0x410000  （电脑版工具镜像，可选）
    └── font.npf           @0x600000  （NPF1 全字库，可选）
```

安装器找 manifest 的顺序（`FirmwarePackage.Locate`）：
`exe 目录\firmware` → `exe 目录\..\firmware` → `exe 目录\..\..\firmware` → `exe 目录`，
文件名 `manifest.json` 或 `firmware.json`。都不存在就弹「请先把整个压缩包解压」。

> 构建产物的内部程序集名仍是 `NightPlayerInstaller`（`AssemblyName`），
> 中文名 `NightPlayer安装工具.exe` 由 `tools/pack_installer.py` 在打包时重命名，
> 这样 MSBuild 的中间路径保持 ASCII、不影响构建。
>
> exe 文件图标与窗口图标都是 `Assets/icon.ico`（多尺寸 16/24/32/48/256）：
> csproj 里 `ApplicationIcon` 给 exe、`Resource` 给 `Window.Icon` 绑定；
> 打包后根目录仍然只有 4 项，图标不单独放文件。

## 3. manifest.json

```json
{
  "schema": 1,
  "product": "NightPlayer",
  "version": "2.0.0.0-alpha-3",
  "build_type": "release",
  "built_at": "2026-11-30T14:08:41+08:00",
  "chip": "esp32s31",
  "flash": { "mode": "dio", "freq": "80m", "size": "16MB", "baud": 0 },
  "esptool": { "path": "esptool.exe", "min_version": "5.6" },
  "steps": [
    { "id": "bootloader", "title": "bootloader", "offset": "0x2000", "file": "bootloader.bin",
      "size": 15376, "sha256": "…" }
  ],
  "factory_reset": {
    "steps": [
      { "id": "nvs", "title": "NVS 分区（清空设置）", "offset": "0x9000", "size": 24576, "fill": "0xFF" }
    ]
  }
}
```

### 3.1 刷写字段

| 字段 | 说明 |
|---|---|
| `steps[]` | 正常刷写步骤，按 `offset` 升序执行；`offset` 接受 `"0x2000"` 或数字 |
| `file` | 相对 manifest 所在目录的文件名；打包脚本会填好 `size` 与 `sha256` |
| `factory_reset.steps[]` | 勾「清空 NVS」时**额外**插入的步骤；`fill: "0xFF"` 表示没有源文件，由安装器现场生成全 `0xFF` 文件（写 0xFF 与擦除等价） |
| `flash.baud` | 0 = 不传 `--baud`（USB-Serial/JTAG 下波特率无实际意义，默认最稳） |
| `esptool.min_version` | 仅用于提示，不做硬校验 |
| `installer` | 安装器界面配置（品牌），见 §3.2 |

安装器启动时会**校验每个文件的 size 与 sha256**，不一致直接报错（防止半截下载/改包）。

### 3.2 `installer` 段（品牌配置）

安装器的窗口标题、目标设备名、各页文案、图标与图片**都不写死在代码里**：

- 默认值：`related_project/NightPlayerInstaller/NightPlayerInstaller/branding.json`
  （同时被编进 exe 当兜底）；
- 打包脚本把同一份配置写进 `manifest.installer`，运行时装**这份覆盖 exe 内置值**。

所以「改配置 + 换图标/图片」就能把安装器改造成其它项目的安装器，不用动 C#：

```json
"installer": {
  "window_title": "{product} 固件安装工具",
  "target_device_name": "FakePodNano Pro",
  "icon": "/Assets/icon.ico",
  "banner_image": "/Assets/nightplayer_banner.png",
  "connection_guide_image": "/Assets/img_flip_usbc.png",
  "connection_guide": "请将 {device} 插入到电脑。若已经连接，请拔掉后等待 5 秒重新插入。…",
  "welcome_title": "安装 {product} 固件",
  "welcome_body": "开始安装前，建议拔掉电脑上的其它非必要设备，并关闭其它程序。",
  "connect_title": "将 {device} 连接到电脑",
  "connect_waiting": "正在等待 {device}…",
  "confirm_title": "确认端口信息",
  "ack_settings": "我确认刷入可能会丢失现有其它固件的设置信息（从 {product} 升级不会丢失设置）",
  "ack_device": "我确认连接的设备是 {device}",
  "erase_nvs": "清空 NVS 分区（删除 {product} 的设置数据）",
  "probe_confirm": "将读取 {port} 上的芯片信息，{device} 会被重启一次。\n\n是否继续？",
  "finish_title": "安装完成",
  "finish_body": "设备已经重启到新固件。"
}
```

| 字段 | 作用 |
|---|---|
| `window_title` | 窗口标题 |
| `target_device_name` | 目标设备名，供 `{device}` 展开（默认 `FakePodNano Pro`） |
| `connection_guide` / `connection_guide_image` | 连接页说明文字 / 插线示意图 |
| `banner_image` | 欢迎页、完成页左侧品牌图 |
| `icon` | 窗口图标（exe 文件图标在编译期由 `ApplicationIcon` 决定） |
| `welcome_*` / `connect_*` / `confirm_*` / `finish_*` | 各页标题与正文 |
| `ack_settings` / `ack_device` / `erase_nvs` | 确认页三个勾选框的文字 |
| `probe_confirm` | 点「下一步」时的确认框 |
| `installer_exe_name` | **只在打包脚本用**：exe 文件名与包目录名（不写进 manifest） |

- 占位符：`{product}`（`manifest.product`）、`{device}`（`target_device_name`）、
  `{version}`、`{chip}`（`esp32s31` → `ESP32-S31`）、`{port}`（仅 `probe_confirm`）。
- 素材路径两种写法：`/Assets/xxx.png` → 编进 exe 的资源；相对路径（如 `branding/banner.png`）
  → 按**包根目录**找文件，可以不重新编译就换图。加载失败时退回内置素材，不影响安装流程。
- 换项目的最短步骤：改 `branding.json` 的 `target_device_name` 与 `installer_exe_name`，
  换 `NightPlayerInstaller/Assets/` 里的 `icon.ico`、`nightplayer_banner.png`、
  `img_flip_usbc.png`，再跑 `python tools/pack_installer.py -t release`。

## 4. 五页流程与状态机

```
Welcome ──下一步──▶ Connect ──确认框+探测──▶ Confirm ──开始刷入──▶ Install ──成功自动跳转──▶ Finish
   ▲                   │  ▲                 │ 上一步                 │
   │                   │  └─────────────────┘                        │ 失败：重试 → Confirm
   └──取消─────────────┴──────────────── 退出 ───────────────────────┘
```

- **Welcome**：显示固件版本 / 目标芯片 / 分区数 / 总大小（来自 manifest）。
- **Connect**：进入页面时对当前串口做**快照**，之后每 700 ms 刷新：
  - 端口**减少** → 快照同步减少（若少的正是已检测到的设备，则清空选中、按钮变灰）；
  - 端口**增加**且命中搜索规则（Espressif `VID_303A`）→ 状态显示「已检测到 COMxx」并
    点亮「下一步」，**不自动跳页**（用户决定什么时候继续）；
  - 端口增加但没命中规则 → 只记进快照，不提示。
  - 勾选「**手动选择设备**」→ 停止自动检测，显示串口下拉框 + 刷新按钮，选好后点「下一步」。
  - 点「下一步」先弹**确认框**（会重启设备），确认后才跑 `esptool … flash-id`。
    探测成功进确认页；失败留在本页并给出可操作提示（拔插 / 换 USB-C 面 / 关串口监视器）。
- **Confirm**：端口 / USB 路径 / 芯片型号（必须匹配 `ESP32-S31`）+ **三个勾选框**：
  ①「我确认连接的设备是 FakePodNano Pro」（`ack_device`，**必须勾**）
  ② 确认刷入风险（`ack_settings`，**必须勾**）③ 清空 NVS（`erase_nvs`，可选、默认不勾）。
  前两个都勾上才启用「开始刷入」；每次探测成功都会把它们重置为未勾。
- **Install**：`（n/总数）分区名` + 绿色进度条 + 黑底 esptool 日志。
  **成功 → 停留约 1.4 秒显示 100% 后自动进入「安装完成」页**，不需要点按钮；
  失败 → 显示翻译后的原因 + 建议，按钮变成「重试 / 退出」。
- **Finish**：提示设备已重启到新固件。

安装中关闭窗口会被拦下（`MainViewModel.ConfirmClose` → 自绘对话框）。
所有提示/确认都是自绘 `AppDialog`（`Views/AppDialog.xaml`），与电脑版扫描工具同款，
不用系统 MessageBox。

## 5. 与 esptool 的协作

### 5.1 命令行

```
esptool.exe --chip esp32s31 --port COM11 \
    --before default-reset --after hard-reset \
    write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m \
    0x2000  …\bootloader.bin \
    0x8000  …\partition-table.bin \
    0x10000 …\factory.bin \
    0x410000 …\cdrom.bin \
    0x600000 …\font.npf
```

- 参数取自 manifest 与 `build/<variant>/flasher_args.json`（打包时写入），不写死；
- `esptool version` 读不到 ≥5 的版本时自动改用 v4 的下划线写法（`write_flash` / `--flash_mode`）；
- 子进程环境强制 `NO_COLOR=1`、`COLUMNS=240`（避免 Rich 把进度行折行）、`PYTHONIOENCODING=utf-8`；
- stdout/stderr 一起读，按 `\r`/`\n` 切行（esptool 的进度行可能只用 `\r` 刷新）。

### 5.2 进度口径

esptool 的写flash进度是「每个文件一条进度条」，且压缩传输时 `advance` 是压缩后字节，
直接用它算整包会偏小。安装器改成**按地址算**：

- 每个文件开始时会打印 `Flash will be erased from 0x10000 to 0x40ffff...` → 知道当前是第几段；
- 每次 `Writing at 0x0001A000 …` → 当前地址，`本段已完成 = 地址 − 本段起始`；
- `整包百分比 = (之前各段字节和 + 本段已完成) / 总字节`。

这样无论是否压缩、块大小多少，进度都和真实写入量一致，也天然给出「(3/5) 电脑版工具」这类步骤文案。

### 5.3 错误翻译

| esptool 输出 | 界面提示 |
|---|---|
| `Failed to connect` | 无法连接播放器：确认数据线、拔插等 5 秒、USB-C 换面、关掉串口监视器 |
| `This chip is …` | 不是 ESP32-S31，**不刷**（防止把别的 ESP32 刷成砖） |
| `Access is denied` / `could not open port` | 串口被占用 |
| `Invalid value for '--chip'` | esptool 太旧，需要 5.6+ |
| `MD5 of file does not match` | 写入校验失败，建议重试/换口 |

## 6. 打包脚本 `tools/pack_installer.py`

```powershell
idfc build -t release                     # 固件（唯一一份 app）
python tools/pack_installer.py -t release # 构建安装器 + 组装包 + 打 zip
```

做这些事：

1. `dotnet build`（没有 dotnet 时用 vswhere 找 MSBuild）构建 WPF 工程；
2. 把产物重命名成 `NightPlayer安装工具.exe` 拷到**包根目录**，`esptool.exe` 从 PATH/参数拷到 `tools\`；
3. 从 `build/<variant>/flasher_args.json` 取 bootloader / 分区表 / app 的偏移与文件，
   从 `partitions.csv` 取 `cdrom` / `font` / `nvs` 的偏移与大小；
4. 校验 magic（bootloader/app `0xE9`、分区表 `AA 50`、cdrom `NPCD`、字体 `NPF1`）与分区容量；
5. 拷贝成固定名字、算 sha256、写 `firmware/manifest.json`；
6. 生成 `安装说明.txt`（含按 manifest 现场拼出的**手动刷入命令**），最后打
   `dist/NightPlayer安装工具_<版本>.zip` + `.sha256`。

常用参数：`--skip-build`、`--no-font`、`--no-cdrom`、`--esptool <path>`、`--version`、`--no-zip`。

## 7. 开发者诊断开关

```powershell
NightPlayerInstaller.exe --simulate             # 假设备走完整流程（验收界面）
NightPlayerInstaller.exe --selftest             # 无界面自检，退出码 0 = 通过
NightPlayerInstaller.exe --probe COM11          # 真实探测（同一套 RealDeviceSession）
NightPlayerInstaller.exe --flash COM11 [--erase-nvs]   # 无界面真实刷写
NightPlayerInstaller.exe --screenshots <目录>   # 五个页面渲染成 PNG（docs/ui-*.png）
```

日志固定写 `%TEMP%\NightPlayerInstaller_selftest.log` / `_probe.log` / `_flash.log`。

> 沙箱/受限环境里 PyInstaller 版 esptool.exe 可能无法释放临时文件（`frozen` 解压被拦截）。
> 这种环境测试改用 ESP-IDF 自带的 `…\python_env\…\venv\Scripts\esptool.exe`（5.6.0）：
> `--esptool "<IDF venv>\Scripts\esptool.exe"`。

## 8. 实测记录

### 8.1 静态/模拟

- `--selftest`：SELFTEST OK（manifest 解析、文件大小/sha256 校验、模拟刷写 100%、
  命令行拼装、无空文件名参数）。
- 解压最终 zip 后在包根目录再跑 `--selftest`（中文 exe 名 + `firmware/` 同级布局）：
  SELFTEST OK（5 段 + nvs 共 6 段全部校验）。
- `--screenshots`：五页 + 自绘确认框渲染正常，见
  `related_project/NightPlayerInstaller/docs/ui-*.png`（窗口 760×500，紧凑版）。
- `--simulate`：窗口正常启动（标题带「模拟模式」）。

### 8.2 真机（2026-11-30，COM11，ESP32-S31 rev v0.0，MAC `1c:29:04:d1:5b:50`）

测试机原本就是 `2.0.0.0-alpha-3` 发行版，因此不需要整片备份（随时可由同一个包刷回）。
界面交互（快照识别、确认框、自动跳转）由用户在正常桌面环境实测；下面是同一条
`RealDeviceSession` 代码路径的无界面回归数据：

| 项目 | 结果 |
|---|---|
| 探测（`--probe COM11`） | `ESP32-S31 (revision v0.0)`，16 MB flash，USB-Serial/JTAG |
| 完整刷写（`--flash COM11`，5 段 8,140,660 B） | **5/5 通过**，约 **76 s** |
| 分段耗时 | bootloader 0.3 s（11088 B 压缩）/ 分区表 0.1 s / 主固件 37.2 s（733 kbit/s，压缩 2,018,308 B）/ cdrom 2.2 s / 字库 34.5 s（1035 kbit/s） |
| 校验 | 每段都出现 `Hash of data verified.`；结束时硬复位 |
| 刷完开机 | `App version: 2.0.0.0-alpha-3`、`playlist loaded: dirs=173 songs=9049`、`App started` |
| 恢复出厂（nvs 写 0xFF） | 用只含 nvs 步骤的测试 manifest 走同一 `--flash` 路径：24 KB 0xFF（压缩后 47 B）写入 + 校验通过 |
| nvs 还原 | 用刷写前 `read-flash 0x9000 0x6000` 的备份写回 → 开机 `config_store` 恢复 `vol=16 bright=17 loop=2 eq=原道StringSnow.eq slot=4` |

进度口径实测：主固件段最后几次 esptool 进度更新不一定会发出，所以安装器在
`Wrote N bytes at 0x...` 那一行把该段补满到 100%，再进入下一段（日志里的百分比因此是单调的）。

> 开发机沙箱里 WMI 被限制，`--ports` 会退化到注册表枚举（只有 COM 号、没有 VID/PID）；
> 正常桌面环境 WMI 可用，等待页能按 `VID_303A&PID_1001` 自动认出播放器。

### 8.3 品牌化改版（2026-11-30）

- `--selftest` 新增三项检查：品牌配置（设备名非空、`ack_device`/`connection_guide` 里带设备名）、
  三张素材（品牌图/示意图/图标）能从资源里解码、图标取 ICO 最大帧（256×256）。
- 用一个假包（`product=TestPlayer`、`target_device_name=TestDevice X1`、banner 走包内相对路径）
  跑 `--screenshots`：标题、设备名、文案、包内图片全部按 manifest 的 `installer` 段生效。
- `tools/pack_installer.py` 已把 `branding.json` 写进 `manifest.installer`；
  重打 `2.0.0.0-alpha-3` 包后，包根 `--selftest` 仍 6/6 通过，根目录仍是
  `exe / 安装说明.txt / tools\ / firmware\` 四项。
- 窗口图标：`--screenshots` 日志会打印 `窗口图标：256x256（来自品牌配置）`；
  exe 文件图标用 `[System.Drawing.Icon]::ExtractAssociatedIcon` 验证为 32×32（多尺寸 ICO）。

## 9. 已知限制 / 后续可做

- esptool 必须支持 `esp32s31`（5.6+）；更老的版本只能装包提示，不能刷。
- 安装包体积主要是 `esptool.exe`（PyInstaller 单文件 ~14 MiB），固件本体 7.8 MiB（压缩前）。
- 目前不校验「设备上已有固件版本」，同一个包重复刷是允许的（幂等）。
- 将来可做：安装前 `--skip-flashed`（esptool 支持比较 flash 内容跳过相同分区）、
  安装完成后自动读一次 MAC/版本做「安装结果回执」。
