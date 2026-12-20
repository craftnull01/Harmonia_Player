# 开机时间优化调查（从复位到亮屏、从亮屏到主界面）

> 2026-12-05，ESP32-S31 / FakePodNano Pro V1，debug 构建，串口 115200。
> 本文是**实测报告**：先用探针量出每个阶段，再做 A/B 实验验证
> 「并行处理 / 延迟加载 / 少打日志」各自能省多少，最后给出按收益排序的
> 优化清单与风险。实验代码全部用 quickconfig 包住（默认关闭），见 §8。

## 0. 结论摘要（TL;DR）

在这台设备、这张卡（5861 个音乐文件）上，冷启动：

| 场景 | 到开机封面亮 | 封面→主界面 | 到主界面总计 |
|---|---:|---:|---:|
| 现状（debug，日志全开，自动重扫**关**） | ~1.45 s | ~1.04 s | **~2.49 s** |
| 现状（同上，自动重扫**开**＝出厂默认） | ~1.45 s | ~2.24 s | **~3.68 s** |
| 并行化 + 显示提前上电（`BOOT_FAST`） | 1.43 s | 0.74 s | **2.17 s** |
| 再把开机日志压到 WARN（`BOOT_QUIET`，≈release 建议） | 1.20 s | 0.38 s | **~1.59 s** |

按收益排序（都已在真机验证）：

1. **串口日志本身**：开机路径上有 **153 条 INFO / 约 10 KB**，115200 下纯
   UART 时间约 **870 ms**，实测占掉开机 **约 580 ms**（其余被等待/并行掩盖）。
   release 把日志级别压到 WARN（或调试串口提到 921600）是**最便宜、最大**的一刀。
2. **并行初始化 + 显示提前上电**：把 battery/rtc、SD/pldata 放到 Core1，
   字体与 VCI 上电等待重叠，封面加载推迟到首帧之后；
   日志全开时 −0.32 s（封面→主界面 1.04 s → 0.74 s）。
3. **bootloader 的 XIP 拷贝约 0.38 s**（3.33 MB .text+.rodata 拷进 PSRAM）：
   最大的一块结构性成本，但它是**为了帧率**（24~30 → 40 fps）刻意换来的，
   见 `XIP_FROM_PSRAM.md`；要动只能改配置或优化拷贝实现，风险高。
4. **非可见页面开机就建**（目录 0.10 s + 播放列表 0.06 s + 设置 0.02 s，
   日志全开时 0.18 s）：默认停在「正在播放」页，这三页可以延迟到首帧之后
   或首次滑到时再建（§7.1 给出设计与代价）。

> **自动重扫（曲库指纹探测）不做优化**：设置页已经明确说明"大曲库会拖慢
> 开机（约 5000 首 / 1.2 秒），小曲库几乎无感"，这是用户可预期、可关闭的
> 行为，不属于需要偷偷绕开的开销。本文只保留测量值（§6）作为背景数据。

> ⚠ 绝对值有 ±0.18 s 的**启动类型差异**：USB 复位/上电（PSRAM 重新调时序）
> 比软件复位多约 180 ms。本文的跨场景对比一律用 **app_main 之后的相对时间**
> （`splash − app_main`、`main − splash`），它们与启动类型无关。

---

## 1. 测量方法

### 1.1 探针

新增 `core/utils/boot_trace.{c,h}` + quickconfig **`BOOT_TRACE`**：

- 在 app_main / NVS / deep_worker / 显示 / LVGL / 字体 / 开机封面 / 触摸 /
  PMU / 开机原因 / RTC / 音频 / 蓝牙 / 按键 / SD / pldata / 曲库探测 /
  播放器 / 主界面各页面 / 首帧 各打一个时间点；
- 时间戳用 `esp_timer_get_time()`（微秒，**app 启动后**的时间），
  summary 再用 `esp_log_timestamp()` 换算出「复位后」时间（误差 <1 ms）；
- **所有标记只在最后一次性打印**（`SUMMARY` 处），避免「打日志本身把被测
  时间拉长」——第一版逐条打印时，35 条标记把开机多撑了约 200 ms。

快速复现：

```powershell
idfc build -qc BOOT_TRACE                       # 只量时间线（自动重扫按设备设置）
idfc build -qc BOOT_TRACE -qc BOOT_TRACE_PROBE  # 强制走一遍曲库探测（只量耗时）
idfc flash ; idfc monitor --wait-for "SUMMARY"
```

### 1.2 两把「尺子」

