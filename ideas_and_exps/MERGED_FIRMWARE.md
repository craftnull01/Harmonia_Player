# 表里世界二合一（单固件双世界）：可行性调查与变更计划

> **状态：已实施完成（2026-11-24）** —— 只有一个 app 镜像，开机按 PCF85063A
> `RAM_byte(0x03)` 的 bit1:0 分派到表世界 / 里世界分支；自定义 bootloader 与
> `ota_0` 均已退出启动路径。实测数据见 §7.2 ~ §7.4，回退方案见 §10。
> 本文保留调研/决策过程（§1~§5 的预算是设计依据，§6 起是实施记录）。
>
> 阶段 0（ext BSS，2026-11-23）：表、里世界都已开
> `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`（里世界靠 fork `esp_system` 修链接脚本 +
> `esp_psram` heap 起点硬化才可行，见 `EXT_BSS_XIP_LINKER_CONFLICT.md`）。
>
> **目标（已达成）**：把表世界（播放器）与里世界（WiFi 对时 / USB 传歌）编进**同一份固件**，
> 启动时按 PCF85063A `RAM_byte(0x03)` 的 `bit1:0` 选择运行分支；删除 `ota_0` 与
> `bootloader_components/`（自定义 bootloader），回到标准 IDF bootloader。
>
> **关键前提**：**WiFi 只在里世界运行，USB 只在里世界运行，播放/蓝牙只在表世界运行**，
> 三者互斥。因此运行时峰值不叠加，成本主要是「静态代码/数据 union」。

---

## 0. 一句话结论

- 方案**可行**，且比双 app 更简洁；真正紧的是**表世界**（开蓝牙后内部 RAM ≈50 KB、
  DMA ≈50.5 KB），不是里世界。
- 合并后**启动即占用**的内部 RAM 增量约 **+55 KB**（WiFi 29.2K + TinyUSB 17.6K +
  主任务栈 16K 比 8K 多 8K + 杂项 0.5K）；不做任何腾挪表世界会变成负值。
- 最划算的解法是 **`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`**：把 WiFi 的
  21,975 B 与 Bluedroid 的 25,142 B **BSS** 搬 PSRAM（合计 47.1 KB），不牺牲帧率。
- 推荐组合：**ext BSS + MSC FIFO 8K + 主栈 16K + 绘制缓冲留内部** → 表世界 ≈50 KB、
  40 fps；若实测不够，再降 MSC 到 4K、降 `SPIRAM_MALLOC_ALWAYSINTERNAL`，最后才把
  绘制缓冲搬 PSRAM（≈92 KB、34 fps，作为兜底）。
- 单固件 app 约 **3.2 MB**，4 MB `factory` 放得下（余量约 0.8 MB）。
- 主要工作量在**代码角色分支重构**与**分区/bootloader 迁移**，不在内存本身。

**实测结果（2026-11-24，debug）**：app 3,399,136 B（余 19%）；ext BSS 46,776 B；
表世界稳态 `sram=60,307` / `dma=28,315(最大块 16,896)` / fps 62~63；
里世界稳态 `sram=178,575` / `dma=146,583`。详见 §7.2。

---

## 1. 调查口径

- 内存数据来自当前两份构建的 `.map`：`build/player.debug`（BT，无 WiFi/TinyUSB）、
  `build/inner.debug`（WiFi + TinyUSB，无 BT），以及对应 release 构建；map 生成于
  2026-11-20，之后只有版本号提交，内存布局未变。
- 按输出段（`.iram0.text` / `.dram0.data` / `.dram0.bss` / `.flash.text` / `.flash.rodata`）
  逐输入段聚合到组件/库；合并固件的 flash 体积用「两个构建按组件取大者」估算。
- 表世界基线取用户实测：**开蓝牙后内部 RAM ≈50 KB**；`BOOT_FLOW_SUMMARY.md` 记录的
  终态为内部 58.3 KB / DMA 50.5 KB，本文按更保守的 50 KB / 50.5 KB 计算。
- 所有预算数字都是**估算（±2 KB）**；debug 与 release 的静态量略有差异，但相对关系一致。

---

## 2. 内存现状拆解

### 2.1 IRAM（真正会被编译进内部 SRAM 的代码）

**inner.debug（WiFi，无 BT）：`.iram0.text` = 83,684 B**

| 项目 | 字节 | 说明 |
|---|---:|---|
| esp_hw_support | 19,126 | rtc_clk / rtc_time / pmu / mspi timing |
| spi_flash | 10,212 | cache 关闭期间的 flash 操作，必须在 IRAM |
| freertos | 6,496 | 调度器 / 队列 / port |
| esp_driver_spi | 5,820 | QSPI 主机 |
| hal | 5,444 | mmu_hal / cache_hal |
| esp_psram | 5,104 | PSRAM 初始化 / MMU |
| esp_hal_mspi | 4,780 | |
| esp_system | 3,792 | |
| **esp_phy** | **3,050** | WiFi/BT 共用 PHY，预编译库固定 |
| esp_timer / dma / heap / libc / mm 等 | ~19,000 | |
| **esp_wifi + libpp + net80211** | **514** | ISR 胶水 |
| **esp_coex** | **80** | |

WiFi 相关 IRAM 合计 **3,644 B（约 3.6 KB）**，其余 **80 KB 是系统/驱动/ISR 必需代码**。

**player.debug（BT，无 WiFi）：`.iram0.text` = 111,554 B**

