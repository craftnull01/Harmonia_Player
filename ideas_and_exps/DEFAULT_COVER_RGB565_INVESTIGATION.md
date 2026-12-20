# 默认封面 RGB565 运行时生成：变更报告与 XIP 故障调查（2026-11-17）

> **状态（回合结束时）**：根因已缩小到 **`heap_caps_aligned_alloc(64, 423232)`
> 在开机早期（约 2.8s 及之前）常驻分配** 这一条路径；普通 `heap_caps_malloc`
> 同样大小、64KB/384KB 的 aligned 分配、末尾 7×64KB 分块、以及延迟到 +1s/+3s/+5s
> 的 aligned 分配都**不崩**。当前源码已回退到“默认封面直接用索引色素材”
> （不发生产时分配），实验代码保留在文档与历史提交里，下一步见 §7。

---

## 1. 变更清单（封面加载路径）

| 文件 | 变更 |
|---|---|
| `main/core/image/default_cover_flash.c` | **删除**（423,200 B RGB565 常量数组，release 专用） |
| `main/core/image/default_cover.c` | 不改（2bit 索引色素材，约 52KB） |
| `main/core/image/default_cover.h` | 去掉 `UI_COVER_FLASH` 二选一；`DEFAULT_COVER_IMG` 现为 `&default_cover`；声明实验函数 `default_cover_img()` |
| `main/core/image/default_cover_rgb.c` | **新增（实验，未启用）**：首次调用时 `heap_caps_aligned_alloc(64, 423232, SPIRAM)` + I2→RGB565 展开 |
| `main/CMakeLists.txt` | 加 `default_cover_rgb.c`；删除 `default_cover_flash.c` 条件编译 |
| `main/Kconfig.projbuild` | 删除 `UI_COVER_FLASH` 选项 |
| `sdkconfig.defaults*` / `role.inner` | 删除 `CONFIG_UI_COVER_FLASH` 相关行 |
| `main/ui/boot_flow.c` | 仅注释更新 |
| `AGENTS.md` / `README.md` / `BUILD_CONFIG.md` / `INNER_WORLD.md` / `idfc_buildconfig.json` | 同步“默认封面不再有 debug/release 格式差异” |

调用点不变（`lv_img_set_src(x, DEFAULT_COVER_IMG)`）：
`boot_flow.c:209`（开机封面，约 1.47s）、`now_playing.c:220`（无封面回退）、
`now_playing.c:733`（播放页创建，约 2.2s）。

## 2. 前后行为

| | 旧 debug | 旧 release | 实验版 |
|---|---|---|---|
| Flash 素材 | 索引色 52,916 B | RGB565 423,200 B | 索引色 52,916 B |
| 显示格式 | I2（查调色板） | RGB565 | RGB565（运行时，PSRAM） |
| 运行时 PSRAM | 0 | 0 | 423,232 B 常驻 |
| 生成耗时 | — | — | 12.8 ms（开机） / 63 ms（+1s 定时器） |
| 固件大小 | 2,663,952 B | 2,981,520 B | release 2,612,064 B（省 369,456 B） |

生成内容已验证：PC 端用同一 I2 算法展开，与已删除的 RGB565 素材逐像素比较，
**211,600 像素 0 差异**——画质不是问题。

## 3. 崩溃现场

XIP 开启时（`CONFIG_SPIRAM_XIP_FROM_PSRAM=y`）：

```
Guru Meditation Error: Core 1 panic'ed (Load/Store access fault)
MEPC : minimp3 L3_huffman / mp3d_synth / ROM memcpy / sdmmc / cover_decode_hw
MTVAL: 0x501cxxxx（.rodata）或 0x5082xxxx~0x5087xxxx（PSRAM 栈/堆）
Core0 Saved PC: LVGL wait_for_flushing
```

用户还观察到一次“画面卡住但日志继续刷”。崩溃时间 2.5~6.3s，随机落点。

## 4. 实验矩阵（debug，COM11，每次 6~12 次开机）

