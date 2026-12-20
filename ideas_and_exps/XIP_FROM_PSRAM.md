# XIP from PSRAM（.text/.rodata 放进 PSRAM 执行）：根因、修复与时间线

> **状态（2026-11-20 定稿）**：保留 XIP from PSRAM（列表滚动 24~30 → 40fps）；
> **字体用 flash mmap 常驻**；**`esp_psram` 本地 fork 跳过 XIP 段尾的
> alignment gap 池**；**128KB 垫片与素材 memcpy 已移除**（gap 修复后
> A/B/C 对照 8/8 稳定，见 §4.3）。
>
> **一句话根因**：XIP 段尾有两个"页对齐 gap"（irom / drom 各一段），IDF 会把它们
> 加进 PSRAM heap；但这两段落在 XIP 的**只读/不可写页**里，堆一旦往那里写块头
> （第一次分配就会写）或遍历堆时读块头（`heap_caps_get_info` → `tlsf_walk_pool`），
> 就是 Load/Store access fault。字体分区 mmap/munmap、垫片、字体换版都只是改变
> "谁先碰到这块内存"的布局/时序因素，不是根因本身。
>
> 修复分两步（同一个提交 `a0bdea5`）：**把 gap 从 heap 里摘掉** + **字体改回
> mmap 常驻**（省 4.65MB PSRAM、开机少一次 4.65MB 拷贝）。

---

## 1. 它是什么，为什么开

### 1.1 配置

`sdkconfig.defaults`：

```ini
CONFIG_SPIRAM_XIP_FROM_PSRAM=y   # 会 select FETCH_INSTRUCTIONS + RODATA + FLASH_LOAD_TO_PSRAM
CONFIG_SPIRAM_SPEED_200M=y
CONFIG_SPIRAM_PRE_CONFIGURE_MEMORY_PROTECTION=y   # IDF 默认；gap 被加进 heap 的前提
```

- ⚠ IDF 6.1 里 `CONFIG_SPIRAM_FETCH_INSTRUCTIONS` / `CONFIG_SPIRAM_RODATA` 已是
  **无 prompt 的隐藏符号**（只能被 `SPIRAM_XIP_FROM_PSRAM` select）；以前把它们
  直接写进 `sdkconfig.defaults` 是**死配置**（实测启动后 PSRAM 只用了 2.5KB，
  `.text/.rodata` 一直没搬）。
- 启动日志（正常时）：

  ```
  I mmu_psram: .rodata xip on psram
  I mmu_psram: .text xip on psram
  I esp_psram: Adding pool of 13824K of PSRAM memory to heap allocator
  I esp_psram: Skipping 5K PSRAM irom alignment gap (reserved, never touched)
  I esp_psram: Skipping 2K PSRAM drom alignment gap (reserved, never touched)
  ```

  `Skipping ... gap` 两行是本地 fork 的补丁日志（见 §4.1）；**gap 大小随固件
  布局变化**（出问题的那版是 41K + 35K，当前是 5K + 2K），这正是它"换一版字体
  就复发"的原因。

- 映射：`.flash.text` 从 `0x40000020` 变成 **`0x50000020`（PSRAM）**，
  `.flash.rodata` → `0x50180120`；`.iram0.text` 反而从 104.5KB 涨到 111.6KB
  （XIP 支持相关代码进 IRAM）。XIP 段合计约 **2.39MB**
  （text 1,513,312 B + rodata 987,812 B）。

### 1.2 收益与代价

| 组合 | 列表快速滚动最差 | 说明 |
|---|---|---|
| 旧基线（Flash XIP + 内部绘制缓冲） | 24~30 fps | 用户历史实测 |
| **XIP + 内部绘制缓冲** | **40 fps** | 2026-11-16 实测 |
| **XIP + PSRAM 绘制缓冲** | **34 fps** | 省 83KB 内部 RAM，但更慢，最终不采用 |

- 0° 播放中 33~42fps，静止 56~62fps。
- 开机 `App started` 增加约 **95ms**（bootloader 把 `.text/.rodata` 拷进 PSRAM）。
- PSRAM 占用：XIP 段 2.39MB（常驻）；字体在 mmap 常驻方案下**不再占** 4.65MB。

---

## 2. 崩溃长什么样

XIP 打开后，**开机 2~10 秒内随机 panic**，与用户操作无关（放那里也崩）。
两代现场本质相同，只是最后碰 gap 的路径不同：