| 项目 | 字节 |
|---|---:|
| **bt（控制器 + osal）** | **24,418**（libbredr_app 15,800 + libbtdm_common 6,468 + libbt 2,150） |
| esp_hw_support / spi_flash / freertos / SPI / hal / psram / mspi | ~58,000 |
| esp_ringbuf（BT 用） | 2,616 |
| esp_phy | 3,092 |
| 其它（esp_system / dma / mm / libc / timer / heap 等） | ~23,000 |

**合并后 IRAM ≈ 111,554 + 514 = 112,068 B（约 109.4 KiB）**。PHY、coex、ringbuf
这些蓝牙已经付过，WiFi 只多约 0.5 KB；BT 控制器的 24.4 KB 是预编译 ISR/时序代码，
搬不了。

> ⚠ 术语：`performance_monitor` 打印的 `MEM: iram=` 是 `MALLOC_CAP_INTERNAL|8BIT`
> 空闲堆，不是指令 RAM（`IRAM_AUDIT_LVGL9.md` §1 已说明）。本文说的「内部 RAM 50 KB」
> 就是这个口径。

### 2.2 WiFi 的静态 DRAM（真正吃掉几十 KB 的部分）

| 库 | bss | data | 小计 |
|---|---:|---:|---:|
| libnet80211.a | 13,923 | 1,665 | 15.6 KB |
| libpp.a | 2,691 | 3,071 | 5.6 KB |
| liblwip.a | 3,774 | 16 | 3.7 KB |
| libwpa_supplicant.a | 1,587 | 8 | 1.6 KB |
| libesp_wifi.a | 47 | 512 | 0.5 KB |
| libesp_netif.a | 205 | 4 | 0.2 KB |
| libphy.a | 44 | 1,107 | 1.1 KB（与 BT 共用） |
| **合计** | **22,271** | **6,380** | **28.7 KB** |

运行时另计：静态 RX 6×~1.6K + TX 4×~1.6K、动态 RX、wpa/mbedtls、WiFi/event/netif
任务栈，文档记录峰值约 **65 KB**（`INNER_WORLD.md` / `DUAL_APP_TIME_SYNC.md`）。

WiFi 代码在 `.flash.text` 约 **379,030 B（约 370 KiB）**，XIP 后常驻 PSRAM，不占内部 RAM。

### 2.3 TinyUSB 的静态占用

| 项目 | 字节 | 位置/说明 |
|---|---:|---|
| `_mscd_epbuf`（MSC FIFO） | **16,384** | `.dram1`，`CONFIG_TINYUSB_MSC_BUFSIZE=16384`，**内部 DMA 内存** |
| dcd_dwc2 bss | 528 | |
| usbd bss | 410 | |
| descriptors bss | 120 | |
| 其它 bss/data | ~200 | |
| **静态合计** | **≈17.6 KB** | |

- TinyUSB 代码约 29.7 KB 在 `.flash.text`（PSRAM），不占内部 RAM。
- 运行时（`tinyusb_task` 栈、驱动状态）只在里世界 USB 模式分配，表世界**不付**；
  表世界只付这 17.6 KB 静态。
- FIFO 用 `DRAM_ATTR`（`managed_components/espressif__esp_tinyusb/include/tusb_config.h`），
  **不适合搬 PSRAM**；可降到 8K/4K（S31 允许 64~32768），代价是 U 盘拷贝速度
  （16K 实测约 8 MB/s；4K 量级 4~5 MB/s，需实测）。

### 2.4 蓝牙静态（表世界已有，合并后里世界也要付）

| 项目 | 字节 | 说明 |
|---|---:|---|
| BT IRAM | 24,418 | 预编译控制器，搬不了 |
| BT bss | 25,439 | libbt 25,142 + 控制器 297；ext BSS 可搬 libbt 部分 |
| BT data | 186 | |

合并后里世界不初始化蓝牙控制器（21 KB 连续块不付），只付静态。

---

## 3. 运行态互斥模型

| 运行态 | 实际运行 | 不运行 |
|---|---|---|
| 表世界 | LVGL + 播放 + 蓝牙（+ SD/封面） | WiFi、TinyUSB |
| 里世界·WiFi | LVGL + WiFi/SNTP | 播放、蓝牙、USB |
| 里世界·USB | LVGL + TinyUSB MSC | 播放、蓝牙、WiFi |

因此：

- **运行时峰值不叠加**，只需取三者最大值；WiFi 不会和播放/蓝牙抢 DMA，USB 不会和
  音频/I2S 抢 DMA。
- 但**静态代码/数据永远都在**：表世界要付 WiFi 29.2K + TinyUSB 17.6K；里世界要付
  BT 50K + 播放器静态（音频/EQ/bt_store 等）。
- 所以真正的预算问题是：**表世界剩余 50 KB 能否覆盖 +55 KB 的静态增量**。

---

## 4. 预算矩阵

### 4.1 表世界（基线：内部 50 KB / DMA 50.5 KB）

静态增量（相对当前 player）：

| 项目 | 增量 |
|---|---:|
| WiFi IRAM + data + bss | 29.2 KB |
| TinyUSB 静态（FIFO 16K + 其它） | 17.6 KB |
| 主任务栈 8K→16K | 8.0 KB |
| mbedtls / esp_event 等 | 0.5 KB |
| **合计** | **≈55.0 KB** |

