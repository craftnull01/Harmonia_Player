<!-- SPDX-FileCopyrightText: 2026 ZYFDroid -->
<!-- SPDX-License-Identifier: Unlicense -->

# NightPlayerInstaller · 电脑版固件安装工具（WPF / C#）

> **一句话**：双击包根目录的 `NightPlayer安装工具.exe`，按提示把播放器插上电脑，就能把
> `firmware\` 里的固件写进 FakePodNano Pro（ESP32-S31），不需要装 Python / ESP-IDF。
>
> 设计稿见本目录 `fakepodnano_installer_artdesign.pptx`（五页：欢迎 → 连接 → 确认 → 安装 → 完成），
> 实现说明与刷写协议细节见 [`INSTALLER_TOOL.md`](../../ideas_and_exps/INSTALLER_TOOL.md)。
>
> 本工具的**代码、配置与文档**按 **Unlicense** 发布：可以随便拿去改成别的项目的安装器，
> 不需要署名，也不要求衍生作品开源；**NightPlayer 的图标、界面素材与设计稿仍是 MIT**（品牌资产，
> 见 §「许可」）。**详细改造步骤见 [`REUSE_GUIDE.md`](REUSE_GUIDE.md)。**

![安装界面](docs/ui-welcome.png)

## 页面流程

| 页面 | 做什么 |
|---|---|
| 欢迎 | 说明注意事项，显示固件版本/芯片/大小；「下一步」进入等待 |
| 等待设备 | 展示插线与「USB-C 换一个面」示意图；对串口做快照并每 700 ms 刷新，出现**新增**的 Espressif 设备（`VID_303A`）就显示「已检测到 COMxx」并点亮「下一步」（不自动跳页）。勾选「手动选择设备」可改为下拉选串口 + 刷新 |
| 确认端口信息 | 点「下一步」会先弹确认框（会重启设备），探测成功后显示端口、USB 路径、芯片型号（绿色对勾）；三个勾选框：① 确认「连接的设备是 FakePodNano Pro」（**必须勾**）② 确认风险（**必须勾**）③ 清空 NVS（默认不勾，升级不丢设置） |
| 正在安装 | 步骤进度（如「正在安装（3/5）电脑版工具」）、绿色进度条、黑底 esptool 原始日志；成功后**自动跳到完成页** |
| 安装完成 | 提示设备已重启到新固件，点「退出」 |

![确认页](docs/ui-confirm.png)
![安装页](docs/ui-install.png)
![自绘确认框](docs/ui-dialog.png)

## 品牌配置：改造成其它项目的安装器

标题、目标设备名、各页文案、图标与图片都不写死在代码里：

| 位置 | 作用 |
|---|---|
| `NightPlayerInstaller/branding.json` | **唯一事实源**：窗口标题、目标设备名、连接指引文字与示意图、欢迎/完成页文案、三个勾选框文案、图标与图片路径、exe 文件名 |
| `NightPlayerInstaller/Assets/icon.ico` | exe 文件图标 + 窗口图标（`ApplicationIcon` + `Resource`） |
| `NightPlayerInstaller/Assets/nightplayer_banner.png` | 欢迎页/完成页左侧品牌图 |
| `NightPlayerInstaller/Assets/img_flip_usbc.png` | 连接页插线示意图 |

改法（不需要动 C#）：

1. 改 `branding.json`：至少把 `target_device_name` 改成你的设备名、`installer_exe_name` 改成你要的
   exe 文件名；文案里可以用 `{product}` `{device}` `{version}` `{chip}` `{port}` 占位符；
2. 换 `Assets/` 里的图标与两张图（比例建议和现在一致：品牌图接近 1:1、示意图约 300×200）；
3. 重新构建并打包：`tools/pack_installer.py` 会把 `branding.json`（去掉 `_` 开头的说明键和
   `installer_exe_name`）写进 `firmware/manifest.json` 的 `installer` 段。

`manifest.json` 的 `installer` 段在运行时覆盖 exe 内置的默认值，所以**打包后**改它（或直接改包里的
`firmware\manifest.json`）也能换标题/设备名/文案，不用重新编译。图片还可以写成包内相对路径
（例如 `"banner_image": "branding/banner.png"`），安装器会相对**包根目录**找文件。

## 构建

要求：Windows 10/11 + .NET SDK（或 VS 2022/2026 的 MSBuild）。目标框架 `net48`，
产物是**单个 exe**，用户机器不需要安装 .NET 运行时。

```powershell
# 只构建安装器
dotnet build related_project\NightPlayerInstaller\NightPlayerInstaller\NightPlayerInstaller.csproj -c Release