```
# 形态 A：PSRAM 里的代码/数据突然不可访问
Guru Meditation Error: Core 1 panic'ed (Load/Store access fault)
MEPC  0x5002xxxx   (minimp3 的 L3_imdct36 / mp3dec_decode_frame，PSRAM 代码)
MTVAL 0x501xxxxx   (.rodata 的 g_mdct_window 表等)
Core0 Saved PC: 0x500fa824 (LVGL wait_for_flushing)

# 形态 B：堆遍历踩到 gap 池
Core 1 panic'ed (Load access fault)  MEPC 0x50003fc0
  block_size at tlsf_block_functions.h:87 (tlsf_walk_pool_impl)
  MTVAL 0x502793b8 / 0x507d728c（PSRAM 堆起始附近）
```

特点：

- **Core1 先炸**（MP3/FLAC/SD 任务栈在 PSRAM），Core0 通常停在 LVGL 刷屏；
- 崩溃点随机（解码、读卡、写样本、`heap_caps_get_info` 都可能）；
- 不出现 panic 时也可能"画面卡住但日志继续刷"；
- 关掉 XIP 就不复现（但普通 flash 操作会命中 S31 的双核 cache 竞态，
  那是另一条线，见 `S31_FLASH_CACHE_RACE.md`）。

---

## 3. 根因（2026-11-20 定稿）

### 3.1 什么是 XIP 段尾的 alignment gap

`.text` / `.rodata` 段尾不是 64KB（MMU 页）对齐的。把整段映射进 PSRAM 时，
**最后一个页里从段尾到页尾的那一小段**就是 alignment gap：

```
... | .text 最后一部分 | gap (irom) | 64KB 页边界 |
... | .rodata 最后一部分 | gap (drom) | 64KB 页边界 |
```

IDF 在 `esp_psram_extram_add_to_heap_allocator()` 里（`CONFIG_SPIRAM_PRE_CONFIGURE_MEMORY_PROTECTION=y`）
会把这两段 gap **当作普通 PSRAM 内存加进 heap**：

```
I esp_psram: Adding pool of 41K of PSRAM memory gap generated due to end address alignment of irom...
I esp_psram: Adding pool of 35K of PSRAM memory gap generated due to end address alignment of drom...
```

IDF 源码自己的注释（`esp_psram.c`）说明：gap 必须配置正确的内存保护才能加进
heap；对 I/D 虚拟地址分离的目标，irom gap **不能加**，因为"该区域无法配置写权限"。
S31 属于 I/D 共享虚拟地址空间（`SOC_MMU_DI_VADDR_SHARED=1`，所以这个补丁分支会
编译到），IDF 据此认为 gap 可以加；但 XIP from PSRAM 下这些页实际是
**IROM/DROM 的只读（可执行）映射**——bootloader 建好 I/D 分离的 PMP 后，
`target_vaddr_start` 不再有写权限（`mmu_psram_flash_v2.c` 注释）。**这些 gap 页
没有可写语义**——但 IDF 仍然把它们挂进了堆。

### 3.2 为什么会炸

堆对这块内存有两类访问，都是致命的：

1. **写块头**：`malloc` 从一个 gap 区间切块时会写 `tlsf` 的块头/空闲链表指针。
   这片内存只读 → Store access fault。用户实测的现象就是"**首次分配到这块内存
   时不能写**"。
2. **读块头**：`heap_caps_get_info()` → `multi_heap_get_info_impl()` →
   `tlsf_walk_pool()` 会遍历每个池的所有块（读 `block->size`）。项目里
   `mem_trace.c` 每次 MEMTRACE 快照调 3 次 `heap_caps_get_info`，所以形态 B
   的崩点总在"某个 MEMTRACE 之后几秒"。

为什么以前看起来像"字体 mmap / 垫片 / 对齐分配"的问题：这些改动都会改变
**堆的布局、分配顺序和调用时机**，从而改变"第一次真正往 gap 页写/读"发生在
什么时候、会不会发生。固件布局一变（例如字体镜像 +394B），gap 的位置和大小
就变（41K/35K → 4K/2K），旧 workaround 就失效——这就是同一故障反复"复活"的
原因。

### 3.3 以前那些"有效方案"为什么有效、又不彻底