| 方案 | 表世界剩余（估） | DMA 余量（估） | 绘制缓冲 | 结论 |
|---|---:|---:|---|---|
| 全链接，什么都不搬 | **−5 KB** | ≈ −5 KB | 内部 | 不可行 |
| 只把 MSC FIFO 降到 4K | **≈7 KB** | ≈7 KB | 内部 | 不可行 |
| **ext BSS**（搬 47.1K） | **≈42 KB** | ≈42 KB | 内部 | 可行但偏紧 |
| **ext BSS + MSC 8K** | **≈50 KB** | ≈50 KB | 内部 | **推荐**，与今天持平、40 fps |
| **ext BSS + MSC 4K** | **≈54 KB** | ≈55 KB | 内部 | 更稳，USB 略慢 |
| MSC 4K + **绘制缓冲 PSRAM**（不开 ext BSS） | **≈92 KB** | ≈92 KB | PSRAM | 兜底，34 fps |
| ext BSS + MSC 4K + 绘制缓冲 PSRAM | **≈139 KB** | ≈139 KB | PSRAM | 最稳，34 fps |

- ext BSS = `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`，见 §5.1。
- 主任务栈 16K 是里世界首帧 `lv_refr_now()` 的要求；若实测 12K 安全，表世界再 +4K。
- 绘制缓冲 PSRAM 的代价见 `PSRAM_DRAW_BUF_EXPERIMENT.md`：0° 下 40→34 fps，且每次
  flush 在内部 DMA 分配 ~42 KB bounce（低内存时有失败/碎片风险）。

### 4.2 里世界（基线：当前 inner 开机 DMA 余量 237,947 B）

| 项目 | 当前 inner | 合并后（开 ext BSS） | 合并后（不搬） |
|---|---:|---:|---:|
| 静态合计 | 161 KB | ≈182 KB | ≈229 KB |
| 开机 DMA 余量 | 237.9 KB | ≈217 KB | ≈170 KB |
| WiFi 运行时峰值 | — | ~65 KB | ~65 KB |
| 剩余 | ~173 KB | **≈152 KB** | **≈105 KB** |

- 里世界不初始化蓝牙/音频，USB 运行时也只有十几 KB，**不是约束**。
- 因此 WiFi 运行时缓冲**建议留在内部**（不打开
  `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP`），对时更快更稳；只有里世界将来也紧张时再考虑。

### 4.3 DMA 池

- TinyUSB FIFO 16K、WiFi 静态、主任务栈都会从内部 SRAM 扣，**DMA 余量与总内部 RAM
  大致同向变化**；但表世界的 SD 读、LVGL 刷屏、I2S 都依赖 DMA 池，验收必须单独看
  `heap_caps_get_free_size/largest_free_block(MALLOC_CAP_DMA)`，不能只看 `iram=`。
- 当前 DMA 基线约 50.5 KB（`BOOT_FLOW_SUMMARY.md`）；上表已按同向扣减估算。

### 4.4 Flash / PSRAM

- 合并 app 的 `.text+.rodata`：release **3,129,567 B（2.98 MiB）**、debug **3,182,973 B
  （3.04 MiB）**（按组件取大者估算）；加 data/对齐后 app 约 **3.2 MB**。
- 4 MB `factory` 还剩约 **0.8 MB**；debug/release 都放得下，但后续增长空间有限。
- PSRAM：player XIP 2.39 MB + WiFi 0.37 MB ≈ 2.76 MB；ext BSS 47 KB；绘制缓冲 85 KB；
  16 MB 总量充裕。

---

## 5. 可搬 PSRAM 清单与机制

### 5.1 ext BSS（首选杠杆）

`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`（depends on SPIRAM，selects
`ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY`）：

- IDF 文档明确：自动把 **lwip / net80211 / libpp / wpa_supplicant / bluedroid** 的
  BSS 放到 PSRAM。
- 本项目的可搬量：WiFi **21,975 B**（net80211 13,923 + lwip 3,774 + pp 2,691 +
  wpa 1,587）+ Bluedroid **25,142 B** = **47,117 B**。
- 机制：
  - XIP from PSRAM 下 linker 把 `ext_ram_seg` 别名到 `drom_seg`，`.ext_ram.bss`
    放在 `ALIGN(page, _rodata_reserved_end)`，即 PSRAM 堆起点那一页；
  - `esp_psram_bss_init()`（`cpu_start.c`）在 app_main 前 `memset` 清零；
  - `esp_psram.c` 把 heap 起点后移 `ext_section_size`。
- 代价：PSRAM 堆少 47 KB；启动多一次 ~47 KB memset（<1 ms）。
- ⚠ 最终可搬量以构建后 `.ext_ram.bss` 的实际大小为准：IDF 文档列了
  lwip/net80211/libpp/wpa_supplicant/bluedroid，但不同 IDF 版本/组件组合可能有个别
  库未迁；若 wpa 的 1.6 KB 没搬，预算按实际差值修正（表世界 ≈40 KB，仍可行）。
- 风险/验证：
  - 与本地 `esp_psram` fork 的 XIP gap 跳过逻辑相邻，必须看启动日志
    `Skipping … gap`、PSRAM 堆大小、`heap_caps_get_info()`；
  - BSS 在 PSRAM 后，**cache 关闭窗口内不能被访问**；本项目的 `spi_flash` 竞态补丁 +
    WiFi/BT 同时活动是新场景，要专门测「WiFi 对时中写 NVS/SD」；
  - 搬 Bluedroid BSS 后 BT 音频稳定性要长测（A2DP 1 小时、切歌、断连）。

### 5.2 TinyUSB MSC FIFO（第二杠杆）