- `splash − app_main`：app_main 到**开机封面首帧提交 + 亮度置位**；
- `main − splash`：封面亮到**主界面首帧提交 + 亮度恢复**。

「亮屏」以 `display_set_brightness()` 返回为准（面板在 1 ms 内响应；
真正的光子发射无法用软件测，但这个点与用户看到画面的时刻差 <5 ms）。

### 1.3 已知噪声

- 每条 INFO 日志 4~6 ms（115200、约 60~80 字符），**同步阻塞**；
- SD 卡/文件系统冷热、CPU 调频、cover 解码与首帧抢 Core1，会带来 ±20 ms；
- 上电/ USB 复位 vs 软件复位：PSRAM 时序调校差 ~180 ms（见 TL;DR 注）。

---

## 2. 基线时间线（冷启动，日志全开，自动重扫关）

`app_main` 在**复位后 818 ms** 才被调用：其中 bootloader 约 600 ms、
系统初始化到 app_main 约 218 ms。之后：

| 阶段 | 相对 app_main（累计） | 本段耗时 | 说明 |
|---|---:|---:|---|
| app_main 入口（I²C0 + RTC 读世界位） | 0 | 17 ms | 世界分派只读一个 RTC 字节 |
| config_store（NVS + 配置槽位） | 17 | 67 ms | 单 blob 读取；日志占 ~48 ms |
| deep_worker 创建 | 84 | 21 ms | 必须早建（内部 RAM 碎片化前） |
| display_init | 105 | **322 ms** | 含 VCI 上电 130 + 面板 reset/init ~160 + SPI/IO |
| lvgl_port_init | 427 | 87 ms | 两块 42 KB DMA 绘制缓冲 + PPA + 任务 |
| 默认封面 RGB565 生成 | 514 | 23 ms | 423 KB PSRAM，索引色→RGB565 |
| 系统字体（NPF1 mmap） | 537 | 39 ms | font 分区 mmap + 替换规则 |
| **开机封面首帧 + 点亮** | 576 | **56 ms** | LVGL 渲染 + 423 KB QSPI 传输（~26 ms） |
| 触摸（异步，I²C 扫描） | 632 | 43 ms | 扫描 4 个地址的日志占 ~28 ms |
| AXP2101 / 电池 | 675 | 87 ms | I²C 读写 + IRQ；日志占 ~50 ms |
| 开机原因 / 限充 | 762 | 45 ms | 读 PMU 0x20/0x21 |
| RTC（幂等） | 807 | 24 ms | 已在 app_main 开头初始化 |
| 音频（I²S + CS43131 + 192 KB ring） | 831 | 99 ms | I²C1 写寄存器 + DMA |
| 蓝牙服务 | 930 | 46 ms | bt_store NVS + 编码器 |
| 按键服务 | 976 | 28 ms | GPIO + 任务 |
| SD 挂载 | 1004 | **150 ms** | 含根目录 14 行日志（~70 ms） |
| pldata 整块读卡 | 1154 | 74 ms | 625 KB / 8.4 MB/s |
| boot_flow（缓存校验 + 卡 ID） | 1228 | 10 ms | CRC32 已在 pldata 载入时算过 |
| player_controller_init | 1238 | 87 ms | 播放列表映射 + 随机序列 + 起播命令 |
| app_ui_create | 1325 | **246 ms** | 见下 |
| 主界面首帧 + 亮度恢复 | 1571 | **94 ms** | 423 KB 全屏重绘 + 封面解码抢核 |
| **App started** | 1665 | 35 ms | 汇总/后续初始化 |

> 逐条相加约 1665 ms，实测 `main − app_main = 1676 ms`，差 ~11 ms 是取整与
> 阶段间日志/调度。`app_ui_create` 的 246 ms 之外，
> `player_controller_init` 另有 87 ms；两者合计才是「boot_flow 到首帧」的 333 ms。

`player_controller_init + app_ui_create` 的 333 ms：

| 子项 | 耗时 |
|---|---:|
| 目录页（174 个目录的虚拟列表） | 96 ms |
| 播放列表页（541 首） | 59 ms |
| 正在播放页（含歌词层） | 22 ms |
| 播放设置页（九宫格） | 14 ms |
| ClickWheel | 10 ms |
| tabview 收尾 / 切页 / 状态栏 / 通知栏 | 41 ms |
| 小计（实测 246 ms，差额为 gstyle/内部日志） | 242 ms |
| player_controller_init（另计） | 87 ms |

