# Harmonia Player v3.1.5 发布说明

发布日期：2026-12-29  
适用硬件：FakePodNano Pro（ESP32-S31）

## 版本亮点

Harmonia Player v3.1.5 是蓝牙开关生命周期与音频稳定性的修复版，保留 v3.1.4 的蓝牙搜索修复、Harmonia 界面、曲库与歌词、安全飞地录音机、WiFi 传歌及三种待机表盘。

### 蓝牙关闭/重开修复

- 关闭蓝牙时，AVRCP 和 A2DP Source 的反初始化由协议栈异步完成。旧版本固定等待 300 ms 就关闭 Bluedroid；当耳机正在连接或播放时，A2DP 来不及清理，重开后会报 `ESP_ERR_INVALID_STATE`，导致开关失效、无法再次连接。
- 现在关闭流程会等待 A2DP Source 真正进入未初始化状态，再关闭 Bluedroid。启动时会检查 AVRCP/A2DP 回调注册和 profile 初始化结果；失败则完整清理并回滚开关，不再出现界面显示已开启但协议栈不可用的状态。

### 蓝牙开启后的卡顿修复

- LVGL 双绘制缓冲由屏幕高度的 1/10 降至 1/16（两块合计约 51 KB），并保留 /20、/24 分配回退。这样经典蓝牙搜索、配对和回连时有足够的内部 DMA 内存给蓝牙控制器、SD 卡和音频，避免 `sdmmc_cmd: allocate_dma_buf: not enough mem` 引起的读卡抖动和播放卡顿。
- 代价是界面刷新率降低；当前优先级仍是音频解码与播放连续。

### 真机回归

- 连接已配对耳机 MEIZU EP51 后播放 SBC 44.1 kHz：连续发送 5 秒共 202 包，丢包 0、错误 0、欠载 0，发送环形缓冲占用 99%。
- 在播放过程中关闭蓝牙成功；随后连续 3 轮关闭/重新开启，SBC、AAC 的 Source SEP 每次均注册成功，最后均能正常关闭协议栈。

### 随 v3.1.4 保留的修复与功能

- 配对、链路建立和开始串流前取消并等待经典蓝牙搜索停止，避免 inquiry 与 A2DP 争抢时隙。
- 安全飞地的 `USB声卡`、`USB存储`、`录音机`、`WiFi 传歌`；录音机使用橙色圆角框双圆线稿图标。
- `黑胶唱机 / 标准作战 / 初号机觉醒` 三种待机表盘；Harmonia 暖纸 / 夜墨双主题、实时频谱、曲库与歌词手势、统一开关、记录与播放管理。

## 升级与刷写说明

- **分区布局与 v3.1.3 / v3.1.4 相同**：factory 区仍为 `0x5F0000`（应用从 `0x10000` 开始），NVS、字体、coredump、cdrom 不变。
- **已运行 v3.1.3 或 v3.1.4 的设备**：将 `Harmonia_Player_3.1.5.bin` 写入 `0x10000` 即可保留现有设置。仍建议不确定分区布局时使用完整镜像。
- **从 v3.1.2 或更早版本升级**：必须整片写入 `Harmonia_Player_release_full.bin`（地址 `0x0`），或先写入 v3.1.5 发布的分区表到 `0x8000`，再写入应用文件到 `0x10000`。不要只把应用刷到旧 factory 分区。
- **完整镜像**会清空 NVS 设置并恢复默认配置；SD 卡中的歌曲和录音不受影响。
- 刷写结束后重启，确认「设置 → 关于」显示 `v3.1.5`。详细步骤和注意事项见《使用说明和注意事项》第 9 节。

## 发布文件

| 文件 | 大小 | SHA-256 |
| --- | ---: | --- |
| `Harmonia_Player_3.1.5.bin` | 4,764,528 B | `CE2DE0C37806C1A3660DCC76EF812DB3FBD925A6301F27B499D8FEF2D7909CCD` |
| `Harmonia_Player_3.1.5_partition-table.bin` | 3,072 B | `303718507BB83E401FD3D96A1A50C60013C20A43019EE7034B47306C097FCF60` |
| `Harmonia_Player_release_full.bin` | 16,777,216 B | `A29BD048E3AF6258085D84D7F84714C9A0242D12DCDA903955E2FBB0DFE9C31D` |
| `Harmonia_Player_3.1.5.bin.sha256` | 91 B | 应用 SHA-256 校验文件 |
| `Harmonia_Player_3.1.5_partition-table.bin.sha256` | 107 B | 分区表 SHA-256 校验文件 |
| `Harmonia_Player_release_full.bin.sha256` | 100 B | 完整镜像 SHA-256 校验文件 |

## 构建与验证

- 使用 ESP-IDF 6.1 重新构建 release；应用 0x48B370（4,764,528 B），factory 分区余量约 23%，无编译错误。诊断探针已移除，最终应用二进制不含 `BTMEM` 诊断字符串。
- `build/release/Harmonia_Player.bin` 与 `dist/Harmonia_Player_3.1.5.bin` 哈希一致；完整镜像通过九项 `[OK]` 打包校验，版本字符串为 `Harmonia Player v3.1.5`。
- 已通过 COM3 刷入并硬复位：启动日志显示 `Project name: Harmonia_Player`、`App version: Harmonia Player v3.1.5`、`App started`，无 panic、assert 或看门狗复位。
- 蓝牙复测的日志索引与修复细节见 `ideas_and_exps/HARMONIA_UI_AUDIO.md` 的「v3.1.5 蓝牙开关生命周期与卡顿修复」章节。

## 获取与反馈

- 仓库：<https://github.com/craftnull01/Harmonia_Player>
- 如发现问题，请在 GitHub Issues 中附上设备型号、固件版本、复现步骤与日志。