- 16,384 B → 8,192 / 4,096 B：省 8K / 12K 内部 DMA，代价是 U 盘速度。
- 不适合 PSRAM（`DRAM_ATTR` + USB DWC DMA 约束）；降尺寸是唯一便宜手段。
- 只在里世界 USB 模式使用，表世界只付静态；所以这是纯「表世界换速度」。

### 5.3 不建议动的部分

| 内容 | 原因 |
|---|---|
| WiFi IRAM 3.6 KB | 3.0 KB 是 PHY（预编译、与 BT 共享），其余 ISR 胶水；`ESP_PHY_IRAM_OPT` 的 help 明确只影响 C2 |
| BT 控制器 IRAM 24.4 KB | 预编译 ISR/时序代码 |
| 系统 IRAM 80 KB | flash/PSRAM/cache/ISR 必需 |
| WiFi `.data` 6.4 KB | 有初值，IDF 没有自动搬 `.data` 的机制 |
| netif/adapter/phy 的 bss 0.3 KB | 不在自动列表，量太小 |
| 蓝牙控制器 bss 0.3 KB | 同上 |

### 5.4 可选的其他杠杆

- `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 16384 → 8192/4096：现在是「≤16 KB 的普通
  malloc 强制落内部」，降低后「≤4 KB 落内部、更大的可以落 PSRAM」，可换回可观内部
  RAM；需测 UI 帧率与 SD 读（`IRAM_DMA_AUDIT.md` P1）。
- `CONFIG_LWIP_IPV6=n`：对时只用 IPv4，可省 nd6 等约 2 KB 静态 + 一些代码。
- `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`：WPA 握手期 mbedtls 堆落 PSRAM（里世界有
  余量，非必需）。
- 不建议为了这 6.4 KB WiFi data 去改 IDF/WiFi 库；风险大于收益。

---

## 6. 启动 / 分区 / Bootloader 变更

1. **标准 IDF bootloader** 直接启动 `factory`，删除 `bootloader_components/`
   （自定义 bootloader 只做 RTC 读分区，见其 README；16.7 KB flash）。
   ✅ 已执行：新 bootloader 15,376 B；没有 otadata 时 IDF 的
   `bootloader_utility_get_selected_boot_partition()` 直接返回 `FACTORY_INDEX`。
2. `partitions.csv` 删除 `ota_0`；`factory` 保持 **4 MB**（`0x10000..0x410000`），
   `cdrom`/`font`/`nvs` 偏移不变。
   ⚠ 实际**保留了 `ota_0`**（不写、不用）：`factory` 4 MB 够用（实测余 19%），
   删分区会牵动 `cdrom`/全量重刷流程，收益只是"表格好看"。它现在是纯未分配空间。
3. RTC `RAM_byte(0x03)` 的 `bit1:0` 降级为**一次性「本次进里世界」标志**：
   - App 启动读取 → 缓存 `s_world` → **立刻清 bit1:0** → 走对应分支；
   - 这样保留现在的安全兜底：里世界崩溃/看门狗重启后位已清，自动回表世界
     （双固件时代是 bootloader 读成功后清分区位，现在由 App 自己清）；
   - 「回到表世界」= `esp_restart()`；「去里世界」= 写 bit + `esp_restart()`，
     仍然 0 次 flash 擦写。
4. `bit2`（本次启动进充电界面）逻辑不变，由表世界分支消费；`bit7:3` 保留。
5. `fw_switch.c` 不再依赖 `esp_ota_get_running_partition()` / otadata（现在只用它
   打印分区名），改成「读-缓存-清」的 world flag；`RTC_BOOT_PARTITION.md` 相应
   重写/标注历史。
6. 首次迁移需要重刷 **partition table + 标准 bootloader + app**；`nvs`/`font`/`cdrom`
   偏移不变，配置、字体、工具镜像不受影响。
   ⚠ 实测：`idfc flash` 自动写了 bootloader（0x2000）与 app（0x10000），分区表
   内容没变于是跳过 —— 也就是**老设备升级必须走一次 `idfc flash`**，只烧 app 不烧
   bootloader 会卡在"bootloader 仍按 RTC 选 ota_0"的旧行为上。
7. 可选的后续项：把 `cdrom` 挪到 `0xC00000`（原 `ota_0` 区域），`factory` 扩到
   `0x10000..0x600000`（5.94 MB），字体仍原地。当前 4 MB 够用，暂不做；`ota_0`
   的 4 MB 就是留给这一天的。

---

## 7. 代码变更计划

### 7.1 阶段 0：只验证 ext BSS（不改业务代码）——已执行（2026-11-23）

在 `role=inner` 上只加 `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`，
build/flash，检查：

- 启动日志 `Skipping … gap`、PSRAM 堆、ext BSS 大小；
- WiFi 对时、USB 传歌；
- `heap_caps_get_info()` 无重叠/越界。

这是风险最高的一步，先用最小改动验证。注意 inner 不链接 BT，所以这一步只能验证
WiFi 侧 ext BSS + XIP/gap；**Bluedroid BSS 的搬移要等阶段 1 合并后才有**，BT 音频
长测也放在阶段 1/3。

#### 7.1.1 实施结果（2026-11-23）

配置：`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` 落在 `sdkconfig.defaults`
（共享），里世界在 `sdkconfig.role.inner` 里 `# ... is not set` 显式关掉。

**表世界（player.debug）链接成功**，map 实测：