| 当时的做法 | 当时结论 | 实际解释 |
|---|---|---|
| 字体 mmap → 拷贝 PSRAM → munmap | "XIP 下不能保留 flash mmap" | 改变了堆布局/时序，让当时那版固件没踩到 gap；**不是 mmap 本身有罪** |
| 运行时 RGB 封面 + **128KB 垫片** | "首次分配的内存不能写，垫片占掉就好" | 垫片把最低的一段堆先占走，大分配被推离 XIP 段尾页；但 malloc 自己写块头仍可能落在 gap 上，所以字体换版后又崩 |
| 只占位、不写垫片 | "写满垫片会崩" | 当时归因于脏 cache 行写回；在 gap 根因下更可能是"写入又把访问落回敏感页"，未再单独复测 |
| "mmap 常驻必崩"（M1/M2a） | 字体不能 mmap 常驻 | 同样是 gap + 布局问题；gap 摘掉后 mmap 常驻稳定（§4.2） |
| `aligned_alloc` 崩、纯写稳、读 `.rodata` + 写交替崩 | 对齐分配路径有 bug | 对齐/普通 malloc、纯写/读写交替的差异都来自落点与访问模式（A2/A3/A13），不是分配器 bug |

> 这一段是**误判史**，保留它是为了以后不要再被同样的"关掉 X 就好了"带偏：
> 每次只改一个变量时，堆布局也跟着变，对照组并不干净。
> 其中的**垫片与素材拷贝**已在 gap 修复后移除（§4.3），其余结论仍作为历史证据保留。

### 3.4 已排除的方向

- LVGL/PPA 绘制 PSRAM 图本身（实验 D）；
- cache line 非 64B 整倍（C）；
- 总 PSRAM 占用/碎片（7×64KB、384KB 常驻都稳）；
- flash 关 cache 窗口（XIP 下在 `spi_flash_disable_interrupts_caches_and_other_cpu`
  入口加的 `[F]` 插桩一次都没有打印）；
- 单纯的"分配动作"（分配后立刻 free 稳）。

> 完整实验矩阵（A/A2~A21、M1~M11 等）见
> `DEFAULT_COVER_RGB565_INVESTIGATION.md` §7；本文只保留与根因相关的结论。

---

## 4. 修复

### 4.1 fork `esp_psram`，跳过两个 gap 池

和 `components/spi_flash` 一样，把 IDF 的 `esp_psram` 整个组件复制到
`components/esp_psram/`（本地同名组件优先于 IDF 版），在
`system_layer/esp_psram.c` 的 `esp_psram_extram_add_to_heap_allocator()` 里
**不把两段 gap 加进 heap**（只打日志）：

```c
/* 原：ret = heap_caps_add_region_with_caps(byte_aligned_caps, gap_start, gap_end); */
ESP_EARLY_LOGI(TAG, "Skipping %dK PSRAM irom alignment gap (reserved, never touched)", ...);
```

- 两段 gap 一个字节都不写（连块头都不写），彻底从堆的视野里消失；
- 代价：浪费 5K+2K（当前布局；旧布局 41K+35K，约 76KB），可忽略；
- 启动日志对照（以出问题那版 41K/35K 为例，当前是 5K/2K）：

  ```
  - Adding pool of 41K of PSRAM memory gap generated due to end address alignment of irom...
  - Adding pool of 35K ... drom...
  + Skipping 41K PSRAM irom alignment gap (reserved, never touched)
  + Skipping 35K PSRAM drom alignment gap (reserved, never touched)
  ```

> ⚠ 这是**自定义 IDF 组件副本**：升级/重装 IDF 后本地副本仍生效，但上游若改了
> `esp_psram.c` 需要手动同步其余部分（只保留本补丁差异）。

### 4.2 字体改回 flash mmap 常驻

gap 摘掉后，重新做对照：`font_npf.c` 的 `FONT_NPF_MMAP_RESIDENT 1`
（mmap 之后不拷贝、不 munmap，`s_base` 直接指向 flash 映射）：

- monkey test 3 轮 + 连续切歌（含缺字曲目）/滑动/设置页：**稳定**；
- 依据：S31 的 MMU 有 **512 个 64KB 页**，XIP 约 38 页 + font 72 页远未用满；
- 收益：省 **4.65MB PSRAM**、开机少一次 4.65MB memcpy（约 **167ms**）、
  字形直接从 flash cache 读（一屏中文约 10~20KB 字形数据）；
- `FONT_NPF_MMAP_RESIDENT 0` 保留为回退（旧的"mmap → 拷贝 PSRAM → munmap"方案）。

**为什么现在敢开 mmap 常驻**：旧结论"M1/M2a mmap 常驻必崩"的根因是 gap 池，
不是 mmap。mmap 常驻时 flash 写会 flush/关外部 cache（XIP 下另一核访问 PSRAM
有理论风险）；若将来出现"拖音量/切配置槽位时 Core1 崩"，先改回 0 复测。

### 4.3 默认封面：垫片与素材 memcpy 已移除（2026-11-20 收尾实验）

