# 里世界 ext BSS 测试清单（2026-11-23）

> 📅 **历史文档（2026-11-24）**：这份清单是**双固件时代**的真机测试记录——当时里世界是
> 单独编出来烧到 `ota_0 @0xC00000` 的固件。现在表里世界已合并为**单固件双世界**，
> 下面提到"没烧进 ota_0 / 表世界不受影响 / `sdkconfig.role.inner`"等说法均已废弃，
> 现状见 `MERGED_FIRMWARE.md`（单固件实测：表世界 `sram=60,307`、里世界 `sram=178,575`）。
> ext BSS 的技术结论仍然有效（`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` 已并入
> `sdkconfig.defaults`，两个世界共用一份镜像）。

> **测试结果（2026-11-23，用户实测，未抓日志）**：清单 12 项**全部通过**，功能稳定、无崩溃。
> 两个意外收益：**WiFi 连接 3~5 s → <1 s**、**USB 传歌 ≈6 → ≈10 MB/s**（分析见
> `EXT_BSS_XIP_LINKER_CONFLICT.md` §4.1 A-6）。
> 下面保留原始清单与期望数值，供以后回归时复用。
>
> 给用户按表执行；**表世界已恢复正常版本**（无 quickconfig），里世界 ext BSS 版已烧到
> `ota_0 @0xC00000`（📅 历史做法，现已不需要）。改动背景见 `EXT_BSS_XIP_LINKER_CONFLICT.md`。
>
> 本次改动一句话：里世界把 WiFi 四个库（lwip / net80211 / pp / wpa_supplicant）的 **BSS
> 21,832 B 搬进 PSRAM**，内部 RAM 多出约 21.6 KB；同时修了 IDF 链接脚本在
> 「XIP + ext BSS + 非空 rodata_noload」下的报错（`components/esp_system` fork +
> `components/esp_psram` heap 起点硬化）。

---

## 0. 关键期望值（先记住这三个数）

| 指标 | 里世界基线（ext BSS 关） | 现在（ext BSS 开） |
|---|---:|---:|
| `MEM: sram=`（内部 RAM 空闲） | 200,791 | **222,391（+21,600）** |
| `MEM: heap=`（PSRAM 空闲） | ≈15,171,323 | ≈15,171,087 |
| PSRAM 池（`Adding pool of …`） | 14655K 左右 | **14634K**（少 21K = ext BSS） |
| 表世界参考（BT 开） | — | `sram=88,163`、`heap=12,149,7xx` |

判读：

- `sram` **≈222K** → ext BSS 生效；
- `sram` 仍 ≈200K → 里世界跑的还是旧固件（📅 双固件时代是"没烧进 `ota_0`"；现在只有一份
  固件，旧数值意味着跑的是旧镜像）；
- 出现 `Load/Store access fault`、`Guru Meditation`、`abort()` → WiFi 的 BSS 在 PSRAM 里被
  关 cache 的代码访问了（最可能是"对时期间写 NVS/SD"路径），**立即停测并把日志发我**。

---

## 1. 怎么进里世界

表世界正常界面 → 触发需要网络/USB 的功能（例如播放页/设置里的 **WiFi 对时** 或
**USB 传歌**）→ 弹「该功能需要前往「里世界」完成…」→ 确认 → 自动重启进里世界。
（📅 双固件时代是 bootloader 读 PCF85063 `RAM_byte(0x03)` 的分区位，0 次 flash 擦写；
现在改由 App 的 `fw_world_boot_request_consume()` 读一次并清零。）

进里世界后，串口应看到（📅 下面的 `inner_world_app: === 里世界固件启动…` 一行属双固件时代；
现在启动日志是 `inner_world_app: === 里世界分支启动：world=inner, running partition=factory ===`）：

```
inner_world_app: === 里世界固件启动：role=sync, running partition=ota_0 ===
esp_psram: Adding pool of 14634K of PSRAM memory to heap allocator
esp_psram: Skipping 61K PSRAM irom alignment gap (reserved, never touched)
esp_psram: Skipping 47K PSRAM drom alignment gap (reserved, never touched)
inner_world_app: 里世界就绪：WiFi对时 / USB传歌 / 回到表世界
MEM: heap=15171xxx  sram=222391  ... fps=62
```

> ⚠ `Skipping 61K/47K` 比表世界的 5K/2K 大是正常的：里世界 `.flash.text/.rodata` 比表世界短
> 很多，段尾到页边界的空洞更大；这些页本来就跳过、不加进 heap。