# 组装完整安装包（构建安装器 + 拷贝固件 + 写 manifest + 打 zip）
idfc build -t release
python tools/pack_installer.py -t release
# → dist/NightPlayerInstaller_<版本>/{tools,firmware} 与同名 .zip
```

产物目录约定（安装器就按这个顺序找 `firmware\manifest.json`）：

```
NightPlayer安装工具_<版本>\
├── NightPlayer安装工具.exe        安装器（双击这个）
├── 安装说明.txt
├── tools\
│   └── esptool.exe                刷写引擎（随包分发，安装器自动调用）
└── firmware\
    ├── manifest.json               分区表 + sha256（安装器据此决定写哪里）
    ├── bootloader.bin  partition-table.bin  factory.bin
    ├── cdrom.bin                   电脑版工具镜像（可选）
    └── font.npf                    系统字库（可选）
```

> 只把 exe 拖出来（或直接在压缩包里双击）会因为找不到 `firmware\manifest.json` 而提示
> 「请先解压整个压缩包」。

## 开发/排障用的命令行

这些开关不影响正常双击运行（开发构建在
`related_project\NightPlayerInstaller\NightPlayerInstaller\bin\Release\NightPlayerInstaller.exe`，
打包后则是根目录的 `NightPlayer安装工具.exe`，参数完全相同）：

```powershell
NightPlayer安装工具.exe --simulate                      # 模拟模式：不碰设备，走完整流程（验收界面）
NightPlayer安装工具.exe --selftest                      # 无界面自检（解析/校验/模拟刷写），退出码 0 = 通过
NightPlayer安装工具.exe --ports                         # 列出串口并标注 VID/PID（识别不到设备时先跑这个）
NightPlayer安装工具.exe --probe COM11                   # 真实探测一次（与界面同一套代码），日志写到 %TEMP%
NightPlayer安装工具.exe --flash COM11 [--erase-nvs]     # 无界面真实刷写（开发者回归用）
NightPlayer安装工具.exe --screenshots <目录>            # 把五个页面渲染成 PNG（文档配图）
NightPlayer安装工具.exe --manifest <json> --esptool <exe>   # 指定固件包/esptool 路径
```

`--ports` / `--probe` / `--flash` / `--selftest` 的日志固定写到
`%TEMP%\NightPlayerInstaller_*.log`，方便贴给开发者。

## 关键实现点

1. **刷写引擎用 esptool**（不内嵌、不自己实现协议）：安装器按 manifest 拼
   `esptool --chip esp32s31 -p COMx write-flash --flash-mode … <offset> <file> …`，
   并把输出解析成「第几段 / 第几段 + 百分比 + 日志」。esptool 支持 v4（下划线）与
   v5（连字符）两种子命令写法，按 `esptool version` 自动选。
2. **进度按 flash 地址算**：esptool 的进度行 `Writing at 0x00010000 …` 给出当前写入地址，
   用「地址 − 本段起始」推算本段完成量，再按各段大小加权得到整包百分比——
   压缩传输时也不会失真。
3. **升级不丢设置**：「清空 NVS」不勾时完全不碰 `nvs`；勾了则现场生成 24 KB 全 `0xFF`
   文件写到 `0x9000`（与擦除等价）。播放列表在 SD 卡上，刷固件始终不影响。
4. **串口枚举**复用 idfc 的做法：WMI `Win32_PnPEntity` 里带 `(COMx)` 的设备，
   从 DeviceID 里取 VID/PID；等待页用「进入页面前的串口快照」判断**新增**设备。
5. **失败都会给出可操作提示**：连不上（拔插/换 USB-C 面/关掉串口监视器）、芯片不匹配
   （不是 ESP32-S31，不刷）、串口被占用、MD5 校验失败等。

## 已知限制

- esptool 必须是**支持 ESP32-S31 的 5.6+**；旧版会报 `Invalid value for '--chip'`（界面会提示）。
- 安装器不做驱动安装：S31 是原生 USB-Serial/JTAG，Win10/11 自带驱动。
- 烧录过程中请勿拔线；关窗会被拦下（安装中不允许关闭）。

## 许可

| 内容 | 许可 |
|---|---|
| 安装器代码（`*.cs` / `*.xaml` / `*.csproj` / `app.manifest`）、配置 `branding.json`、本 README 与 `REUSE_GUIDE.md` | **Unlicense**（公共领域，随便用，不用署名） |
| `tools/pack_installer.py`（仓库根，打包脚本） | **Unlicense** |
| **NightPlayer 品牌素材**：`assets/**`、`NightPlayerInstaller/Assets/**`（`icon.ico`、banner、接线图）、`fakepodnano_installer_artdesign.pptx`、`docs/**` 界面截图 | **MIT**（继续使用需保留版权与许可声明，见仓库 `LICENSES/MIT.txt`） |

改成自己项目时，把品牌素材换成自己的，就只受 Unlicense 约束（无需署名）。
逐文件声明见仓库根 `REUSE.toml` 与 `LICENSING.md`。