> ⚠ 上表是**日志全开**的读数；每条日志都记在调用它的任务头上
> （例如 `lvgl_port_init` 的 87 ms 里有 ~59 ms 是 8 行日志）。

### 2.1 自动重扫开启时（出厂默认）

`playlist_builder_probe_signature()` 遍历整棵曲库树算签名：
**5861 个文件 1.18 s**。它发生在 `boot_flow_run()` 里、**主界面创建之前**，
所以用户要盯着开机封面多等 1.18 s → 总计约 3.68 s。

> 本机设置里「自动重扫」是**关**的（只校验缓存 CRC32 就直接进主界面），
> 所以本机现状是 2.49 s；但新机器/默认配置是 3.68 s。

---

## 3. 复位后到 app_main 的 818 ms 在哪

| 区间 | 内容 | 约 |
|---|---|---:|
| 0 → 221 ms | ROM + bootloader 初始化、flash 配置 | 221 ms |
| 221 → 487 ms | PSRAM 初始化/时序调校 + **.rodata 拷入 PSRAM**（1.18 MB） | 266 ms |
| 487 → 599 ms | **.text 拷入 PSRAM**（2.15 MB） | 112 ms |
| 599 → 818 ms | 系统初始化：堆、PSRAM 池、flash 驱动、sleep_gpio、**core dump 检查**、main_task | 218 ms |

关键点：

- **XIP from PSRAM 的 3.33 MB 拷贝 ≈ 0.38 s**。它换来的是列表滚动
  24~30 → 40 fps（`XIP_FROM_PSRAM.md` §1、§4），**不是可随手关的开关**。
  真要动有三条路：① 减小固件（release 的 .text/.rodata 更小，能省几十 ms）；
  ② 优化 bootloader 的逐页 memcpy（当前 ~8.8 MB/s，偏慢，但属 IDF 内部实现，
  项目已 fork `components/esp_psram`，技术上可改）；③ 关掉 XIP 换启动速度，
  代价是帧率（需产品决策）。
- 系统初始化里的 **core dump 检查**（`CONFIG_ESP_COREDUMP_CHECK_BOOT`）
  实测 757→787 ms 约 **30 ms**（读 16 KB core dump + 校验）；
  不需要崩溃转储时可关，省 ~30 ms。
- `sleep_gpio` 配置约 15 ms（为 light sleep 保存/切换 GPIO 状态），
  S31 目前不用 light sleep，可评估关闭。

---

## 4. 最大的一刀：开机日志

**实测**：`BOOT_QUIET`（app_main 一开始 `esp_log_level_set("*", WARN)`）
把「封面→主界面」从 741 ms 压到 **366 ms**，整机从 2.14 s 压到 **1.57 s**。

**原因**：app_main 到 App started 之间共 **153 条 INFO、10,021 字符**。
115200 8N1 的理论吞吐是 11.52 KB/s，即**光把这些字符发出去就要 870 ms**；
ESP_LOG 是同步阻塞写，调用它的任务（往往正是开机主任务）就得等。

分布举例（日志 vs 净耗时）：

| 阶段 | 日志全开 | 日志压到 WARN |
|---|---:|---:|
| NVS 配置加载 | 57 ms | 9 ms |
| lvgl_port_init | 87 ms | 28 ms |
| 触摸（I2C 扫描 4 条） | 43 ms | 15 ms |
| 音频初始化 | 99~131 ms | 44 ms |
| 蓝牙服务 | 46~80 ms | 1 ms |
| SD 挂载（根目录 14 行） | 150 ms | 60 ms |
| 目录页创建 | 96~112 ms | 46 ms |
| 主界面首帧 | 94 ms | 40 ms |

**建议**（按侵入性排序）：

1. **release 构建把日志级别降到 WARN**（`sdkconfig.defaults.release` 加
   `CONFIG_LOG_DEFAULT_LEVEL_WARN=y`）。release 本来就没有性能监视/内存快照，
   面向用户不需要开机 INFO；实测收益 ~0.5 s，风险极低。
   ⚠ 若要保留现场排查能力，可只对 `sd_card` / `axp2101` / `lvgl_port` 这几个
   刷屏大户在 release 里 `esp_log_level_set(..., WARN)`，而不是全局。
2. **调试串口改 921600**（`CONFIG_ESP_CONSOLE_UART_BAUDRATE`）：
   同样 153 条日志从 870 ms 降到 ~110 ms。代价是 `idfc monitor` 要同步用
   921600（idfc 当前命令写死 `-b 115200`，需确认是否跟随 sdkconfig）。