| 实验 | 做法 | 结果 |
|---|---|---|
| A 基线 | 旧封面代码，无运行时分配 | 0/6（另 60s 稳定） |
| 对照 | 新代码，**完全不分配** | **0/12** |
| B | 开机封面生成 423KB+填充 | 几乎每次崩（5+/5） |
| C | 分配按 64B 取整 423,232+填充 | 6 次开机 6 次 panic |
| D | 生成但 UI 仍用索引图 | 8 panic / 7 次启动 → 排除“LVGL 绘制 PSRAM 图” |
| E | 只分配不填充（+1.47s） | 2/6 |
| G | 只分配不填充（+0.7s） | 3/6 |
| J | 只分配不填充（app_main 末尾 ~2.8s） | 5/7 |
| L | 2.8s 分配后**立即 free** | **0/6** |
| K | 只分配，+5s（实际 7.8s） | **0/6** |
| M | 分配+填充，+3s（实际 5.9s） | **0/6** |
| M1 | 分配+填充，+1s（实际 3.9s） | **0/6** |
| N | 64KB aligned 常驻（2.8s） | **0/6** |
| O | 7×64KB（共 448KB）常驻（2.8s） | **0/6** |
| P | 384KB aligned 常驻（2.8s） | **0/6** |
| Q | **普通 `heap_caps_malloc(423232)`** 常驻（2.8s） | **0/6** |
| R | aligned 423232 + `heap_caps_check_integrity_all(true)` | **未完成**（回合被取消） |

关键结论：

1. **分配时机是硬条件**：2.8s 及之前常驻分配 → 崩；+1s（3.9s）之后 → 不崩。
2. **不是总量**：7×64KB（448KB）稳定，单块 384KB 稳定。
3. **不是普通 malloc**：同大小 `heap_caps_malloc` 稳定。
4. **不是 LVGL/PPA**（实验 D）、不是 cache line 非整倍（C）、不是地址/8MB 边界
   （Q/P 地址相近且稳定）。
5. **不是 flash 关 cache**：XIP 下在 `spi_flash_disable_interrupts_caches_and_other_cpu`
   入口加的 `[F]` 标记**一次都没有打印**（说明 XIP 下 flash 操作不走关 cache 路径）；
   关 XIP 后立刻打印 `[F0]` 并出现已知的 S31 `Cache error`（IDFGH-18107 那类），
   与本次 access fault 不是同一现象，no-XIP 对照无效。

## 5. 目前的怀疑对象

按可能性排序：

1. **`heap_caps_aligned_alloc(64, 423232)` 的大块 aligned 分配路径**
   （`multi_heap_aligned_alloc`）在 XIP/PSRAM 下写坏了堆元数据或邻接块：
   - 同样大小普通 malloc 稳定；384KB aligned 稳定；423KB aligned 崩；
   - 分配后紧接的 `now_playing`/LVGL 后续分配可能踩到被写坏的元数据；
   - 2.8s 之后没有后续分配（或已稳定）时不发作 → 与“延迟到 +3s 稳定”吻合。
2. aligned 分配大小阈值在 384KB~423KB 之间（可能与 `multi_heap` 块切分/对齐
   填充的整数溢出有关）。
3. XIP 只是放大条件（PSRAM 代码/栈 + 大数据量），根因在堆实现，不在 XIP 本身。

## 6. 已排除

- LVGL/PPA 绘制 PSRAM RGB565 图（D）；
- cache line 非 64B 整倍（C）；
- 总 PSRAM 占用/碎片（O、P、Q）；
- 地址落在 8MB 以上（Q/P 稳定；崩溃地址有 0x501c 的 .rodata）；
- flash 缓存关闭窗口（XIP 下标记从未触发）；
- 纯“分配动作本身”（L 分配后立刻释放稳定）；
- 字体 flash mmap 重叠（font mmap VA=0x40000000，与 XIP 的 0x5000_0020 起无关）。

## 7. 2026-11-17 深夜追加：A/B 对照与最小复现（结论已定）

> 上一轮停在实验 R（被取消）。本轮用 `idfc monitor --timeout` 自动复位逐个
> 开机统计（每组 6~8 次；判据 grep `Guru Meditation|panic'ed`），并加了
> **monkey test**（虚拟 indev 自动左滑→右滑→下拉通知栏→上推收回，3 轮）模拟
> 用户操作。所有实验固件都在 `app_main` 末尾或 `cover_load_task` 开头插同一
> 段诊断代码，跑完即删（见 §8）。