| 项目 | 改前 | 改后 | 差值 |
|---|---:|---:|---:|
| `.dram0.bss`（内部 RAM） | 49,376 B | 24,608 B | **−24,768 B（−24.2 KB）** |
| 新 `.ext_ram.bss`（PSRAM） | — | 24,948 B @ `0x50280000` | 内容全是 `libbt.a`（Bluedroid host） |
| `.ext_ram.dummy`（跳过 rodata 尾到页边界的 gap） | — | 2,304 B（`0x5027F700..0x50280000`） | 与本项目 `esp_psram` fork 跳过的 drom gap 是同一段 |
| app 二进制 | 0x29ea60 | 0x29ea60 同级 | 不变 |

- 内部 RAM 净增 ≈ **24.8 KB**（BSS 减 24,768，PSRAM 多 24,948，差额是 4B 对齐填充）。
- **PSRAM heap 起点后移 24,948 B**（`0x50280000` → `0x50286174`，由
  `esp_psram.c` 的 `ext_section_size` 逻辑处理，非页对齐但 4B 对齐，multi_heap 接受）。
- 只搬了 **Bluedroid host（libbt.a）**：`libbredr_app.a`/`libbtdm_common.a`（控制器）
  的 BSS 在 IDF 的 linker fragment 里**固定**留在 `dram0_bss`，搬不了（约 0.3 KB）。
- 表世界不链接 WiFi，`.flash.rodata_noload` 为空 → `.ext_ram.dummy` 正好落在
  `_rodata_reserved_end`，**没有冲突**。

**里世界（inner）链接失败**，本阶段无法启用：

```
ld.exe: sections.ld:1062 cannot move location counter backwards
        (from 501b81c0 to 501b4300)
```

根因（已用无 ext BSS 的 inner map 交叉验证；**完整推导、实测与改法见
`EXT_BSS_XIP_LINKER_CONFLICT.md`**）：

1. `_rodata_reserved_end` 定义在 `.flash.rodata_noload` **开头**（`ld.flash.sections`），
   noload 的内容排在其后；
2. 里世界链接 WiFi，`esp_wifi/linker.lf` 把 `wifi_log_debug` / `wifi_log_verbose`
   这些**高于 `LOG_MAXIMUM_LEVEL`（运行期不会输出）的日志段**映射到 `rodata_noload`（NOLOAD，实测
   **16,064 B**，全是 WiFi 日志字符串）；
3. `.ext_ram.dummy` 的第一条赋值要求 `. = _rodata_reserved_end`（`0x501b4300`），而此时
   location counter 已在 noload 末尾（`0x501b81c0`，差值 `0x3EC0` = 16,064 正好是 noload
   大小）→ ld 报"不能倒退"。**只要 noload 非空就必失败**，与它多大无关（不是余量问题）。

即 IDF 6.1 的 **XIP from PSRAM + ext BSS + 非空 rodata_noload**（S31 是 preview
target，这条组合大概率上游没测过）在链接脚本层面就不成立。表世界因为不链接 WiFi
而躲过；**但二合一后的单固件同时含 WiFi，一定会踩到，必须在阶段 1 前解决**。

可选解法（A、B 都已在临时构建里验证到"链接通过 + 布局正确"，细节见
`EXT_BSS_XIP_LINKER_CONFLICT.md` §4）：

| 方案 | 做法 | 实测代价/风险 |
|---|---|---|
| A. 链接脚本单调化（**已实施**） | `.ext_ram.dummy` 改成 `MAX(ABSOLUTE(.), ORIGIN + (_rodata_reserved_end - _flash_rodata_dummy_start))`；配套把 `esp_psram.c` 的 heap 起点改成按 `_ext_ram_bss_end` 绝对地址裁剪 | ✅ 已落地：fork `components/esp_system`（1.04 MB）+ `esp_psram` 硬化；ext BSS `0x501b0000`/0x5548，`.dram0.bss` −21,832，app +1.2 KB，`sram` +21,600 |
| B. 抬高 LOG_MAXIMUM_LEVEL（推荐先打通） | `CONFIG_LOG_MAXIMUM_LEVEL_VERBOSE=y`（choice 符号），WiFi 日志段全部进 `flash_rodata`，noload 变空 | ✅ 链接通过，**app +58.4 KB**；只治 WiFi 一个来源，依赖 IDF 的 wifi linker.lf 条件表 |
| C. 项目内改映射 | 给 `libesp_wifi.a` 另行映射 `wifi_log_*` 到 `flash_rodata` | 不可行：ldgen 不允许同一 archive/sections 重复映射 |
| D. 维持现状（历史方案） | 里世界不开 ext BSS（WiFi 22 KB BSS 留内部 RAM） | 里世界余量本就充裕，二合一前没有实际损失；但合并固件**必须**开 ext BSS（否则 §4.1 预算为负），故此方案只适用于双 app 阶段 |

**结论（2026-11-23 更新）**：**方案 A 已落地并通过真机测试** —— `components/esp_system` 本地
fork 打 `MAX(…)` 补丁 + `components/esp_psram` heap 起点硬化，里世界 `sdkconfig.role.inner`
恢复 `ext BSS = y`。实测：里世界 `.ext_ram.bss` 21,832 B、`sram=222,391`（基线 200,791，
**+21,600**）；表世界 map 与改动前逐字节相同、`sram=88,163`（BT 开）；debug/release 四个
变体都构建通过。真机功能测试 12 项全通过，并观察到 **WiFi 连接 3~5 s → <1 s**、
**USB 传歌 ≈6 → ≈10 MB/s**（内部 RAM 变宽带来的附带收益，机制分析见
`EXT_BSS_XIP_LINKER_CONFLICT.md` §4.1 A-6）。实施细节与三个踩坑见同文档 §4.1（A-4/A-5）。