3. 删掉「只为证明能读」的打印：SD 根目录列表 14 行（~70 ms）、
   I2C 扫描每个地址一行、AXP2101 寄存器整段 dump。这些属于调试信息，
   可以收进 `#if CONFIG_LOG_LEVEL_DEBUG` 或只在失败时打印。

> 注：release 构建不开 `CONFIG_MEM_TRACE`，所以 release 的日志比本文的
> debug 基线少约 10 行 MEMTRACE（~50 ms），实际收益略小于 580 ms。

---

## 5. 实验一：并行处理 + 延迟加载（quickconfig `BOOT_FAST`）

### 5.1 做了什么

| 子项 | 做法 | 为什么安全 |
|---|---|---|
| 显示提前上电 | `display_power_on()` 在 config_store 之后立即拉高 VCI_EN（低 10 ms + 高后等 120 ms 的**纯等待**）；`display_init()` 只补剩余时间 | 上电时序不变，只是把等待提前；面板仍保持 DISPOFF/亮度 0，不会白屏 |
| 字体提前挂载 | 系统字体在 `display_init()` 之前（主任务）挂载，填掉 VCI 等待 | 字体不碰面板/LVGL 对象；2026-12-05 隔离测试：**仅移动字体是稳定的** |
| 电池/开机原因/RTC 后台做 | Core1 `boot_hw` 任务，与显示/LVGL/字体重叠；充电界面判定前 join | 只依赖 I²C0（app_main 最前面已建好）与 config_store |
| SD + pldata 后台做 | 充电界面判定之后启动 Core1 `boot_sd` 任务，与音频/蓝牙/按键初始化重叠，`boot_flow_run` 前 join（超时 10 s 兜底） | SDMMC/FAT 与音频 I²C1/I²S 无共享；放在 LVGL 绘制缓冲分配之后，不抢 DMA 池 |
| 首次封面加载推迟 | `app_ui_create()` 末尾不再放行，主任务在**主界面首帧提交之后**调用 `app_ui_enable_cover_load()` | 封面解码不再和首帧抢 Core1/PSRAM；封面晚 ~170 ms 出现 |

> ⚠ **默认封面 `default_cover_img()` 绝不能提前到 `display_init()` 之前**：
> 2026-12-05 实测会引发 Core1 随机 Store access fault（见 §11）。本实验的
> 最终版本已把封面放回「LVGL 之后、画封面前」的原位置，只提前字体。

### 5.2 实测（日志全开，自动重扫关）

| 指标 | 基线 | BOOT_FAST | 变化 |
|---|---:|---:|---:|
| app_main → 封面亮 | 637 ms | 608 ms | −29 ms |
| 封面 → 主界面 | 1039 ms | **742 ms** | **−297 ms** |
| app_main → 主界面 | 1676 ms | 1351 ms | −325 ms |
| 其中串行初始化链 | 596 ms | 333 ms | −263 ms |
| 其中主界面首帧 | 94 ms | 68 ms | −26 ms（封面延后） |

段内明细（BOOT_FAST，日志全开）：字体 75 → 显示 244（VCI 被字体填掉一部分）→
LVGL 87 → 封面 23 → 点亮 56；之后触摸 43 → 等 hw 9 → 音频 131 → 蓝牙 75 →
按键 33 → 等 SD 24 → boot_flow 10 → 播放器 87 → UI 253 → 首帧 68。
（串行链 596 → 333 ms：SD+pldata 的 224 ms 被塞进音频/蓝牙/按键的 239 ms 里。）

### 5.3 实测（日志压到 WARN）：并行收益被「日志成本」掩盖

| 指标 | 串行 + 静音 | BOOT_FAST + 静音 |
|---|---:|---:|
| app_main → 封面亮 | 394 ms | 404 ms |
| 封面 → 主界面 | 415 ms | **366 ms** |
| app_main → 主界面 | 809 ms | 770 ms |

（静音数据里 BOOT_FAST 的封面仍是"提前生成"的旧版；安全版把封面放回
LVGL 之后，封面亮约晚 25 ms，其余不变。）

结论：**日志关掉后，硬件与 CPU 的真实下限约 0.75 s**；此时并行只能再省
~60 ms，因为串行链本身已经只剩 ~160 ms（battery 5 + 音频 44 + SD/pldata 113
等）。**先关日志，再谈并行**。