### 7.1 实验矩阵（本轮，debug / COM3）

| 组 | 位置 | 分配方式 | 循环访问模式 | 结果 |
|---|---|---|---|---|
| A | cover_load 任务（~2.2s） | aligned_alloc(64) | 逐像素展开（读 52KB .rodata + 写 PSRAM） | 崩（复现历史现场） |
| A2 | cover_load 任务（~2.2s） | malloc + 手动 64B 对齐 | memset 0x5A（纯写 PSRAM） | **6/6 稳** |
| A3 | cover_load 任务（~2.2s） | malloc + 手动 64B 对齐 | 逐像素展开（读 52KB .rodata） | **6/6 崩** |
| A4 | 同 A3 + 每 46 行 vTaskDelay(1) | malloc + 手动对齐 | 同上（分块让出） | **6/6 崩**（分块无效） |
| A5 | cover_load 任务（~2.2s） | malloc + 手动对齐 | 纯算术像素（不读 .rodata）+ 写 PSRAM | **6/6 稳** |
| A6 | cover_load 任务（~2.2s） | malloc + 手动对齐 | 读 **4KB** .rodata 表 + 写 PSRAM | **6/6 稳** |
| A7 | cover_load 任务（~2.2s） | malloc + 手动对齐 | 读 **52KB** .rodata 表 + 写 PSRAM | **5/6 崩** |
| A8 | app_main 末尾（~2.8s） | malloc + 手动对齐 | 同 A7（读 52KB .rodata） | **6/6 崩** |
| A9 | app_main 末尾（~2.8s） | malloc + 手动对齐 | memcpy 52KB 表→PSRAM 副本，再读副本 + 写 PSRAM（**有 monkey test**） | **8/8 稳** |
| A10 | app_main 末尾（~2.8s） | malloc + 手动对齐 | 真实 `default_cover_img()`（memcpy 副本 + 逐像素展开，**有 monkey test**） | **8/8 稳** |
| 真实 | boot_splash（~1.4s） | malloc + 手动对齐 | 真实 `default_cover_img()`（memcpy 副本 + 逐像素展开，**有 monkey test**） | **8/8 崩** |
| E1 | font **不开 mmap**（`esp_partition_read` 直读 PSRAM）+ boot_splash(1.4s) 生成 | malloc + 手动对齐 | 真实 `default_cover_img()` | **8/8 稳** |
| E2a | font **mmap 常驻**（拷 PSRAM 后不 munmap）+ boot_splash(1.4s) 生成 | malloc + 手动对齐 | 真实 `default_cover_img()` | **8/8 崩** |
| A11 | font mmap + boot_splash 前（1.09s）生成 | malloc + 手动对齐 | 索引色渲染 | 崩 |
| A12 | font **无 mmap** + boot_splash 前（1.4s）生成 | malloc + 手动对齐 | **RGB 渲染** | **8/8 崩** |
| RGB-无mmap | font **无 mmap** + mmap 前（1.09s）生成 | malloc + 手动对齐 | **RGB 渲染** | **7/8 崩** |
| A13 | 同 RGB-无mmap，但缓冲改用 cover_jpeg 同款 `aligned_alloc(64,430592)` | aligned_alloc | RGB 渲染 | **6/8 崩**（分配方式不是根因） |
| A14 | 无 mmap + 1.09s 生成 + **索引色**渲染 | aligned_alloc | 索引色 | **8/8 崩** |
| A15 | 无 mmap + **512KB 垫片** + 1.09s 生成 + 索引色 | aligned_alloc | 索引色 | **8/8 稳** |
| A16 | 无 mmap + **128KB 垫片** + 生成 | aligned_alloc | 索引色 | 前 3 次稳（后 3 次未抓到启动日志，待复测） |
| A17 | 无 mmap + 无垫片 + 生成 + 打印缓冲地址与 XIP 边界 | aligned_alloc | 索引色 | **4/4 稳**（仅因引用额外链接符号，布局微变） |
| A18 | 无 mmap + 生成 + `vTaskDelay(10)`（模拟 A17 打印延迟） | aligned_alloc | 索引色 | **崩**（延时无效） |
| A20 | 无 mmap + 无垫片 + 生成 + 只打印缓冲地址 | aligned_alloc | 索引色 | **崩**；打印地址 `0x502809c0`（与 A17 相同） |
| A21 | **font 保持 mmap** + **512KB 垫片** + 1.09s 生成 | aligned_alloc | 索引色 | **8/8 稳**（mmap 不是独立根因） |
| M1 | font **mmap 常驻** + 无垫片 + 生成 + RGB + monkey | malloc | RGB 渲染 | **崩**（开机即崩） |
| M2 | font **mmap 常驻** + 512KB 垫片 + 生成 + RGB + monkey | malloc | RGB 渲染 | **崩** |
| M2a | font **mmap 常驻** + 512KB 垫片 + 生成 + **索引色** + monkey | malloc | 索引色 | **崩**（mp3d_synth 读 .rodata） |
| M3 | 字体**拷贝** + **512KB 垫片** + 生成 + RGB + monkey | malloc | RGB 渲染 | **8/8 稳** |
| M4 | 字体拷贝 + **256KB** 垫片 + 生成 + RGB + monkey | malloc | RGB 渲染 | **8/8 稳** |
| M5 | 字体拷贝 + **192KB** 垫片 + 生成 + RGB + monkey | malloc | RGB 渲染 | **8/8 稳** |
| M5b | 字体拷贝 + 192KB 垫片 + **不加载 JPEG 封面** + RGB + monkey | malloc | RGB 渲染 | **8/8 稳** |
| M6 | 字体拷贝 + **128KB** 垫片 + 生成 + RGB + monkey | malloc | RGB 渲染 | **8/8 稳** |
| M7 | 字体拷贝 + **64KB** 垫片 + 生成 + RGB + monkey | malloc | RGB 渲染 | **8/8 稳** |
| M8 | 字体拷贝 + **32KB** 垫片 + 生成 + RGB + monkey | malloc | RGB 渲染 | **8/8 稳** |
| M10 | 字体拷贝 + **垫片 0** + 生成 + RGB + monkey | malloc | RGB 渲染 | **崩** |
| M11 | 字体拷贝 + 128KB 垫片 + **写入垫片 128KB** + monkey | malloc | RGB 渲染 | **崩**（写完后 1.7s） |