---

## 2. 测试项（按顺序做，每项记录结果）

| # | 操作 | 期望 | 异常现象 / 要贴给我的日志 |
|---|---|---|---|
| 1 | 从表世界进入里世界，静置 1~2 分钟看 `MEM:` | `sram=222391` 且多次采样 `+0`（±1KB 内抖动可接受）；`fps=62` | `sram` 持续下降 / 出现 fault / 重启循环 |
| 2 | **WiFi 对时**：点功能行 → 选 AP → 输密码 → 等待 | 连接成功、SNTP 完成后回列表显示对时成功，时间正确 | 连接失败、卡在"连接中"、崩溃日志 |
| 3 | WiFi 对时**重试**：连续 3 次（可故意输错一次密码再改对） | 失败能正常提示并可重试；成功后时间正确 | 重试卡死、看门狗 |
| 4 | **对时后立刻写 NVS**：回列表 → 改亮度/音量（拖动）→ 立刻再点一次对时 | 不崩；配置保存正常（重启后保持） | `Load/Store access fault`（cache 关闭窗口访问了 PSRAM 里的 WiFi BSS） |
| 5 | **USB 传歌**：点功能行 → 电脑识别为可移动磁盘 → 拷 ≥1GB 文件 → 安全弹出 → 重插 | 识别正常、拷贝速度正常（约 8MB/s）、重插可再用 | 识别不了、拷贝中断、电脑端 I/O 错误 |
| 6 | USB 传歌中按**上键长按**（应为关机）或等超时 | 按既有策略行为（真断电） | 卡死、黑屏不重启 |
| 7 | 里世界**息屏/亮屏** ×5：等 30s 自动息屏 → 双键亮屏 | 息屏后 `freq=80MHz`、`fps=0`；亮屏恢复 320MHz/62fps | 亮屏全黑、花屏、UI 不响应 |
| 8 | 里世界**上键长按关机** → 再开机 | PMU 真断电；开机回表世界（或按电源键策略） | 关不掉 / 关机后不停电 |
| 9 | **回到表世界**（界面底部按钮） | 清 RTC 请求位、重启进表世界；`boot: rtc03=0x00 -> factory (player)`（📅 现在的日志是 `boot request: none -> player world`） | 进了里世界循环 / 黑屏 |
| 10 | 回到表世界后**播放 + 蓝牙**：连耳机放一首、切歌、调音量 | 与测试 ext BSS 前一致 | 蓝牙断流、判坏曲 |
| 11 | 表里世界**来回切换 ×10** | 每次都能正确进入、无积累异常；`sram`/`heap` 无持续下降 | 切换失败、flash 擦写计数异常 |
| 12 | （可选）里世界静置 10 分钟（息屏且未充电） | 按 `CONFIG_PAUSE_AUTO_SHUTDOWN_MIN` 自动关机（默认 10 分钟） | 不关机 / 提前关机 |

**注意**：`idfc monitor` 会占用串口并影响帧率（115200 下一条日志 ~10ms），测帧率/速度时
可以先关掉监视器；只看崩溃时应保持监视器开着。

---

## 3. 建议同时观察的日志关键字

- `Adding pool of …K of PSRAM memory`：应为 **14634K**（若和以前一样 14655K 说明没生效）
- `MEM: sram=222391`：生效标志
- `MEM: stk:`：各任务栈余量（应和基线一致，LVGL≈8808、deep_worker≈11948）
- 危险关键字：`Load/Store access fault`、`Guru Meditation`、`abort()`、`assert failed`、
  `task_wdt`、`rst:0x` 反复出现

---

## 4. 测完怎么恢复

里世界固件在 `ota_0`，不影响表世界；表世界是刚构建的干净 debug 版。
（📅 现已废弃：单固件后里世界与表世界是同一份镜像，`ota_0` 保持 0xFF、不再写入。）
若要回到「里世界也不带 ext BSS」的旧状态：`sdkconfig.role.inner` 里恢复
`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` 的关闭项即可（两处本地修改可以留着，
它们对表世界是 no-op）。
（📅 `sdkconfig.role.inner` 已删除；现在要关 ext BSS 只能直接改 `sdkconfig.defaults`，
但**不建议**——`EXT_BSS_XIP_LINKER_CONFLICT.md` 的两处本地修改是它的前置条件。）