### 5.4 风险与回归清单（BOOT_FAST 尚未转正）

- 充电专用界面：`boot_sd` 在充电判定**之后**才启动，不会白挂卡；
  `boot_hw` 会跑 battery/boot_reason（充电界面本来就需要）。
- 无卡/首次开机扫描：SD 任务失败后 `sd_card_is_mounted()==false`，
  `boot_flow_run()` 走无卡界面；扫描任务与播放列表路径未改动。
- 深度休眠/唤醒：`display_power_on()` 幂等，`display_init()` 只在开机调用。
- 必须回归：正常开机（有卡/无卡/首次扫描/充电界面）、播放起播、封面、
  切页、息屏亮屏、蓝牙、插拔充电器。

---

## 6. 不做优化：自动重扫的曲库探测

设置页（「重新扫描」）已经明确写了：**自动重扫开启时，大曲库会拖慢开机**
（约 5000 首 ≈ 1.2 s），小曲库几乎无感；用户可以按需关闭。这是可预期的
行为，不是需要绕开的隐藏开销，因此**不做"挪到后台/乐观进入"的改动**。

这里只保留测量值供以后参考：

| 场景 | 封面 → 主界面 | 总时间 |
|---|---:|---:|
| 自动重扫开（5861 个文件） | 2235 ms | 3684 ms |
| 自动重扫关 | 1039 ms | 2488 ms |
| 探测本身耗时 | — | **1180 ms（5861 文件）** |

> 结论：**保持现状**。若以后用户抱怨，优先引导他把「自动重扫」关掉，
> 而不是改启动流程（改流程会引入"曲库变化晚发现/重扫与播放抢状态"的新问题）。

---

## 7. 还没做、但值得做的

### 7.1 非可见页面延迟创建（预计 −0.10 ~ −0.18 s）

开机默认停在「正在播放」（tab 2），但 `main_ui_create()` 现在把
目录页（46~112 ms）、播放列表页（38~59 ms）、播放设置页（13~14 ms）
全部建好。可以：

- 开机只建 tab 2，其余三页**在主界面首帧之后**用 `lv_timer` 分批建
  （每帧建一页，避免一次卡 50 ms）；或
- 首次滑到该页时再建（会有一次 40~110 ms 的卡顿，体验差，不建议）。

⚠ **难点是 tab 顺序**：三个页面模块都是在 `*_create(tv)` 里自己调
`lv_tabview_add_tab()`，后建会追加到末尾、打乱下标。需要把每个模块拆成
「建空 tab（开机按 0/1/2/3 顺序先占位）」+「往指定 tab 填内容」两步
（`*_create_on(page)`）。改动集中在 `main_ui.c` 与三个页面模块，功能不变，
但必须回归滑页、ClickWheel、跑马灯、状态栏页名。

### 7.2 音频 / 播放器 / 蓝牙再往后挪（预计 −0.05 ~ −0.15 s）

- `audio_init()`（净 44 ms）在充电判定后是主任务串行做的。可以交给 Core1，
  与 SD 任务并行（它用 I²C1 + I2S DMA，不碰 SD/SPI）。
- `player_controller_init()`（87 ms）里包含「恢复现场 + 建随机序列 + 投递
  起播」，其中**起播解码**会立刻与 UI 创建抢 Core1。可拆成
  「只加载播放列表（UI 需要）→ 建 UI → 再启动播放器任务」，
  预计再省 30~50 ms，代价是首曲晚 ~100 ms 出声。
- `bt_service_init()`（净 1 ms，日志全开时 46~80 ms）本身是异步的，
  可以放到首帧之后（蓝牙晚 200 ms 可用，用户几乎无感）。

### 7.3 开机封面本身（~40 ms，收益有限）

`splash 41 ms` ≈ LVGL 渲染（把 423 KB RGB565 分块拷进绘制缓冲）+ QSPI
传输（423 KB / 16 MB/s ≈ 26 ms）。可以试：
- 预生成 RGB565 后直接 `esp_lcd_panel_draw_bitmap` 整屏一次提交，
  绕开 partial 分块（省几次 DMA 提交/中断，估计 5~10 ms）；
- ⚠ **不要**为了这 10 ms 把 QSPI 提到 80 MHz：`display.h` 已记录
  80 MHz 会留 1px 黑竖线，40 MHz 是硬约束。

### 7.4 收掉启动期的调试打印（含在 §4，约 −0.1 s）