### 7.2 结论（与旧假设不同）

1. **不是 aligned 分配路径的 bug**：改 malloc + 手动对齐后，逐像素展开照样崩
   （A3/A4）；而 memset（A2）、纯算术写（A5）都稳。
2. **不是线程安全**：A 组 `default_cover_img()` 只被调用一次（其他调用点仍用
   索引色宏），不存在并发状态竞争；崩溃现场始终是 Core1 代码读 `.rodata`。
3. **触发条件 = 开机早期"密集交替读 XIP `.rodata` + 写 PSRAM"**：
   - 读数 4KB（A6，全命中 cache）稳，52KB（A7，跨大量 cache 行）崩；
   - 纯写 423KB（A2/A5）稳 → 单写 PSRAM 没问题；
   - 分块让出（A4）没用 → 不是连续独占 CPU 的窗口问题。
   崩溃现场固定：`Core1 panic'ed (Load/Store access fault)`，MEPC 在
   `mp3d_synth`（PSRAM 代码），MTVAL 0x501c1c00 等落在 XIP `.rodata`
   （mp3d 的 window 表），Core0 在 LVGL `wait_for_flushing`。
4. **位置关键**：同一份真实生成，1.4s（boot_splash）8/8 崩，2.8s（app_main
   末尾）8/8 稳。
