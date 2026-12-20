# 单固件双世界：升级与真机测试清单（2026-11-24）

> 对应变更：表世界 + 里世界合并成**一份固件**，开机按 PCF85063A `RAM_byte(0x03)`
> 的 bit1:0 分派运行分支；自定义 bootloader 与 `ota_0` 退出启动路径。
> 设计与实测见 `MERGED_FIRMWARE.md` §7.2~§7.5。
>
> 本文是给真机复核用的清单：**先按 §1 烧录，再看 §2 的期望数值，然后逐项打勾**。

---

## 1. 烧录（老设备升级必须走这一步）

```powershell
idfc build                      # debug（性能监视 + 日志全开）
idfc flash                      # ⚠ 必须用 idfc flash：它会同时写 bootloader + app
```

- **不能只烧 app**：这一版把自定义 bootloader 换成了 IDF 标准 bootloader。
  只烧 app 会留在"旧 bootloader 仍按 RTC 字节选 `ota_0`"的行为上，设备会启动到
  旧的里世界固件（或空白槽）。
- **不需要**再往 `0xC00000` 手工烧任何东西（`ota_0` 已不使用）。
- 分区表内容与上一版**完全一致**（`idfc flash` 会跳过它），**字体/nvs/cdrom 不用重刷**。
- 烧完的首次启动日志里应该出现（bootloader 日志级别为 NONE，看不到 `[boot]` 行是正常的）：

```
I (7xx) touch: Initialize I2C bus (i2c_master)          ← 世界分派提前建总线
I (7xx) rtc: PCF85063A ready: ...
I (7xx) fw_switch: boot request: none (rtc03=0x00) -> player world
I (8xx) app_main: running partition: factory (world=player)
...
I (~2.4s) app_main: App started
```

---

## 2. 期望数值（debug，串口每 2s 一行 `MEM:`）

| 状态 | `sram`（内部 8bit 堆） | `dma`（空闲/最大连续块） | fps |
|---|---|---|---|
| 表世界（蓝牙开、放歌） | **≈60,000** | **≈28,300 / ≈16,900** | 62~63 |
| 表世界（蓝牙关） | ≈+21,000（≈81,000） | 同向增加 | 62~63 |
| 里世界（功能列表） | **≈178,600** | **≈146,600 / ≈96,000** | 62 |

- `dma` 的**最大连续块必须 ≥4,096 B**（硬底线，不足会先在 `sdmmc` 分配 DMA 缓冲时炸）。
- 蓝牙连接播放时 `sram` 掉到 60 KB 属正常（合并固件要付 WiFi + TinyUSB 的静态量，
  其中约 47 KB 的 BSS 已被 ext BSS 搬进 PSRAM）。
- 启动早期（`MEMTRACE`）会看到 `dma` 只剩 ~8 KB：那是 LVGL 双缓冲 + 主任务栈都在的时刻，
  开机完成后会回到 28 KB 量级。

---

## 3. 测试项

### A. 表世界（合并后必须与合并前完全一致）

- [ ] 1. 开机封面 → 主界面，约 0.7 s 点亮、`App started` ≈2.4 s。
- [ ] 2. 放歌（MP3/FLAC/OGG/WAV/m4a 各一首）、切歌、拖进度、暂停/继续无爆音。
- [ ] 3. 列表滚动/切页/下拉控制中心，fps 稳定 60+，无卡顿与残影。
- [ ] 4. 蓝牙：开栈 → 连耳机 → 播放 30 分钟（**重点**：ext BSS 把 Bluedroid 的
      BSS 搬进了 PSRAM，长测确认无断音/卡顿）；AVRCP 音量、通断重连。
- [ ] 5. 设置菜单各页（含设置→关于的版本号）、EQ、配置槽位切换。
- [ ] 6. 息屏/亮屏（自动 30s + 双键）、上键长按关机。

### B. 切世界（本次变更的核心）

- [ ] 7. 播放设置页 → 九宫格 **「更多功能」** → 弹说明窗（列出 WiFi对时 / USB传歌）+「重启」
      → 应看到 `fw_switch: RTC inner-world request written (rtc03=0x01)` 并重启进里世界
      （屏幕变里世界状态栏 + 九宫格，日志 `=== 里世界分支启动：world=inner`）。
      （📅 2026-11 UI 调整：入口从「时间与日期 → WiFi对时」移到这里；设置根页的
      USB传歌行、时间与日期页的 WiFi对时行已删除。）
- [ ] 8. 设置菜单里已**没有** USB传歌行、时间与日期里已**没有** WiFi对时行。

### C. 里世界

- [ ] 9. **WiFi对时**：点里世界 1 号格 → 连 AP → SNTP → 写 RTC → 回九宫格 + Toast 报结果
      （成功/失败/重试各 2 次）；对时期间回到表世界再进里世界，时间仍在走。
- [ ] 10. **USB传歌**：电脑上出现可移动磁盘 → 拷 1 GB 以上文件 → 速度应仍在 ~10 MB/s
      （16 KB FIFO 未改）；安全弹出后点「回到表世界」。
- [ ] 11. 里世界里：静置 30 s 自动息屏、按键亮屏、上键长按关机（未插电 → 真断电；
      插电 → 重启进充电界面）。
- [ ] 12. **回退安全网**：在里世界里直接断电重启（或长按上键关机后重新开机），
      **必须回到表世界**（日志 `boot request: none (rtc03=0x00) -> player world`）。
      这是"请求位一次性"的核心保证。

### D. 表世界的其它老路径（回归）

- [ ] 13. 插着充电器关机 → 进充电界面 → 拔电自动断电；按住上键 0.6 s 回系统。
- [ ] 14. 低电保护：<2% 未充电开机 5 s 后关机（不好造就不必强测）。

---

## 4. 危险日志关键字（出现即贴出来）

| 关键字 | 含义 |
|---|---|
| `cannot move location counter backwards` | ext BSS + XIP 链接冲突（只应出现在构建期，不该出现在运行期日志） |
| `A stack overflow in task main` | 主任务栈不够（当前 16 KB） |
| `sdmmc_cmd: allocate_dma_buf` / `not enough mem` | DMA 池不足 → 首要手段：`CONFIG_TINYUSB_MSC_BUFSIZE` 16K→8K |
| `LoadProhibited` / `StoreProhibited` / `Cache error` / `Guru Meditation` | 崩溃，附 `fw_switch` 与 `world=` 上下文 |
| `ext_ram` / `Skipping .* gap` 相关异常 | PSRAM 布局问题（正常情况下只有 `Skipping 9K irom / 22K drom gap` 两行） |

---

## 5. 出问题怎么回退

1. **运行期崩溃/卡在里世界**：断电重启即回表世界（请求位已消费）。若仍异常，
   `idfc flash` 重烧一次（含 bootloader）。
2. **要退回双固件方案**：`git revert` 二合一那次提交（`feat(build): 表里世界二合一…`）
   后 `idfc flash` —— 会重新写入自定义 bootloader，`ota_0` 里的旧里世界固件仍然有效。
3. **只是想换个世界启动**：表世界 → 里世界走设置里的功能入口；里世界 → 表世界点
   「回到表世界」（两处都是 0 次 flash 擦写）。