### 7.2 阶段 1：单固件运行时分支 —— **已实施（2026-11-24）**

计划与实际的对照：

| 文件 | 改动（实际） |
|---|---|
| `main/main.c` | 删掉角色 `#if`；`app_main()` = ①`touch_i2c_bus_init()`（把 I²C0 建总线从 `touch_init` 里拆出来提前）②`rtc_init()` ③`fw_world_boot_request_consume()` 读-缓存-清 RTC 位 ④按世界分派 `inner_world_app_run()` / `player_app_main()` |
| `main/CMakeLists.txt` | `MAIN_SRCS = SHARED + PLAYER + SYNC`（三个分组保留作为"属于哪个世界"的文档，不再裁剪编译集合） |
| `core/utils/power_service.c`、`fake_shutdown.c` | `#if`/`#ifndef CONFIG_FIRMWARE_ROLE_SYNC` 全部改成运行时 `fw_world_is_inner()`（表格里估的"约 23 处"实际是 **5 处文件、10 个判断点**，其余在 CMake 与文档里） |
| `core/system/fw_switch.c/.h` | 重写为"世界"语义：`fw_world_t` / `fw_world_boot_request_consume()` / `fw_world_is_inner()` / `fw_world_name()` / `fw_switch_to_inner()` / `fw_switch_to_player()`；**删掉 `esp_image_verify()`**（不再有第二个镜像要校验） |
| `core/system/inner_world_app.c` | **没有**合并进共享 prelude（见下方决策）：删掉"构建角色串了"的保护分支，其余启动顺序全部保留（里世界仍然只初始化它需要的那一小套） |
| 分支隔离 | 表世界不调 `esp_wifi_init`/`esp_netif_init`/`tinyusb_driver_install`；里世界不调 `audio_init`/`bt_service_init`/`player_controller_*`（后三者由 `fw_world_is_inner()` 兜住） |
| `CONFIG_ESP_MAIN_TASK_STACK_SIZE` | 8192 → **16384**（写进 `sdkconfig.defaults`，两个世界共享） |
| `bootloader_components/` | **删除**，回归 IDF 标准 bootloader（不需要它读 RTC 选分区了） |
| `sdkconfig.role.inner` | **删除**：TinyUSB MSC 两项与 16K 主栈并入 `sdkconfig.defaults` |
| `idfc_buildconfig.json` | 去掉 `role` overlay，`OutputDir` 回到 `build/{variant}` |

**为什么没有把两条启动流程合并成一份共享 prelude**：`player_app_main()` 的顺序是
为"0.7 s 点亮首屏"精调过的（`display → LVGL → 字体 → 开机封面 → 才做 touch/battery/RTC`），
而里世界是"最小初始化 → 直接画功能列表"。硬合并要么把表世界的点亮时刻推后，要么给
里世界强加一层用不到的封面流程。**两条分支各留一份顺序，只共享模块实现**，代价是
`main.c` 里有一小段重复的初始化调用（运行时只执行其中一条，Flash 成本仅几百字节）。

### 7.3 阶段 2：分区 / Bootloader / 构建矩阵 —— **已实施（2026-11-24）**

- `bootloader_components/` 删除后 `idfc build` 直接构建 IDF 标准 bootloader
  （实测 15,376 B，余 37%；自定义版是 16,720 B）。
- `partitions.csv`：**`ota_0` 保留但不再使用**（未分配，留给以后扩 `factory`）。
  没有删掉它是因为当前 `factory` 4 MB 够用，而删/挪分区会牵动 `cdrom`/`font` 偏移
  与全量重刷流程；§6.7 的"cdrom 挪 0xC00000 + factory 扩 5.94 MB"仍是可选后续项。
- 矩阵回到一维：`build/debug` / `build/release`；`sdkconfig.role.inner` 删除。
- `tools/make_full_firmware.py`：去掉 `--sync-image`/`--no-sync` 与 `ota_0` 合并逻辑，
  并新增"`ota_0` 区必须为 0xFF"的校验（整片重刷会顺手清掉旧的里世界固件）。
- 文档：本文 + `INNER_WORLD.md`/`RTC_BOOT_PARTITION.md`（历史结论）+ `AGENTS.md` +
  `FULL_FIRMWARE.md` + `CDROM_TOOL.md` + `WIFI_TIME_SYNC.md` + `IDFC_USAGE.md` 同步。

### 7.4 阶段 3：调优与验收

- 按 §4.1 实测表世界内部/DMA，决定 MSC 8K/4K、主栈 12K/16K、是否 PSRAM 绘制缓冲。
- 若 ext BSS 不稳定：回退到「不开 ext BSS + MSC 4K + 绘制缓冲 PSRAM」，表世界约 92 KB。

### 7.5 实施结果（2026-11-24，debug 变体实测）

**构建/体积**

| 项目 | 数值 | 对照 |
|---|---|---|
| app 镜像 | 0x33dfe0 = **3,399,136 B（3.24 MiB）** | factory 4 MB，余 0xc2020（**19%**） |
| bootloader | **15,376 B**（余 37%） | 自定义 bootloader 16,720 B |
| `.iram0.text` | 112,374 B | player 111,554（+820）、inner 83,684 |
| `.dram0.bss` | **27,088 B** | player 24,608（**+2,480**）、inner 13,352 |
| `.ext_ram.bss` | **46,776 B** | Bluedroid 24,948 + WiFi 21,832 = 46,780 ✓ |
| `.ext_ram.dummy` | 7,360 B（跳到页边界的 gap） | |
| PSRAM 池 | `Adding pool of 13138K`，`Skipping 9K irom / 22K drom gap` | |