- SD 根目录 14 行、I2C 扫描逐地址、AXP2101 整段寄存器 dump；
- `esp_core_dump_flash` 的启动检查（~30 ms，`CONFIG_ESP_COREDUMP_CHECK_BOOT=n`）；
- `sleep_gpio`（~15 ms，S31 不用 light sleep 时可评估）。

### 7.5 bootloader 的 XIP 拷贝（−0.1 ~ −0.38 s，风险高）

三条路线（详见 §3）：减小固件、优化 `components/esp_psram/xip_impl` 的
逐页 memcpy、或关掉 XIP。**不建议**在没做帧率对照前动第 2/3 条。

---

## 8. 实验代码与开关（默认全关）

| quickconfig | 作用 | 文件 |
|---|---|---|
| `BOOT_TRACE` | 开机时间线探针（标记只在结尾一次性打印） | `core/utils/boot_trace.{c,h}`，各阶段调用点 |
| `BOOT_TRACE_PROBE` | 强制走一遍曲库探测（只量耗时，不改缓存） | `ui/boot_flow.c` |
| `BOOT_FAST` | 提前上电 + 字体/电池/SD 并行 + 封面延后（封面本身不提前） | `main.c`、`core/hardware/display.{c,h}`、`ui/app.{c,h}` |
| `BOOT_QUIET` | 开机日志压到 WARN（量化日志成本） | `main.c` |

复现最佳组合：

```powershell
idfc build -qc BOOT_TRACE -qc BOOT_FAST -qc BOOT_QUIET
idfc flash ; idfc monitor --wait-for "SUMMARY"
```

不传 `-qc` 即恢复原行为（所有实验代码都被 `#if` 编译掉/不生效）。

---

## 9. 不要动的东西（已有设计理由）

| 项 | 理由 / 文档 |
|---|---|
| XIP from PSRAM | 换 40 fps；关闭会回到 24~30 fps（`XIP_FROM_PSRAM.md`） |
| QSPI 40 MHz | 80 MHz 有 1px 黑竖线残留（`display.h`、`PPA_ACCEL.md`） |
| LVGL 在 display 之后立刻启动 | 已把首次点亮从 1.9 s 提前到 ~1.4 s，是当前结构的基础 |
| 开机封面先写满再置亮度 | 防白屏（`display.c` / `boot_flow.c`） |
| 封面加载的「放行」门 | 避免封面解码与 UI 创建抢内部 RAM/CPU（`IRAM_AUDIT_LVGL9.md` §13.3） |
| 播放列表缓存放 SD 卡 | 写卡不关 flash 缓存（`PLDATA_ON_SDCARD.md`） |
| pldata 必须在 SD 之后、LVGL 锁之前 | 锁内读 625 KB 会冻 UI |
| 设置菜单懒加载 | 已做过（省 29 KB 内部 RAM / 305 ms），不要退回 |

---

## 10. 建议的落地顺序

1. **release 日志级别 WARN**（或 921600 调试口）——一行配置，−0.5 s。
2. **`BOOT_FAST` 转正**（先按 §5.4 回归，再长期 soak）——−0.32 s（日志全开）。
3. **非可见页面延迟创建**——−0.1 ~ −0.18 s，需要拆页面模块 API。
4. 音频/播放器/蓝牙再挪 + 收掉调试打印——合计 −0.1 ~ −0.2 s。
5. 评估 core dump 检查、sleep_gpio、XIP 拷贝（收益递减，风险递增）。

按 1~3 落地后，冷启动到主界面预期 **~1.6 s**（自动重扫关；开自动重扫时按
曲库大小另加 0~1.2 s，属设置里已说明的预期行为）；封面点亮约 **1.2 s**。

---

## 11. 2026-12-05 崩溃调查：不能提前生成默认封面

### 11.1 现象

做"封面/字体提前到 display_init 之前"的实验时，设备进入**约 2.5 s 一次的重启循环**：

- 全部是 **Core 1 panic（Store / Load access fault）**；
- 崩溃点**每次不同**：`heap_caps_aligned_calloc` 的 memset（430 KB 封面像素）、
  `song_meta_load` 写栈上结构体、`mp3d_synth` 写 `lins` 栈缓冲、
  `cover_decode_hw`、`L3_huffman`……；
- 出错地址都是 **PSRAM**（0x504b/0x504e/0x5054 段），且很多是**任务自己的
  PSRAM 栈地址**（如 `out=0x504e141c`、`lins=0x504c04f0`）；
