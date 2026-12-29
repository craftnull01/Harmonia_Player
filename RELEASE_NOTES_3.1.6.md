# Harmonia Player v3.1.6 发布说明

发布日期：2026-12-29  
适用硬件：FakePodNano Pro（ESP32-S31）

## 修复内容

- **连接蓝牙耳机后无声音**：修正 LDAC 非标准 CIE 厂商码字节序。正确值为 `2d 01 00 00 aa 00`（Sony 厂商号 `0x012D` + 编解码 ID `0x00AA` 小端存放），此前误写为 `2d 01 00 00 00 aa`，导致 LDAC SEP 被协议栈以 `UNSUPPORTED` 拒绝，三 SEP 注册在 seid 0 留下空洞并破坏了后续 A2DP 协商/起流。修正后 LDAC / SBC / AAC 三个 SEP 按 seid 0/1/2 连续注册，自动模式恢复线序协商。
- **反复开关蓝牙后，再打开会自动关闭**：
  - 修正 `CMD_START` 在协议栈启动完成后无条件写回 `s_enabled=true` 的竞态：用户在启动过程中把开关拨回关闭时，此前的实现会覆盖关闭意图，造成蓝牙开关状态与协议栈状态、NVS 记忆不一致。现在启动成功不再改写用户开关意图，排队的 `CMD_STOP` 会正常收尾关闭。
  - 增加 A2DP SEP 注册结果日志（`SEP register seid=x: ok/failed`），后续如遇编解码端点被拒可直接从日志定位。

## 界面调整

- 取消控制中心长按蓝牙图标弹出「蓝牙快捷面板」的操作（单击开/关蓝牙保留）。
- 「蓝牙编码」「当前编码」「LDAC 音质」移入 设置 → 蓝牙：
  - 「蓝牙编码」位于蓝牙开关下方，点击循环 自动 → LDAC → AAC → SBC，仅蓝牙开启时显示；
  - 连接设备后，页面底部以说明文字（与音频输出页说明同款样式）显示「当前编码」与「LDAC 音质」（编码偏好限定 AAC/SBC 时显示"未启用"）。

## 构建产物

| 文件 | 大小 | SHA-256 |
| --- | ---: | --- |
| `Harmonia_Player_3.1.6.bin` | 5,116,384 B | `9ac5e05a8d7497ed15915c8fbb7020e013efd5261bd54ffb6e4c797c3b5f4e0a` |
| `Harmonia_Player_3.1.6_partition-table.bin` | 3,072 B | `303718507bb83e401fd3d96a1a50c60013c20a43019ee7034b47306c097fcf60` |
| `Harmonia_Player_release_full.bin` | 16,777,216 B | `b98a2138facff7508135c340725544d027fe0824e9d1141598cc2c9a758eab95` |

## 验证说明

- 使用 ESP-IDF 6.1 release 构建通过；`tools/make_full_firmware.py` 九项校验全部通过。
- LDAC CIE 字节已与协议栈侧 `repo_ldac_transport.h` 常量完全一致。

## 烧录

整片烧录（会清空 NVS 配置；播放列表在 SD 卡上不受影响）：

```
python -m esptool --chip esp32s31 -p COMx write_flash 0x0 "Harmonia_Player_release_full.bin"
```