5. **⭐ 根因（E1/E2a 定位）：font 分区的 flash mmap 与 XIP-from-PSRAM 冲突。**
   - font 用 `esp_partition_mmap`（建立 72 页 flash 映射）后，无论**常驻**
     （E2a）还是**随即 munmap**（真实组），都会在 MMU 页表 / cache 层面干扰
     XIP 的 PSRAM 映射；**完全不建立 mmap**（E1，改 `esp_partition_read`
     直读 PSRAM）后，同一份 1.4s 生成 8/8 稳定。
   - 干扰后 XIP `.rodata` 的 cache 行暂时仍命中（所以不会立刻崩）；大量 PSRAM
     写（423KB）把这些行驱逐后，重填需经 MMU，映射已不可用 → access fault。
     这同时解释了：4KB 读数不崩（行不跨出 cache）、52KB 崩（大量行被驱逐）、
     纯写不崩（没有需要重填的 `.rodata` 行）、1.4s 崩而 2.8s 稳（1.4s 时
     munmap 刚清空 cache，2.8s 时关键行已重新缓存且写入量不足以驱逐）。
   - 这与 `XIP_FROM_PSRAM.md` §3「XIP 下不要保留 flash mmap」是同一类问题，
     只是这里证明：**即使 munmap 了，建立过 mmap 也会留下后续可被触发的
     映射/缓存破坏**——彻底的做法是根本不用 partition mmap。
6. **⭐ 代码级机制（2026-11-17 深夜查 IDF 6.1 源码）**：
   `esp_mmu_map()` / `esp_mmu_unmap()` 在改 MMU 页表前都会调用
   `s_stop_cache()` → `spi_flash_disable_interrupts_caches_and_other_cpu()`
   （`components/esp_mm/esp_mmu_map.c` L421-501、L731-741），源码注释写明
   **"after this function, involved code and data should be placed in
   internal RAM"**。而 XIP-from-PSRAM 下 `.text`/`.rodata` 就在 PSRAM（外部
   内存），所以**关闭外部 cache 的窗口内任何 PSRAM 取指/读数都是非法的**
   （硬件报 Load/Store access fault，MCAUSE=5/7，MTVAL 落在 XIP `.rodata`）。
   font 的 `esp_partition_mmap`/`munmap` 正是走这条路径：
   - 建立 mmap（`s_do_mapping`）与解除（`s_do_unmapping`）都会停 cache；
   - mmap 常驻时（E2a）每次 flash 写还会走 `spi_flash_check_and_flush_cache`
     （`flash_mmap.c` L634）做 `cache_sync()` 全量写回 + 页 invalidate——
     同样会动 PSRAM 的 cache 状态。
   `task_psram.h` 的注释也印证：分区 mmap/munmap 会先关外部缓存，此时 PSRAM
   不可访问（栈在 PSRAM 会命中 `s_task_stack_is_sane_when_cache_frozen()`
   断言）。
   **未决细节**：munmap 在 ~1.3s、mp3 解码 fault 在 ~2.5s，不是窗口内立即崩，
   说明 fault 是"窗口后 XIP `.rodata` 的 cache 行/映射状态被破坏、后续重填
   失败"。确切的重填失败路径（MMU 页表被改？cache 行回写竞态？）还需要在
   `s_stop_cache`/`s_start_cache` 处插桩（ROM printf 记录核/时间/调用点）并
   dump XIP 页表才能坐实。
7. **RGB 渲染本身也不稳定**：A12 / RGB-无mmap 说明——即使完全不用 font mmap、
   生成在 mmap 前，只要"正在播放"页渲染 423KB PSRAM RGB565 图（PPA 混合每帧
   读大图），仍会崩。产品里真实封面（JPEG 解码的 430KB 图）渲染稳定，两者
   差异在于**生成时机/缓冲来源/持续负载**，同属"PSRAM 大量访问与 XIP 取指
   竞争"这一类问题，尚未找到稳定的 RGB 默认封面组合。