- `MEPC` 有时在 0x2f80xxxx（flash 映射地址），说明现场已被破坏。

### 11.2 二分结果（同一台设备，每次刷完观察 30~45 s）

| 变体 | 结果 |
|---|---|
| 原顺序：display → LVGL → 封面 → 字体 | **稳定**（多次 30~45 s 无崩溃） |
| 封面 + 字体都提前到 display 之前 | **崩溃循环** |
| **只提前封面** | **崩溃循环**（可稳定复现） |
| **只提前字体** | **稳定** |
| 封面在 display 之后、**LVGL 之前** | **崩溃循环** |
| display 之前做一次 423 KB 分配 + memset + **立即 free**（不生成封面） | **稳定** |
| display 之前做 423 KB 分配 + memset 并**保留**（不生成封面） | **崩溃循环** |
| 顺序恢复、只留 BOOT_FAST 的并行/延迟项 | 稳定（实测 2169 ms） |

阶段性结论：真正的触发条件是「**在 `lv_init()`（`lvgl_port_init`）之前，
PSRAM 里已经存在一块大块存活分配**」；与封面生成逻辑、display_init 都无关
（"只提前字体"稳定；哑分配只要 free 掉也稳定）。

### 11.3 地址对比：所有分配地址几乎完全相同

用临时的 `PSRAM_TRACE`（打印每次分配地址）对比（该诊断工具在调查结束后已随
其余临时开关一并移除，见 §11.8）：

| 分配 | 安全顺序 | 提前封面 |
|---|---|---|
| cover-raw / pixels | `0x503507E8` / `0x50350800` | `0x5034CE68` / `0x5034CE80` |
| touch_init 栈 | `0x503B8C54` | `0x503B8C54` |
| pmu_irq 栈 | `0x503B9E4C` | `0x503B9E4C` |
| pldata | `0x503F671C` | `0x503F671C` |
| lyrics_print 栈 | `0x50492720` | `0x50492720` |
| mp3_play 栈 | `0x504B9910` | `0x504B9910` |
| cover_load 栈 | `0x50493F2C` | `0x504940AC` |

只有封面缓冲自己的地址不同，其余任务栈/大缓冲**逐一相同**。这基本排除了
"某块缓冲正好落进坏页"的简单解释。

### 11.4 进一步排除

1. **不是 flash 关 cache 窗口**：临时在
   `components/spi_flash/cache_utils.c` 的
   `spi_flash_disable_interrupts_caches_and_other_cpu()` 前后加了日志
   （`CACHEOP`，已删除），整个开机到崩溃期间**一条都没有**——没有 flash 写。
2. **不是坏页/PSRAM 时序**：临时 `PSRAM_SELFTEST` 在 app_main 早期分配 12 MB，
   逐 64 KB **整页写入并读回**（约 200 ms）全部通过，覆盖
   `0x5034C000 ~ 0x50F4C000`；崩溃地址（如 `0x5058EEC0`）就在这段内。
3. **不是 power_service / esp_pm 调频**：跳过 `power_service_init()` 仍然崩。
4. **不是 heap 遍历本身**：把 MEMTRACE 变空（`NO_MEMTRACE`）后仍崩在
   `heap_caps_aligned_calloc` 的 `memset`、`mp3d_synth` 等位置。
5. 崩溃现场：Core1、Store access fault，`MTVAL` 是**合法且刚验证过可写的
   PSRAM 地址**，`MEPC` 落在 ROM 的 `memset`（`0x2F8220DE`）；多次重启的
   地址/函数各不相同。

### 11.5 结论（目前的边界）

**已证实**：在 `lv_init()` 之前保留一块 423 KB 的 PSRAM 分配，会让后续
PSRAM 访问出现随机 Store/Load access fault；分配后立即释放、或放到 LVGL
初始化之后就完全正常。这不是封面代码的 bug，而是**启动顺序 + PSRAM 大块
存活分配**共同触发的底层问题。

**尚未证实**：具体是哪一层出错。现象（合法地址、随机位置、无 flash 操作、
全量写测试通过）更像 **PSRAM 的 MMU/PMA 映射在运行时被破坏**，或
**XIP from PSRAM 与 heap 的某种交互**；但仅靠串口日志无法继续定位。

### 11.6 第二轮隔离矩阵：字体 mmap × 播放 × UI

按"三者谁缺了就不崩"做了一轮隔离（全部仍在"LVGL 之前保留 423KB"的触发条件下）：

