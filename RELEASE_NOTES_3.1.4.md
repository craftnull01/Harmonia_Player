# Harmonia Player v3.1.4 发布说明

发布日期：2026-12-29  
适用硬件：FakePodNano Pro（ESP32-S31）

## 版本亮点

Harmonia Player v3.1.4 是蓝牙连续播放稳定性修复版，保留 v3.1.3 的 Harmonia 界面、曲库与歌词、安全飞地录音机、WiFi 传歌及三种待机表盘。

### 蓝牙播放断续修复

- 修复从蓝牙搜索结果点选耳机后，设备在建立 A2DP 连接和播放时仍继续进行经典蓝牙搜索的问题。搜索与音频发送争抢控制器时隙，会导致发送队列溢出、音频包被丢弃并最终触发链路超时；表现就是播放时反复短暂断音或断连。
- 现在在配对前、链路建立时以及开始串流前，都会先取消仍在进行的搜索，并等待协议栈确认搜索停止后再继续。
- 真机复测：修复前连接后连续出现 200 次音频发送队列溢出，丢包数最多 236、欠载 91 次并超时；修复后从搜索列表点选 QCY 耳机立即停止搜索，连续发送 1663 个音频包，丢包 0、错误 0、欠载 0、队列溢出 0。

### 随 v3.1.3 保留的功能

- 安全飞地的 `WiFi 传歌`：手机扫码连接 `Harmonia-HiFi` 热点，在浏览器上传歌曲到 SD 卡根目录并查看上传进度。
- 安全飞地的 `USB声卡`、`USB存储`、`录音机`；`录音机` 使用橙色圆角框双圆线稿图标。
- `黑胶唱机 / 标准作战 / 初号机觉醒` 三种待机表盘；黑胶唱机以秒点、分点与当前小时刻度显示时间。
- Harmonia 暖纸 / 夜墨双主题、实时频谱、曲库与歌词手势、统一开关、记录与播放管理。

## 升级与刷写说明

- **分区布局与 v3.1.3 相同**：factory 区仍为 `0x5F0000`（应用从 `0x10000` 开始），NVS、字体、coredump、cdrom 与 v3.1.3 一致。
- **已运行 v3.1.3 的设备**：将 `Harmonia_Player_3.1.4.bin` 写入 `0x10000` 即可保留现有设置。仍建议不确定分区布局时使用完整镜像。
- **从 v3.1.2 或更早版本升级**：必须整片写入 `Harmonia_Player_release_full.bin`（地址 `0x0`），或先写入 v3.1.4 发布的分区表到 `0x8000`，再写入应用文件到 `0x10000`。不要只把应用刷到旧 factory 分区。
- **完整镜像**会清空 NVS 设置并恢复默认配置；SD 卡中的歌曲和录音不受影响。
- 刷写结束后重启，确认「设置 → 关于」显示 `v3.1.4`。详细步骤和注意事项见《使用说明和注意事项》第 9 节。

## 发布文件

| 文件 | 大小 | SHA-256 |
| --- | ---: | --- |
| `Harmonia_Player_3.1.4.bin` | 4,767,552 B | `759378F0BEC03A395293AB72135A5C02EC97A63612BD8F8F34EDF12F8E975247` |
| `Harmonia_Player_3.1.4_partition-table.bin` | 3,072 B | `303718507BB83E401FD3D96A1A50C60013C20A43019EE7034B47306C097FCF60` |
| `Harmonia_Player_release_full.bin` | 16,777,216 B | `FBA4FBDA6DCA30321559E2157C3494A359DE8D1237C5A5C952D0B1186B52CA2B` |
| `Harmonia_Player_3.1.4.bin.sha256` | 93 B | 应用 SHA-256 校验文件 |
| `Harmonia_Player_3.1.4_partition-table.bin.sha256` | 109 B | 分区表 SHA-256 校验文件 |
| `Harmonia_Player_release_full.bin.sha256` | 100 B | 完整镜像 SHA-256 校验文件 |

## 构建与验证

- 使用 ESP-IDF 6.1 重新构建 release；应用 0x48BF40（4,767,552 B），factory 分区余量约 23%，无编译错误。
- `build/release/Harmonia_Player.bin` 与 `dist/Harmonia_Player_3.1.4.bin` 哈希一致；完整镜像通过九项 `[OK]` 打包校验，版本字符串为 `Harmonia Player v3.1.4`。
- 已通过 COM3 刷入并硬复位：启动日志显示 `Project name: Harmonia_Player`、`App version: Harmonia Player v3.1.4`、`App started`，无 panic、assert 或看门狗复位。
- 蓝牙修复的原始诊断日志、根因、修复函数与复测记录保存在 `ideas_and_exps/HARMONIA_UI_AUDIO.md` 的「蓝牙搜索后播放断续修复」章节。

## 获取与反馈

- 仓库：<https://github.com/craftnull01/Harmonia_Player>
- 如发现问题，请在 GitHub Issues 中附上设备型号、固件版本、复现步骤与日志。