**运行时（稳态，串口 `MEM:` 行；本次给该行加了 `dma=空闲/最大连续块`）**

| 世界 | `sram`（内部 8bit 堆） | `dma` 空闲 / 最大块 | fps | 合并前基线 |
|---|---|---|---|---|
| 表世界（BT 开、放歌） | **60,307 B** | 28,315 / 16,896 B | 62~63 | `sram=88,163` → **−27,856 B** |
| 里世界（功能列表） | **178,575 B** | 146,583 / 96,256 B | 62 | `sram=222,391` → **−43,816 B**（付了整个播放器+BT 的静态） |

- 表世界的 −27.9 KB ≈ TinyUSB 静态 17.6K（16K FIFO 在内部 DMA）+ WiFi 余留静态 ~7K
  + 主栈 8K − ext BSS 新增搬运（Bluedroid/WiFi 到 PSRAM 已计入）等，与 §4.1 的
  预算同量级但**比预估好**（预算按 −33K 算）。
- `dma` 最大连续块 16,896 B（> 4KB 硬底线），`sram` 60 KB。**当前参数（MSC 16K +
  主栈 16K）可以不动**；若将来表世界更紧，第一顺位仍是 `CONFIG_TINYUSB_MSC_BUFSIZE`
  16K→8K（换来约 8 KB 内部 DMA，代价是 U 盘速度）。

**启动/切换（真机日志）**

```
I (781) touch: Initialize I2C bus (i2c_master)          ← 世界分派提前建总线
I (787) rtc: PCF85063A ready: 2026-11-23 14:59:52 (valid)
I (793) fw_switch: boot request: none (rtc03=0x00) -> player world
I (807) app_main: running partition: factory (world=player)
... App started @2,467 ms（基线 2.25 s，差 0.2 s，含 16K 主栈与新的静态量）
```

```
I (4744) fw_switch: RTC inner-world request written (rtc03=0x01)   ← SYNC_AUTOSTART
I (4754) app_main: SYNC_AUTOSTART: restarting into inner world
I (614)  fw_switch: boot request: rtc03=0x01 -> inner world (flags kept 0x00)
I (621)  inner_world_app: === 里世界分支启动：world=inner, running partition=factory ===
I (1408) inner_world_app: 里世界就绪：WiFi对时 / USB传歌 / 回到表世界（九宫格）
```

> 2026-11 UI 调整后，里世界主界面与表世界入口都变了（见 `ui/inner_world_ui.c`、
> `ui/settings_page.c`、`ui/settings/settings_inner_confirm.c`）：
> - 里世界 = 播放器同款状态栏（不可下拉，中间「里世界」）+ 3×3 九宫格；
> - 表世界入口 = 第 4 页九宫格第 6 格「更多功能」→ 说明弹窗（列出 WiFi对时 /
>   USB传歌）+「重启」按钮；设置根页的 USB传歌行、时间与日期页的 WiFi对时行已删除。


- **请求位一次性语义验证通过**：里世界启动后位已清 0，随后一次复位
  （`idfc monitor` 的默认 reset）直接回到表世界（`boot request: none -> player world`）。
  这就是双固件时代由自定义 bootloader 提供的"崩溃自动回表世界"安全网。
- 标准 bootloader 日志确认：`call_start_cpu0 at esp-idf/components/bootloader/subproject/...`
  （不再是我们 fork 的那份），没有 otadata 时它直接启动 `factory`。

**尚未在真机验证的部分**（交给用户的清单）：蓝牙长测、WiFi 对时与 USB 传歌的
实际功能链路、充电界面/关机/低电、第 4 页「更多功能」说明弹窗 + 重启（需要触摸操作）。
这些路径的代码与双固件时代一致，差异只在"另一个世界的代码也在镜像里"。

---

## 8. 配置变更清单（已落地）

```ini
# 静态 BSS 搬 PSRAM（WiFi + Bluedroid 共 46.8 KB，实测）
CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y

# MSC 端点缓冲：实测 16K 仍有余量（表世界 dma 最大块 16.9KB），保持 16K 换取 U 盘速度
CONFIG_TINYUSB_MSC_BUFSIZE=16384

# 里世界首帧需要的深栈；合并后表世界也要付（实测 sram 仍 60KB）
CONFIG_ESP_MAIN_TASK_STACK_SIZE=16384

# 保持（shared defaults 已有）
CONFIG_ESP_WIFI_IRAM_OPT=n
CONFIG_ESP_WIFI_RX_IRAM_OPT=n
CONFIG_ESP_WIFI_EXTRA_IRAM_OPT=n
CONFIG_ESP_WIFI_SLP_IRAM_OPT=n

# 暂不打开：里世界余量足够，WiFi 运行时缓冲留内部更快
# CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP is not set

# 可选
# CONFIG_LWIP_IPV6=n
# CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y
```

⚠ `CONFIG_SPIRAM_IGNORE_NOTFOUND` 必须保持 n（ext BSS 要求 PSRAM 一定存在）。

---

## 9. 验证计划与验收标准

> **真机复核清单**：`MERGED_FIRMWARE_TEST_CHECKLIST.md`（烧录注意、期望数值、
> 14 项测试、危险日志关键字、回退办法）。下面保留设计期的验收口径。

### 9.1 启动/布局