| 条件 | 字体 mmap | 持续播放 | UI 创建 | 结果 |
|---|---|---|---|---|
| 无 LVGL（只播放） | — | 有 | — | 稳定 30 s |
| LVGL + 开机封面（无 UI/音频） | 有 | 无 | 无 | 稳定 27 s |
| 完整 UI，**关闭封面加载** | 有 | 有 | 有 | **崩** |
| 完整 UI + **内置回退字体** | 无 | 有 | 有 | **稳 35 s** |
| 完整 UI + 字体 mmap，**起播即暂停** | 有 | 暂停 | 有 | **稳 35 s** |
| **无 UI** + 字体 mmap + 播放 | 有 | 有 | 无 | **稳 30 s** |
| **完整 UI + 字体 mmap + 播放** | 有 | 有 | 有 | **崩** |
| 同上，但**解码任务钉到 Core0** | 有 | 有 | 有 | **稳 35 s** |
| 同上，但**全局关闭分支预测** | 有 | 有 | 有 | **稳 35 s（两次启动）** |
| 无 UI，反复整段读 font 映射区（4.4 MB × 20 轮） | 有 | 无 | 无 | 稳定 |

所以：

- **封面不是必要条件**（关掉封面仍崩）；
- 单纯读 font 映射区也不是（不建 UI 时压测 20 轮不崩）；
- 需要 **字体 mmap（UI 文本/布局会大量读字形）+ 持续播放 + UI 创建** 三者同时存在；
- **把解码任务并到 Core0（单核化）或全局关闭分支预测，崩溃消失**。

这指向 **S31 的双核分支预测 / cache 竞态**（与
`S31_FLASH_CACHE_RACE.md` 记录的 IDFGH-18107 / espressif/esp-idf#18948 同族）：
Core0 在 UI 创建时持续从 flash 映射（font 分区）取字形/取指，Core1 同时在
PSRAM 上解码；分支预测器的投机取指跨到正在变化/不可访问的外部存储映射时，
就会报 access fault（本项目那次是 flash 关 cache 窗口，报 Cache error；这次
没有 flash 写，报的是 PSRAM 地址的 Store/Load access fault）。
"LVGL 之前保留 423KB"很可能只是把两核的时序/布局推到了这个竞态的必现窗口。

### 11.7 已采取的措施

- "提前封面"已完全回退：封面固定在 `lvgl_port_init()` 之后、画封面之前；
- `BOOT_FAST` 只提前**字体**（已验证稳定），不提前任何 PSRAM 大块分配；
- 在 `default_cover_img()` 里加了
  `assert(lv_is_initialized() && ...)`：以后有人再把封面初始化提前，会在
  调用点**立即失败**，而不是几秒后随机崩溃；
- 注释写清原因，避免后来者"顺手优化"。

### 11.8 后续验证建议（需要更硬的工具）

1. **缩小分支预测关闭窗口**：先试"只在 `app_ui_create` + 首帧前后关闭"，
   再试"只在 UI 创建期间关闭"；若够用，可作为低代价的兜底（全局关闭会损失
   一些性能）；
2. **Core dump / JTAG**：把 panic 改成 HALT，抓一次完整 core dump，确认
   投机取指/缓存状态与 fault 地址的对应关系；
3. **XIP-off A/B**：关 `CONFIG_SPIRAM_XIP_FROM_PSRAM` 看是否消失；
4. **提交 Espressif issue**：这次的最小复现很清晰（字体 mmap + 双核播放 +
   UI 创建 + 特定堆布局），且"关分支预测即消失"，对 IDFGH-18107 是很有用
   的补充数据；
5. 若确认是同一 erratum，评估是否需要在**开机 UI 创建窗口**内临时关闭
   分支预测（现有 fork 只在 flash 操作窗口关）。

> **调查用的临时开关已移除**：`PSRAM_TRACE` / `PSRAM_SELFTEST` /
> `PSRAM_EARLY_COVER` / `NO_NPF_FONT` / `NO_COVER_LOAD` / `PAUSE_AFTER_INIT` /
> `PSRAM_NO_UI(_PLAY)` / `PSRAM_NO_LVGL` / `AUDIO_CORE0` / `NO_BRANCH_PRED` /
> `FONT_STRESS` 都在 2026-12-05 收尾时从代码里删掉了（只保留本文档的记录）。
> 要复现 §11 的矩阵，需要按需临时加回对应开关；`default_cover_img()` 的
> 顺序断言保留在代码里，正常构建不会再走到危险顺序。