2026-11-17 的启动顺序原本是：**128KB 垫片 → RGB 封面预生成（素材先 memcpy
到 PSRAM 副本）→ font mmap**。gap 根因修掉后，用两个临时 quickconfig 做对照
（每次开机都跑 monkey 3 轮，判据 grep `Guru Meditation|panic'ed`）：

| 组 | 128KB 垫片 | 素材先 memcpy | 结果 |
|---|---|---|---|
| A | 关 | 开 | 5/5 稳 |
| B | 开 | 关 | 5/5 稳 |
| C | **关** | **关** | **8/8 稳** |

结论：两者都不再需要，已正式移除——

- `main.c` 不再分配垫片（`s_psram_pad` 删除），启动顺序只剩
  `default_cover_img()` → `system_font_init()`；
- `default_cover_rgb.c` 直接从 `.rodata` 读索引素材展开，不再申请 52KB 副本；
- 收益：PSRAM 少占 128KB；生成时间 13.75ms → **12.97ms**（少一次 memcpy）；
- 保留的约束：仍然用**普通 malloc + 手动 64B 对齐**（2026-11-17 的历史结论，
  gap 修复后未回头对照 `aligned_alloc`，没必要为省几行代码冒险）。

> 也就是说：§3.3 里"垫片 / 素材拷贝"这两条 workaround 已经完成使命，现在
> 只是误判史的一部分。

### 4.4 验证（2026-11-20，S31 真机）

- 启动日志：`Skipping 5K PSRAM irom ...` / `Skipping 2K ... drom ...`，
  不再出现 `Adding pool of ... gap`；
- 连续切 4 首含 `〜`/`♫`/`⭐`/`ä` 的曲目（每次切歌触发 MEMTRACE 的
  `heap_caps_get_info` 三次 walk + 封面硬件解码），反复滑动四个 tab、
  进出设置页、控制中心：**无 Guru Meditation**；
- 字体渲染同时确认 GMP1 替换规则生效（`〜→～`、`⭐→★`、`♫→♬`、`ä→□`）；
- `App started` 约 2.2s（2026-11-20 实测 2.23s）。

---

## 5. 当前状态与数字（2026-11-20）

| 项 | 值 |
|---|---|
| XIP | `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`，PSRAM 200MHz |
| XIP 段 | 约 2.39MB（text 1.51MB + rodata 0.99MB） |
| 字体 | flash mmap 常驻（`FONT_NPF_MMAP_RESIDENT 1`），72 页 MMU |
| gap 池 | 跳过（当前 5K + 2K；不写任何字节） |
| 默认封面 | 索引色存储 + 运行时 RGB565（423,232B PSRAM，生成约 13ms；**无垫片、无素材拷贝**） |
| 绘制缓冲 | 内部 DMA RAM（40fps；PSRAM 缓冲 34fps 不采用） |
| 开机 | `App started` 约 2.2s |
| 列表滚动 | 最差 40fps，静止 56~62fps |

---

## 6. 解决时间线（按 git 提交）

> 以下提交都在 `master`；时间取自 `git log --format=%ad`。

| 日期 | 提交 | 事件 |
|---|---|---|
| 2026-10-16 | `94f9b69` | 迁移 ESP-IDF 5.5.5 → 6.1（S31 真机逐项验证）——XIP 的隐藏符号、S31/P4 系 PMP/cache 行为都来自这个版本 |
| 2026-11-13 | `5e7e92f` | 移植到 ESP32-S31（FakePodNano Pro V1） |
| 2026-11-14 | `43d09c3` | 修复 S31 flash cache 竞态（fork `components/spi_flash`）——与 XIP 无关的另一条稳定性线 |
| 2026-11-14 | `f590878` | 字体改回位图 NPF1 外置全字库（mmap font 分区）——后面的 font mmap 故事前提 |
| **2026-11-16** | **`d7d6fb0`** | **启用 XIP from PSRAM**：列表滚动 24~30 → 40fps。**同时出现"开机 2~10 秒随机 Core1 access fault"**；当天把 font 改成"mmap → 拷贝 PSRAM → munmap"后稳定 → **误判 1：以为 XIP 下不能保留 font mmap**（暂定方案，PSRAM +4.65MB、开机 +167ms） |
| 2026-11-16 | `09dffb6` | 默认旋转改 0°（XIP 后 0° 已够快，省掉每块 PPA 旋转）——XIP 的顺带收益 |
| 2026-11-17 | `d8e941e` | 分区第七次重排 + 默认封面去 423KB RGB565 素材（索引色，release 省 423KB）；运行时展开 RGB565 的实验代码保留但默认关闭 |
| **2026-11-17** | **`b9a8283`** | 启用「索引色存储 + RGB 渲染 + **128KB 垫片**」：运行时生成 423KB 封面时**再次随机崩溃**；通过调整调用顺序定位到"**首次分配到的内存不能写**"，发现 128KB 垫片（只占位不写）能稳住 → **误判 2：以为是对齐分配/堆起始地址问题**（垫片 + malloc 手动对齐 + 素材先拷贝） |
| **2026-11-20** | **`a0bdea5`** | 字体格式重构（GMP1 缺字替换段，镜像 +394B）后**又崩**；推断"垫片分配时 malloc 也会写块头"，于是 **fork `esp_psram`、手动把 XIP 段尾两个 alignment gap 从 heap 摘掉**；**根因坐实后字体改回 mmap 常驻**（省 4.65MB / 167ms）。文档同步 `NPF_FONT.md` §3.3/§10、本文 §4.1/§4.2 |
| **2026-11-20** | **本次提交** | 收尾对照：去掉 128KB 垫片与素材 memcpy。A（无垫片）5/5、B（无拷贝）5/5、C（两者都去掉）**8/8**，每轮都含 monkey 3 轮；两个 workaround 正式移除（§4.3） |