8. **⭐ 决定性变量是"生成缓冲的落点"（而非 mmap）**：
   - A21（**mmap 保持** + 512KB 垫片 + 1.09s 生成）**8/8 稳** → mmap 不是
     独立根因，只要把缓冲推离堆起始就稳；
   - A20 打印出崩溃版的缓冲地址 **0x502809c0**：PSRAM 堆起始约 0x50280000，
     XIP `.rodata` 结束于 0x50276180 —— 缓冲就落在紧贴 XIP 段尾的第一个
     64KB 页内；A15/A21 用垫片后缓冲落在 0x5030xxxx 之后，稳定；
   - A17 与 A20 **地址相同（0x502809c0）**，仅因多引用几个链接符号
     （`_rodata_reserved_*` / `_instruction_reserved_*`，布局微变）就从崩变稳
     —— 说明该区域是"临界区"，对固件布局/PSRAM 页的微小变化极敏感；
   - A18（vTaskDelay(10)）无效 → 不是"脏 cache 行写回窗口"；
   - 在 `spi_flash_disable_interrupts_caches_and_other_cpu` 加 `[CD]` 插桩后，
     **崩溃前一次都没打印** → 崩溃路径上没有"关外部 cache 窗口"，否定
     §7.2-6 的机制假设。
   结论方向：**PSRAM 堆起始页（紧邻 XIP `.text/.rodata` 段尾）与 XIP 映射/
   缓存边界的交互问题**。最终坐实需要 dump PSRAM 的 MMU/PMA 配置与 XIP 段
   尾页的映射（在崩溃前后对比），或在 IDF 的 PSRAM 初始化/`esp_psram` 侧
   加校验（例如将 XIP 段尾对齐 gap 从堆中排除、或强制堆起始跳过 64KB）。
9. **⭐ 最终采用「垫片 + 索引色存储 + RGB 渲染 + 字体拷贝」**（M1~M11 扫描）：
   - **字体不能 mmap 常驻**（M1/M2/M2a）：操作时 UI 读字体走 flash 映射，
     与 XIP PSRAM 访问冲突，Core1 `mp3d_synth` 读 `.rodata` fault；
     必须保持"mmap → 拷贝 PSRAM → munmap"。
   - **垫片必需**：字体拷贝 + 垫片 0 崩（M10）；32/64/128/192/256/512KB
     全部 8/8 稳（M3~M8）。选 **128KB**（有余量）。
   - **垫片只能占位、不能写**（M11）：写满 128KB 后 monkey 操作 1.7s 崩。
   - 最终方案：索引色素材（52KB）存储 + 运行时生成 RGB565 渲染播放页默认
     封面 + 字体拷贝 + 128KB 垫片（只分配不写）。产品（无 monkey）8/8、
     monkey 版 8/8 稳（3 轮全部完成）。

### 7.3 最终方案（2026-11-17 深夜确定）

采用 **「索引色存储 + RGB 渲染 + 字体拷贝 + 128KB 垫片」**：

| 环节 | 做法 |
|---|---|
| flash 存储 | 只存 2bit 索引色素材（`default_cover.c`，约 52KB），release 省 423KB |
| 开机封面 | 索引色（`DEFAULT_COVER_IMG`） |
| 播放页默认封面 | 运行时生成 RGB565（`default_cover_img()`），LVGL 走快速 RGB 路径 |
| 生成时机 | `system_font_init()` 之前（font mmap 之前、垫片之后） |
| 字体 | `mmap → 拷贝 PSRAM → munmap`（保持原路径；**不能 mmap 常驻**） |
| 垫片 | 开机先 `heap_caps_malloc(128KB)` 占位、**绝不写入** |

验证：产品（无 monkey）8/8、monkey 版（3 轮）8/8 稳。

⚠ 不要的写法（都会崩）：
- `DEFAULT_COVER_IMG` 改成 `default_cover_img()`（boot_splash 1.4s 首次生成）；
- 播放页直接触发首次生成（A 组）；
- font 用 `esp_partition_read` 或 mmap 常驻（前者 +0.34s，后者操作时崩）；
- 不给垫片或把垫片写满（M10/M11）。

## 8. 当前代码状态

> **2026-11-20 更新（gap 根因修复后的收尾）**：§7.3 的「128KB 垫片 + 素材先
> memcpy」都是根因未坐实时的 workaround。gap 池被 `esp_psram` fork 跳过之后，
> 用 quickconfig 做了 A/B/C 对照（无垫片 5/5、无拷贝 5/5、两者都去掉 8/8，
> 每轮含 monkey 3 轮），**两者已正式移除**：`main.c` 不再分配垫片，
> `default_cover_rgb.c` 直接从 `.rodata` 展开。详见
> `XIP_FROM_PSRAM.md` §4.3（含实测数据）。

- `DEFAULT_COVER_IMG = &default_cover`（索引色，开机封面/兜底）；
- `now_playing.c` 默认封面用 `default_cover_img()`（RGB565）；
- `main.c`：`system_font_init()` 之前直接 `default_cover_img()` 预生成 RGB
  （**无垫片**；生成时机仍必须在 font 分区 mmap 之前）；