- [ ] 启动日志出现预期的 `Skipping … gap` 两行、PSRAM 堆大小合理；
- [ ] `heap_caps_get_info()` 正常，无 ext BSS 与 gap 池重叠；
- [ ] `draw buffers` 日志显示实际放置（PSRAM/内部）与尺寸；
- [ ] 两个分支都能正常启动；切换 20 次无异常。

### 9.2 表世界（最紧）

- [ ] 蓝牙连接 + 播放 FLAC/OGG/MP3 + 封面 + 快速滚动，连续 1 小时；
- [ ] `MEM:` 的 `iram=` 与 `heap_caps_get_free_size/largest_free_block(MALLOC_CAP_DMA)`
      不低于可接受阈值（目标 ≥40 KB 内部 / ≥35 KB DMA）；
- [ ] 无 `sdmmc_cmd: allocate_dma_buf` 失败、无判坏曲跳歌；
- [ ] 设置页、息屏/亮屏、低电关机、充电界面正常。

### 9.3 里世界

- [ ] WiFi 对时成功/失败/重试各 10 次；对时期间 NVS/SD 写入无崩溃；
- [ ] USB MSC 在 16K/8K/4K 下的实测拷贝速度；断开/重连/退出重启正常；
- [ ] 回到表世界后蓝牙/播放正常，RTC 位已清、崩溃回表世界兜底有效。

### 9.4 构建/体积

- [ ] `idf.py size` / map 确认 app ≤4 MB（目标 release ≤3.4 MB）；
- [ ] 首次迁移全量烧录（bootloader + partition table + app）后 nvs/font/cdrom 正常。

---

## 10. 风险与回退

| 风险 | 影响 | 回退/缓解 |
|---|---|---|
| ext BSS + XIP + fork gap 不兼容 | 启动堆损坏/崩溃 | 关 ext BSS，改「MSC 4K + 绘制缓冲 PSRAM」（≈92 KB） |
| Bluedroid BSS 在 PSRAM 影响 BT 音频 | 卡顿/断音 | 关 ext BSS；或只保留 WiFi BSS 搬移的自定义 linker 方案（需另评估） |
| DMA 池不足 | SD 读失败、刷屏异常 | 先降 MSC 到 4K，再降 `SPIRAM_MALLOC_ALWAYSINTERNAL`，最后 PSRAM 绘制缓冲 |
| 主栈 16K 太重 | 表世界余量少 8K | 试 12K，覆盖里世界首帧/设置页复测 |
| 单固件单故障域 | 里世界崩溃可能影响升级/回退 | 读后清 RTC 位；可选 RTC 重试计数强制回表 |
| 4 MB factory 余量小 | 后续功能放不下 | 把 cdrom 挪到 0xC00000，factory 扩到 5.94 MB |
| 工具/文档不同步 | 烧录流程出错 | 阶段 2 一次性更新 `idfc` 配置、`FULL_FIRMWARE.md`、脚本 |

---

## 11. 待定决策（2026-11-24 更新）

1. ext BSS 是否作为默认？——**两个世界都默认开**（表世界 2026-11-23、合并固件 2026-11-24，
   实测 `.ext_ram.bss` 46,776 B）。BT 音频长测若有问题，第一顺位是关掉它改
   「PSRAM 绘制缓冲」兜底（≈92 KB），但那会掉到 34 fps。
2. MSC FIFO 最终 8K 还是 4K？——**暂时保持 16K**：表世界 `dma` 最大连续块 16,896 B，
   高于 4 KB 硬底线，没有触发降档的必要；U 盘速度因此保住 ≈10 MB/s。
   如果未来表世界内部 RAM 变紧，先降到 8K（+8 KB 内部 DMA）。
3. 主栈 16K 还是 12K？——**暂时 16K**（实测表世界 `sram` 60 KB 有余量）。
   要收的话按 MERGED_FIRMWARE.md §7.4 覆盖里世界首帧 + 设置页复测。
4. 是否扩 factory 到 5.94 MB？——当前不需要（余 19%），留作后续选项；
   `ota_0` 那 4 MB 就是为它留的。
5. 里世界是否也显示充电界面？——**不显示**：`bit2` 由表世界分支消费，里世界开机
   直接清掉该标志（`fw_switch_clear_boot_flags()`），充电界面仍只在表世界出现。
6. 真机功能回归清单（蓝牙长测 / WiFi 对时 / USB 传歌 / 充电界面 / 关机）交给
   用户执行，见 `INNER_WORLD.md` 与 §9.2/§9.3。

---

## 12. 参考

- `INNER_WORLD.md`：双固件现状、里世界启动流程、内存实测
- `RTC_BOOT_PARTITION.md`：自定义 bootloader / RTC 位域 / flash 擦写账
- `XIP_FROM_PSRAM.md`：XIP 段布局、PSRAM 堆、gap 池根因
- `PSRAM_DRAW_BUF_EXPERIMENT.md`：绘制缓冲 PSRAM 的帧率/代价
- `DUAL_APP_TIME_SYNC.md`：WiFi 27KB 静态 + 65KB 峰值的来源
- `BOOT_FLOW_SUMMARY.md`：表世界终态内部/DMA 余量
- `IRAM_DMA_AUDIT.md`、`IRAM_AUDIT_LVGL9.md`：内部 RAM / DMA / `iram=` 口径
- 代码：`main/main.c`、`main/CMakeLists.txt`、`core/system/fw_switch.c`、
  `core/network/wifi_time_sync.c`、`core/system/usb_msc.c`、`core/ui/lvgl_port.c`、
  `main/Kconfig.projbuild`、`partitions.csv`、`bootloader_components/`