同一提交 `a0bdea5` 里的两份调查记录也值得对照：

- `DEFAULT_COVER_RGB565_INVESTIGATION.md` §7（2026-11-17）：A/B 实验矩阵、垫片扫描、
  "PSRAM 堆起始页紧邻 XIP 段尾"的观察；
- 同文件 §9（2026-11-20）：gap 池坐实与修复。

---

## 7. 回退与维护

- **回退 XIP**：删掉 `sdkconfig.defaults` 里的 `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`
  （或改 n），`idfc build` 自动重配；字体回到普通 mmap 路径（`FONT_NPF_MMAP_RESIDENT`
  只在 XIP 构建下有意义）。
- **回退字体**：`font_npf.c` 的 `FONT_NPF_MMAP_RESIDENT` 改 0 → mmap/拷贝/munmap。
- **回退 gap 补丁**：把 `components/esp_psram` 换回 IDF 原版；**不建议**（会重新引入
  随机 access fault）。
- **升级 IDF**：`components/esp_psram` 是整组件副本，需按当前 IDF 版本重新复制
  并重打 `Skipping ... gap` 补丁（只保留这一处差异）。
- **换字体镜像**：gap 大小会随镜像布局变化，但既然 heap 不再碰 gap，换字体不再
  触发这个问题；仍建议换版后跑一遍 monkey + 连续切歌。

---

## 8. 还没验证 / 开放问题

1. **mmap 常驻 + flash 写窗口**：XIP 下写 NVS 会 flush/关外部 cache，另一核访问
   PSRAM 的理论风险仍在（`FLASH_WRITE_VS_PSRAM.md` 的纪律仍要遵守）；目前
   拖音量/切槽位/关机保存实测稳定，但属于"没炸不等于没风险"。
2. **release 构建**：配置同样带 XIP，未单独跑长时间压测。
3. **90° PPA 旋转路径**的帧率未复测（当前 NVS 旋转 0°）。
4. **gap 的硬件层机制**（PMP 条目、页属性、I/D 别名）只在 IDF 源码注释层面
   对齐，未 dump PMP/MMU 配置逐页验证；如果将来 IDF 修了这个 bug，可以回来
   删掉 fork。

> 原第 1 条"垫片 / 素材 memcpy 是否还需要"已在 §4.3 用 A/B/C 对照解决
> （C 组 8/8 稳定），两个 workaround 已移除。

---

## 附：相关文档

- `DEFAULT_COVER_RGB565_INVESTIGATION.md`：封面/垫片调查全过程（§7 实验矩阵、§9 gap 坐实）。
- `NPF_FONT.md` §3.3 / §10：NPF1 镜像、GMP1 替换规则、字体换版记录。
- `FONT_FLASH.md` / `FULL_FIRMWARE.md`：字体烧录与全量固件。
- `S31_FLASH_CACHE_RACE.md`：S31 flash cache 竞态（另一条稳定性线）。
- `FLASH_WRITE_VS_PSRAM.md` / `PSRAM_TASK_STACK.md`：XIP 下写 flash / PSRAM 栈的纪律。
- `PSRAM_DRAW_BUF_EXPERIMENT.md` §9.6/§9.7：绘制缓冲放 PSRAM 的帧率对照。