- `default_cover_rgb.c`：malloc + 手动 64B 对齐 + **直接读 `.rodata` 展开**
  （不再申请 52KB 素材副本）；
- `font_npf.c`：**flash mmap 常驻**（`FONT_NPF_MMAP_RESIDENT 1`；gap 修掉后
  §7.3 的"不能 mmap 常驻"已失效，旧的 mmap→拷贝→munmap 保留为宏=0 回退）；
- monkey test 为正式模块 `main/core/utils/monkey_test.c`（quickconfig
  `MONKEY_TEST`，默认关）。

> 本节以下内容是 2026-11-17 的原始记录（已过时，仅作历史对照）：
>
> - ~~`main.c`：先分配 128KB 垫片，再 `default_cover_img()`~~（已移除）；
> - ~~`default_cover_rgb.c`：素材 memcpy 到 PSRAM 副本后展开~~（已移除）；
> - ~~`font_npf.c`：mmap → 拷贝 PSRAM → munmap~~（已改为 mmap 常驻）。



## 9. 剩余未知（后续调查方向）

> **2026-11-20 收尾：第 2 条坐实，故障已彻底修复。**
> `esp_psram_extram_add_to_heap_allocator()` 确实把 XIP 段尾的页对齐 gap
> （`Adding pool of 41K ... irom` / `35K ... drom`）加进了 heap。font 分区
> `mmap/munmap` 动过 MMU 页表与外部 cache 后，这两段的映射可能失效；而
> `heap_caps_get_info()` → `multi_heap_get_info_impl()` → `tlsf_walk_pool()`
> 会遍历每个池的所有块（读 `block->size`），一读到 gap 池首块就
> `Load access fault`（实测 MEPC 在 `tlsf_block_functions.h:87`，
> `MTVAL = 0x5027_xxxx` 正是 irom gap）。`mem_trace.c` 的 MEMTRACE 每次快照
> 调 3 次 `heap_caps_get_info`，所以崩点总在某个 MEMTRACE 之后。
>
> 修复：把 `esp_psram` 组件 fork 到 `components/esp_psram/`（同
> `components/spi_flash` 的做法），**跳过这两个 gap 池**，heap 一个字节都不
> 往里面写（连块头都没有）。font 的 `mmap → 拷贝 → munmap` 路径保持不变。
> 详见 `XIP_FROM_PSRAM.md` §4.1。压测验证：连续切 4 首含 `〜/⭐/♫/ä` 的
> 曲目、频繁 MEMTRACE walk、反复滑动/进出设置页，无崩溃。
> 下面第 1/3/4/5 条不再是解锁可用的前置条件，留作硬件层纵深调查。

垫片方案解决了"可用性"，但硬件层的根因仍未坐实。下一步建议：

1. **dump PSRAM 的 MMU/PMA 配置**：在崩溃前后对比 XIP `.text/.rodata` 段尾页
   与 PSRAM 堆起始页的映射（只读属性、cache 属性、物理页号），确认是否存在
   "同一物理页被 XIP 与堆共享/重叠"或 PMA 属性不一致。
2. **XIP 段尾对齐 gap**：IDF 启动日志有 `Adding pool of 57K/58K (irom/drom
   尾部对齐 gap)`，确认这些 gap 是否被错误加入堆（写它等于写 XIP 页）。
3. **S31 的 PSRAM 控制器错误状态**：崩溃前是否有总线错误/超时寄存器置位
   （PSRAM 控制器或 cache 控制器的错误状态）。
4. **最小复现报 Espressif**：XIP-from-PSRAM + 开机早期分配 423KB 落在 PSRAM
   堆起始（紧贴 XIP 段尾）→ 多核访问时 Load/Store access fault；垫片
   （>=32KB）或把缓冲推远即可避免。附本文件 §4/§7 的实验矩阵。
5. **cache 属性实验**：把生成的 RGB 缓冲改成 `MALLOC_CAP_DMA` 或非缓存映射
   （如有 API），验证是否与"堆区可写缓存"属性相关——旧 release 的 RGB 素材
   在 `.rodata` 只读区时从未崩过，这是当前最可疑的差异。
