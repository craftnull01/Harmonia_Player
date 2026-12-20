# 里世界开启 ext BSS 的链接失败：根因、实测与可行改法

> **状态**：调查完成（2026-11-23），**方案 A 已实施、烧录并通过真机测试**（A2 fork
> `components/esp_system` + `components/esp_psram` heap 起点硬化，里世界已开 ext BSS）。
> 链接/布局/启动/功能全部通过；另外观察到 **WiFi 连接 3~5 s → <1 s、USB 传歌 ≈6 → ≈10 MB/s**
> （见 §4.1 A-6）。测试清单：`INNER_WORLD_EXT_BSS_TEST_CHECKLIST.md`。
>
> 相关：`MERGED_FIRMWARE.md`（表里世界二合一计划，§7.1/§7.1.1）、`XIP_FROM_PSRAM.md`（XIP 段布局与
> PSRAM 堆）、`INNER_WORLD.md`（里世界固件）、`RTC_BOOT_PARTITION.md`。
>
> 本文出现的所有数字都是**本机同一次调查里的实测值**（debug + player/inner 两套构建），
> 不是估算；行号/地址会随代码布局变化，重跑时以当时的报错为准。

---

## 0. 结论摘要

| 项 | 内容 |
|---|---|
| 现象 | 里世界（`role=inner`）打开 `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` 后**链接失败**：`ld.exe: sections.ld:1062 cannot move location counter backwards (from 501b81c0 to 501b4300)` |
| 根因 | IDF 6.1 的 `.ext_ram.dummy` 在 XIP from PSRAM 下假设"紧邻其前的地址就是 `_rodata_reserved_end`"，但里世界链接 WiFi 后 `.flash.rodata_noload` 非空（16,064 B 的 `wlog_debug/verbose` 字符串）正好插在两者之间 → 链接脚本要把位置计数器**往回**挪，ld 直接报错 |
| 与内存无关 | 不是 PSRAM/DMA 不够，而是纯链接期虚拟地址分配问题；PSRAM 余量 13.7 MB |
| 表世界为什么没事 | 表世界不链接 WiFi，`.flash.rodata_noload` **为空**，位置计数器恰好等于 `_rodata_reserved_end` → 不发生回退 |
| 合并固件 | **一定会踩**：单固件同时含 WiFi 与 BT，WiFi 的 noload 段必然存在 |
| 实测可用改法 | **A** 链接脚本单调化（+ 可选 `esp_psram` 硬化）：链接通过、ext BSS 落点正确、app 体积几乎不变（+1.2 KB）；**B** 把 `CONFIG_LOG_MAXIMUM_LEVEL` 提到 VERBOSE：链接通过、app +58.4 KB |
| 当前建议 | **方案 A 已实施**（A2 fork + `esp_psram` 硬化 + 里世界开 ext BSS）：里世界 `sram` 实测 +21,600 B、表世界回归无变化；功能项（WiFi 对时 / USB / NVS）待真机测试，清单见 `INNER_WORLD_EXT_BSS_TEST_CHECKLIST.md` |

---

## 1. 现象与复现

`role=inner`、`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` 时，编译全部通过，**链接**阶段失败：

```
[1770/1772] Linking CXX executable FakePodNanoNightPlayer.elf
FAILED: FakePodNanoNightPlayer.elf
riscv32-esp-elf-ld.exe:sections.ld:1062 cannot move location counter backwards
        (from 501b81c0 to 501b4300)
collect2.exe: error: ld returned 1 exit status
```

`sections.ld:1062` 就是 `.ext_ram.dummy` 里给 `.` 赋值的那一行（见 §2.1）。表世界同一份配置**链接正常**。

复现步骤（本次调查的实际做法，**不污染入库配置**）：

```powershell
# 临时 overlay：在 role.inner 之后强行打开 ext BSS
echo "CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y" > sdkconfig.test.extbss
idfc idfpy -B build_extbss_test `
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.debug;sdkconfig.role.inner;sdkconfig.test.extbss" `
  -D SDKCONFIG=build_extbss_test/sdkconfig build
# 用完删掉 sdkconfig.test.extbss 与 build_extbss_test/
```

---

## 2. 涉及的链接脚本（原文）

### 2.1 `components/esp_system/ld/ld.ext_ram.sections`（IDF 6.1）

```ld
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY || CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY
  /**
   * Dummy section to skip flash rodata sections in case `ext_ram_seg`
   * and `flash_rodata_seg` are on the same bus.
   */
  .ext_ram.dummy (NOLOAD) :
  {
    HIDDEN(_ext_ram_on_same_bus = ORIGIN(ext_ram_seg) == ORIGIN(flash_rodata_seg));
    . = _ext_ram_on_same_bus ? ORIGIN(ext_ram_seg) + (_rodata_reserved_end - _flash_rodata_dummy_start) : 0;
    . = ALIGN(_ext_ram_on_same_bus ? _esp_mmu_page_size : 0);
  } > ext_ram_seg

#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
  /* This section holds .ext_ram.bss data, and will be put in PSRAM */
  .ext_ram.bss (NOLOAD) :
  {
    _ext_ram_bss_start = ABSOLUTE(.);
    SECTION_MAPPINGS(extern_ram)      /* ← 各组件 linker.lf 里 "-> extern_ram" 的段 */
    ALIGNED_SYMBOL(4, _ext_ram_bss_end)
  } > ext_ram_seg
#endif
```

三条关键事实：

1. `.ext_ram.dummy` 的第一条赋值把 `.` **设为绝对值** `_rodata_reserved_end`（`_flash_rodata_dummy_start` 就是
   `ORIGIN(flash_rodata_seg)`，两者相减再加减 ORIGIN 等于直接用 `_rodata_reserved_end`）；
2. 第二条才 `ALIGN(_esp_mmu_page_size)`（S31 = 64 KB）——**报错的是第一条**，所以报错里的目标地址是
   "页内偏移不一定是 0"的 `_rodata_reserved_end`；
3. `.ext_ram.bss` 紧接在 dummy 之后，因此它最终落在"页对齐后的 dummy 末尾"。

### 2.2 为什么 XIP 下 `ext_ram_seg` 就是 `drom_seg`（`esp32s31/memory.ld.in`）

```ld
#if CONFIG_SPIRAM_XIP_FROM_PSRAM
  REGION_ALIAS("ext_ram_seg", drom_seg);
#else
  REGION_ALIAS("ext_ram_seg", extern_ram_seg);
#endif
```

本项目 `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`（`sdkconfig.defaults`），且 `CONFIG_SPIRAM_RODATA=y`，
所以 `drom_seg` 的 org 是 PSRAM 的 `0x50000020`，**ext BSS 与 `.flash.rodata` 共用同一块虚拟地址空间和段计数器**。
非 XIP 时 `extern_ram_seg` 是独立的 `0x50000000` 区域，两者互不相干，所以 IDF 里那条 "same bus" 注释就是为这种情况准备的。

### 2.3 `.flash.rodata_noload` 与 `_rodata_reserved_end`（`ld.flash.sections`）

```ld
  .flash.rodata_noload (NOLOAD) :
  {
    . = ALIGN(_esp_pmp_align_size);     /* S31: 0x80 */
    _rodata_reserved_end = .;           /* ← 注意：定义在 noload 内容的**开头** */
    SECTION_MAPPINGS(rodata_noload)     /* ← 内容排在这之后，位置计数器继续前进 */
  } > flash_rodata_seg
```

`.ext_ram.sections` 在 `sections.ld.in` 里排在 `ld.flash.sections` **之后**，所以两者之间正好夹着
`.flash.rodata_noload` 的全部内容。

### 2.4 谁往 `rodata_noload` 里塞东西（`esp_wifi/linker.lf`）

```lf
[scheme:wifi_default]
entries:
    ...
    if LOG_MAXIMUM_LEVEL <= 0: wifi_log_error -> rodata_noload
    else:                      wifi_log_error -> flash_rodata
    if LOG_MAXIMUM_LEVEL <= 1: wifi_log_warning -> rodata_noload
    ...
    if LOG_MAXIMUM_LEVEL <= 3: wifi_log_debug -> rodata_noload
    if LOG_MAXIMUM_LEVEL <= 4: wifi_log_verbose -> rodata_noload
```

`libesp_wifi.a` / `libnet80211.a` / `libpp.a` 是**预编译库**，里面的 `.rodata_wlog_*` 都在；项目
`CONFIG_LOG_MAXIMUM_LEVEL=3`（INFO）→ 比 INFO 高的 **debug/verbose 级 WiFi 日志字符串**被判成
"运行期用不到"→ 放进 `rodata_noload`。实测 **16,064 B**（`build/inner.debug` 的 map：

```
.flash.rodata_noload
                0x501a42e0     0x3ee0
                0x501a4300                        . = ALIGN (0x80)
                0x501a4300                        _rodata_reserved_end = .
 *(.rodata_wlog_debug .rodata_wlog_debug.*)
 .rodata_wlog_debug.15
                0x501a4300       0x18 .../libnet80211.a(ieee80211_output.o)
 ...
```

）。

---

## 3. 根因推导（含实测算术）

### 3.1 链接时的段计数器顺序（XIP 下全在 `drom_seg` / `0x5000002x` 起）

```
.flash.text            ← irom_seg（XIP 下与 drom 同址区间，两段互不干扰）
.flash_rodata_dummy    ← 占位，把 rodata 顶到页边界 +0x20
.flash.appdesc / .flash.rodata / .init_array / .eh_frame / .tdata / .tbss
.flash.rodata_noload   ← _rodata_reserved_end = 内容起点；内容占用 [起点, 起点+16,064)
.ext_ram.dummy         ← 想把 . 拉回 _rodata_reserved_end，再 ALIGN(64KB)
.ext_ram.bss           ← 搬进 PSRAM 的 BSS（WiFi 的 21,832 B）
```

**表世界**：noload 为空 → 进入 `.ext_ram.dummy` 时 `.` == `_rodata_reserved_end` → 第一条赋值是"原地不动" →
第二条 `ALIGN(64K)` 只能往前走 → 成功。

**里世界**：noload 有 16,064 B → 进入 `.ext_ram.dummy` 时 `.` = `_rodata_reserved_end + 16,064` →
第一条赋值要求 `.` = `_rodata_reserved_end` → **倒退** → ld 报错。

实测算术（本次失败的那次构建）：

```
_rodata_reserved_end = 0x501b4300      （比无 ext BSS 的 0x501a4300 高 64KB：
                                        ext BSS 让 .flash.text 涨了约 1KB，跨过页边界，
                                        .flash_rodata_dummy 因此多空一整页）
进入 .ext_ram.dummy 时 . = 0x501b81c0
0x501b81c0 − 0x501b4300 = 0x3EC0 = 16,064 = rodata_noload 的大小   ← 完全对上
```

**关键推论：只要 `rodata_noload` 非空就会失败，与它多大、是否跨页无关**——因为第一条赋值是"绝对回退"，
后面那条 `ALIGN(64K)` 即使能把 `.` 推到更后面也救不了（ld 在第一条就报错）。所以这不是"差几 KB 的余量问题"。

### 3.2 为什么合并固件一定会踩

合并后的单固件同时包含 WiFi 与 BT：
- WiFi 预编译库的 `wlog_debug/verbose` 段必然存在（除非改 `LOG_MAXIMUM_LEVEL`，见方案 B）；
- `rodata_noload` 只被 `esp_wifi/linker.lf` 使用（全 IDF 仅此一处），表世界现在"侥幸"没有内容。

即：**二合一的单固件只要开 ext BSS，就 100% 链接失败**；而 `MERGED_FIRMWARE.md` §4.1 的预算显示
合并后**不开 ext BSS 表世界只剩 −5 KB**，所以在合并前这一步必须解决，不能绕。

### 3.3 不是内存问题

- 失败发生在链接期地址分配，PSRAM 实测余量 `Adding pool of 13799K`；
- 里世界内部 RAM 余量 237 KB 级，本就不缺这 22 KB（见 `MERGED_FIRMWARE.md` §4.2）；
- 表世界已经验证 ext BSS 可用（`libbt.a` 24,948 B 搬走，内部 RAM +24.8 KB，真机稳定）。

---

## 4. 可行改法（含实测）

| 方案 | 做法 | 实测结果 | 代价 | 风险 | 适用 |
|---|---|---|---|---|---|
| **A 链接脚本修** | `.ext_ram.dummy` 第一条赋值改成"只增不减"（`MAX` / 三元判断）+（建议）`esp_psram` 用 `_ext_ram_bss_end` 绝对地址算 heap 起点 | ✅ 链接通过；ext BSS `0x501b0000` 0x5548；`.dram0.bss` 0x8970→0x3428；bin 只 +1,232 B（1,785,664 vs 1,784,432） | 1 行链接脚本（+ `esp_psram` 少量改动） | 需要 fork `esp_system`（1.17 MB）或改 IDF 本体；换机/升级要重打 | 合并固件的**最终态** |
| **B 抬高日志上限** | `CONFIG_LOG_MAXIMUM_LEVEL_VERBOSE=y`（choice 符号），让 `wlog_*` 全部进 `flash_rodata` | ✅ 链接通过；noload 变空；ext BSS `0x501b0000` 0x5548；`.dram0.bss` 同样 −21,832 | **app +58.4 KB**（1,784,432→1,844,272；text +20,352、rodata +33,028） | 只治 WiFi 这一个来源；依赖 IDF 的 wifi linker.lf 条件表；release 也必须设 | 合并前的**快速打通/兜底** |
| **C 里世界不开（现状）** | `sdkconfig.role.inner` 里 `# ... is not set` | ✅ 当前构建状态 | 里世界内部 RAM 少 21.8 KB | 无 | 双 app 阶段；合并固件**不可用**（预算为负） |
| **D 关 XIP** | `CONFIG_SPIRAM_XIP_FROM_PSRAM=n`，ext BSS 回到独立 `extern_ram_seg` | 分析成立（未实测） | 全部 `.text/.rodata` 退回 flash 80MHz XIP，帧率/启动显著变慢 | 整机性能 | 不推荐（为 22 KB 付整机性能） |
| **E 不合并** | 保持双 app + 自定义 bootloader | ✅ 现状 | 维持两套固件/两处维护 | 无 | 若合并收益不值得，就停在这里 |

> 备选 A′：把 `_rodata_reserved_end` 改到 `ld.flash.sections` 的 noload 内容**之后**。逻辑上也能消除回退，
> 但该符号同时决定 XIP rodata 的**映射长度与从 flash 拷贝的范围**，而 noload 内容在镜像里没有对应数据
> → 会多映射/多拷一段无意义的 PSRAM，并可能读到 app 镜像之后的 flash。**不建议**。

### 4.1 方案 A：让位置计数器单调 + heap 起点按绝对地址算

#### A-1 链接脚本（核心，一行）

`components/esp_system/ld/ld.ext_ram.sections`：

```diff
   .ext_ram.dummy (NOLOAD) :
   {
     HIDDEN(_ext_ram_on_same_bus = ORIGIN(ext_ram_seg) == ORIGIN(flash_rodata_seg));
-    . = _ext_ram_on_same_bus ? ORIGIN(ext_ram_seg) + (_rodata_reserved_end - _flash_rodata_dummy_start) : 0;
+    /* 【FakePodNano 项目补丁】XIP from PSRAM 下 ext_ram_seg 与 flash_rodata_seg 同区，
+       `.flash.rodata_noload`（WiFi 的 wlog_debug/verbose 段）会把位置计数器推到
+       _rodata_reserved_end 之后；原脚本要求 `. = _rodata_reserved_end` 属于"倒退"，
+       ld 直接报 cannot move location counter backwards。这里取"只增不减"。 */
+    . = _ext_ram_on_same_bus ? MAX(ABSOLUTE(.), ORIGIN(ext_ram_seg) + (_rodata_reserved_end - _flash_rodata_dummy_start)) : 0;
     . = ALIGN(_ext_ram_on_same_bus ? _esp_mmu_page_size : 0);
   } > ext_ram_seg
```

- `MAX()` / `ABSOLUTE()` 都是 GNU ld 表达式内建函数，已实测可用；
- `MAX` 保证"不小于当前值"，所以不再触发"计数器倒退"检查；无 noload 时值不变，行为与原来完全一致；
- 实测结果（本次）：`.ext_ram.dummy` 变成 0x501a81c0..0x501b0000（0x7e40），
  `.ext_ram.bss` = **0x501b0000 / 0x5548**，`.dram0.bss` 0x8970 → 0x3428（正好 −21,832），
  链接通过、镜像 1,785,664 B（比不开 ext BSS 多 1,232 B，来自段对齐变化）。

#### A-2 配套：`esp_psram` 的 heap 起点（本项目已有 fork，改这里最省）

现状（`components/esp_psram/system_layer/esp_psram.c`，`s_psram_mapping()` 末尾）：

```c
if (ext_section_start != UINTPTR_MAX || ext_section_end != 0) {
    uint32_t ext_section_size = ext_section_end - ext_section_start;
    s_psram_ctx.regions_to_heap[PSRAM_MEM_8BIT_ALIGNED].vaddr_start += ext_section_size;
    s_psram_ctx.regions_to_heap[PSRAM_MEM_8BIT_ALIGNED].size -= ext_section_size;
}
```

它**假设 ext BSS 紧贴 PSRAM heap 起点**（"heap 起点 + ext 大小 = ext BSS 末尾"）。
有了 A-1 之后这个假设在**当前布局**下仍成立（实测 ext BSS 起点 0x501b0000 == 映射起点），
但一旦 `rodata_noload` 长大到跨过 64 KB 页边界，A-1 会把 ext BSS 推到更后面，而这里仍只把起点后移
`ext_section_size` → **heap 会与 ext BSS 重叠**（危险，且不会有任何报错）。建议改成按绝对地址裁剪：

```c
if (ext_section_start != UINTPTR_MAX || ext_section_end != 0) {
    /* 【FakePodNano 项目补丁】ext BSS 不一定紧贴 heap 起点（XIP 下中间可能夹着
       .flash.rodata_noload 的 VMA），所以按 ext BSS 的绝对结束地址裁剪 heap，
       而不是"起点后移 ext 大小"。 */
    uintptr_t heap_begin = (uintptr_t)s_psram_ctx.regions_to_heap[PSRAM_MEM_8BIT_ALIGNED].vaddr_start;
    uintptr_t new_begin  = (uintptr_t)ext_section_end;   /* ALIGNED_SYMBOL(4,…)，4B 对齐 */
    if (new_begin > heap_begin) {
        s_psram_ctx.regions_to_heap[PSRAM_MEM_8BIT_ALIGNED].size -= (new_begin - heap_begin);
        s_psram_ctx.regions_to_heap[PSRAM_MEM_8BIT_ALIGNED].vaddr_start = new_begin;
    }
}
```

常规情况（ext 起点 == heap 起点）计算结果与旧代码逐字节相同，属于"零行为变化"的硬化。

#### A-3 落地方式（二选一）

| 方式 | 做法 | 优点 | 缺点 |
|---|---|---|---|
| **A1 改 IDF 本体** | 直接改 `C:\esp\v6.1\esp-idf\components\esp_system\ld\ld.ext_ram.sections`（一行），写进 `AGENTS.md` 的"换机/重装 IDF 必打"清单（与 `FF_FS_EXFAT` 同类） | 零 fork、零体积、升级 IDF 时留意即可 | 机器级改动，不进仓库；换电脑必须重打；别的项目共用这棵 IDF 树时也会生效（本树只本项目用 6.1） |
| **A2 fork `esp_system`** | `cp -r <IDF>/components/esp_system components/esp_system`，删掉 `test_apps/`、`test_eh_frame_parser/`，改上面那一行 | 自包含、随仓库走、换机不用重打 | **1.17 MB / 296 文件**（比现有 `esp_psram` 338 KB、`spi_flash` 474 KB 都大 2~3 倍）；同名组件覆盖 IDF 版，升级时要整份 diff 同步 |

> 注：bootloader 子工程是独立的 CMake 工程，组件搜索路径只含 IDF 自身的 `components/` 与
> `bootloader_components/`（本次构建日志里 bootloader 的 `esp_system` 来自 IDF 路径），因此 fork
> 项目级 `components/esp_system` **预计**不影响自定义 bootloader——真 fork 时请再确认一次。

#### A-4 实施记录（2026-11-23，方案 A2）

落地内容：

| 文件 | 改动 |
|---|---|
| `components/esp_system/`（新增 fork，242 文件 / 1.04 MB，剔除 `test_apps/`、`test_eh_frame_parser/`） | `ld/ld.ext_ram.sections` 的 `.ext_ram.dummy` 位置赋值改成 `MAX(ABSOLUTE(.), …)` |
| `components/esp_psram/system_layer/esp_psram.c` | heap 起点按 `_ext_ram_bss_end` 绝对地址裁剪（A-2） |
| `sdkconfig.role.inner` | 去掉 `# ... is not set`，改为沿用 `sdkconfig.defaults` 的 `=y` |

链接与布局实测（`role=inner`，debug）：

| 项 | ext BSS 关（基线） | ext BSS 开（现在） |
|---|---:|---:|
| `.ext_ram.bss` | — | **0x501b0000 / 0x5548（21,832 B）** |
| `.dram0.bss` | 0x8970（35,184 B） | 0x3428（13,352 B） |
| `.ext_ram.dummy` | — | 0x501a81c0..0x501b0000（0x7e40） |
| app 镜像 | 1,784,432 B | 1,785,632 B（+1,200） |
| 启动 `MEM: sram=`（亮屏静置） | **200,791** | **222,391（+21,600）** |
| 启动 `MEM: heap=`（PSRAM 空闲） | 15,171,323 | 15,171,087（−236 = 内部 +21.6K、PSRAM 池 −21.8K） |
| PSRAM 池 `Adding pool of …` | ≈14655K | **14634K** |

表世界回归：`player.debug` 重新用 fork 构建后 map 与改动前**逐字节相同**
（`.ext_ram.bss` 0x50280000/0x6174、`dram0.bss` 0x6020、dummy 0x900），启动 `sram=88,163`
（BT 开）、`fps=62`——即 `MAX` 在 noload 为空时确实是 no-op。

#### A-5 两个踩坑（实施时务必注意）

1. **链接脚本片段必须纯 ASCII**：`ldgen.py` 用**系统 locale**（本机 GBK）读 ldgen 的输入脚本，
   ld 片段里写中文注释会变成
   `UnicodeDecodeError: 'gbk' codec can't decode byte 0x80`（即使 C 预处理器本身接受 UTF-8）。
   所以 `components/esp_system/ld/ld.ext_ram.sections` 里的补丁注释用英文，详细中文说明放本文档。
2. **改了 ld 片段要清掉旧的预处理产物**：`build/<cfg>/esp-idf/esp_system/ld/sections.ld.in` 的
   ninja 依赖里**不包含** `ld.ext_ram.sections` 这类 include 片段，改了片段可能不重跑预处理，
   于是继续拿旧内容报同一个错。改完片段后删掉该目录下的
   `sections.ld.in / sections.ld / *.fingerprint / *.lfcache` 再 `idfc build`。
3. 新增组件目录（`components/esp_system`）后，**已有的构建目录不会自动重新 CMake**（idfc 的
   过期检测只看配置链）。必须 `idfc build --reconfigure` 一次，否则仍链接 IDF 的 `esp_system`
   （可用 `Select-String build\<cfg>\build.ninja "components/esp_system"` 核对）。

#### A-6 真机测试结果（2026-11-23，用户实测，**未抓日志**）

`INNER_WORLD_EXT_BSS_TEST_CHECKLIST.md` 的 12 项全部通过：功能稳定，无崩溃/重启/WiFi 断流。
另外出现两个**意外收益**（同一台机器、同一张 SD 卡、同一网络）：

| 项目 | 改前 | 改后 | 说明 |
|---|---|---|---|
| WiFi 对时连接耗时 | 3~5 s | **< 1 s** | 首次 `esp_wifi_connect` 到 `wifi connected on attempt N` 的时间 |
| USB 传歌速度 | 最高 ≈6 MB/s | **≈10 MB/s** | 16 KB `CONFIG_TINYUSB_MSC_BUFSIZE` 不变 |

**最可能的机制（待日志坐实）**：共因是**内部 RAM 多出 21.6 KB、且堆碎片更少**。

- WiFi 关联阶段要动态分配一批 internal 内存（wpa_supplicant / mbedtls、lwip pbuf、驱动 TX/RX
  与 DMA 描述符）。旧布局下这些分配更接近"将就"的边缘状态（部分落到 PSRAM 或走更慢的回退/重试
  路径），现在一次到位。注意：WiFi 的**静态 BSS** 搬去 PSRAM 本身是变慢的，所以收益只能来自
  动态分配压力，不是访问速度。
- USB 侧：MSC 的 16 KB FIFO 是静态 `DRAM_ATTR`（`.dram1`），不受 ext BSS 影响；受益的应是
  **SDMMC / TinyUSB 运行期的内部 DMA 缓冲**——内部连续块更充裕时少走驱动的 bounce/临时拷贝。

**想坐实的话这样验**（下次抓日志）：

- USB 模式抓 `heap_caps_get_free_size` / `largest_free_block(MALLOC_CAP_DMA)`，对比改前；看有无
  `sdmmc_cmd: allocate_dma_buf` 失败或重试日志；
- WiFi：`wifi_time_sync.c` 已打印 `esp_wifi_connect (attempt N)` 与 `wifi connected on attempt N`，
  直接对比两条日志的 UTC 时间戳即可；
- 既然内部 RAM 宽裕了，可顺手试 `CONFIG_TINYUSB_MSC_BUFSIZE=32768`（S31 上限）看能否再快一档
  （**未测**；代价是内部 DMA 多占 16 KB）。

**四个变体都已用 fork 构建通过**（2026-11-23）：

| 构建 | `.ext_ram.bss` | `.dram0.bss` | app |
|---|---|---|---|
| player.debug | 0x50280000 / 0x6174 | 0x6020（24,608） | 2,746,960 B |
| player.release | 0x50280000 / 0x6174 | 0x5c88（23,688） | 2,694,688 B |
| inner.debug | 0x501b0000 / 0x5548 | 0x3428（13,352） | 1,785,632 B |
| inner.release | 0x501a0000 / 0x5548 | 0x2f30（12,080） | 1,734,080 B |

表世界 debug/release 的 map 与 fork 之前**逐字节一致**（`MAX` 在 noload 为空时是 no-op）。

### 4.2 方案 B：`CONFIG_LOG_MAXIMUM_LEVEL_VERBOSE=y`

原理见 §2.4：`LOG_MAXIMUM_LEVEL` 是 **choice**（`LOG_MAXIMUM_EQUALS_DEFAULT` / `..._DEBUG` / `..._VERBOSE`），
必须写 `CONFIG_LOG_MAXIMUM_LEVEL_VERBOSE=y`（写 `CONFIG_LOG_MAXIMUM_LEVEL=5` **无效**，本次实测被 Kconfig 丢弃）。
选到 VERBOSE 后 `wlog_*` 全部映射到 `flash_rodata` → `rodata_noload` 变空 → 回退条件消失。

实测（同一份 inner 代码、同一次调查）：

| 项 | 未开 ext BSS | ext BSS + `LOG_MAXIMUM_LEVEL_VERBOSE` |
|---|---:|---:|
| `.flash.text` | 0x110b60（1,117,024 B） | 0x115ae0（1,137,376 B）**+20,352** |
| `.flash.rodata` | 0x84098（540,824 B） | 0x8c19c（573,852 B）**+33,028** |
| `.flash.rodata_noload` | 0x3EC0（16,064 B） | **0** |
| `.ext_ram.bss` | — | 0x501b0000 / 0x5548（21,832 B） |
| `.dram0.bss` | 0x8970（35,184 B） | 0x3428（13,352 B）**−21,832** |
| app 镜像 | 1,784,432 B | 1,844,272 B **+59,840（+58.4 KB）** |

- 运行时日志量不变：`CONFIG_LOG_DEFAULT_LEVEL` 仍是 INFO(3)，VERBOSE 代码只是被编译进来、运行期被级别检查短路；
- **必须同时覆盖 debug 与 release**（`build/player.release` 的 `LOG_MAXIMUM_LEVEL` 也是 3）——写进
  `sdkconfig.role.inner` 即可让里世界两个 variant 都生效；
- ⚠ 只应在**需要 WiFi 的构建**里开；写进 `sdkconfig.defaults`（共享）会让表世界白白 +58 KB。

---

## 5. 推荐路线

1. **现在（双 app）**：已按 **A2** 落地（见 §4.1 A-4），表里世界都开了 ext BSS；
   里世界内部 RAM 实测 +21.6 KB。剩下的工作是功能回归（清单见
   `INNER_WORLD_EXT_BSS_TEST_CHECKLIST.md`），若发现 WiFi 相关崩溃再考虑回退到 C。
2. **合并固件（阶段 2 之前）**，两条路按时间预算选：
   - 想先打通流程、少动 IDF：先把 **B** 加进合并后的配置（`sdkconfig.defaults` 或 merged overlay），
     一次验证 WiFi 对时 / USB / 表世界回归；**+58 KB** 在 4 MB factory 里完全放得下（合并后约 3.26 MB）。
   - 想要干净最终态：做 **A**（A-1 + A-2 一起），省下 58 KB，且以后任何组件新增 noload 段都不会再炸。
   - 两者不冲突：可以先用 B 打通，再换 A 并删掉 B。
3. **不建议 D**（关 XIP）：为 22 KB 牺牲整机性能不划算；也不建议等到合并时才发现问题——A/B 都是合并的**前置条件**。

工作量评估：

| 方案 | 改动量 | 验证量 |
|---|---|---|
| B | 1 行配置 | 里世界整条链路（对时/USB/回退）+ 表世界回归（若进合并固件） |
| A1 | 1 行 IDF 补丁 + `esp_psram` 10 行 + `AGENTS.md` 记录 | 同 B，另加"堆起点/PSRAM 池大小"核对 |
| A2 | A1 + 复制 1.17 MB 组件 | 同 A1，另加"组件覆盖生效（看构建日志组件路径）" |

---

## 6. 验收清单（实施任一方案后）

**链接/布局**（构建后看 map，单位 B）：

- [ ] 链接不再报 `cannot move location counter backwards`；
- [ ] `.ext_ram.bss` 存在，大小 ≈ 21,832（WiFi）或加上 `libbt` 后的合计（合并固件 ≈ 46,780）；
- [ ] `.dram0.bss` 相应减少**同样大小**（说明全部搬走、没有残留）；
- [ ] `.ext_ram.bss` 地址 ≥ `ALIGN_UP(_rodata_reserved_end, 64KB)`，且 `_ext_ram_bss_end` 之后才是 heap；
- [ ] app 体积仍在 4 MB `factory` 内。

**启动**（`idfc monitor`）：

- [ ] `Skipping … PSRAM irom/drom alignment gap` 两行都在；
- [ ] `Adding pool of …K of PSRAM memory` 比未开 ext BSS 时**少**约 ext BSS 大小（里世界约 −21 KB）；
- [ ] `heap_caps_get_info()`（`MEMTRACE`/`MEM:`）正常，`sram=` 比未开时多约 ext BSS 大小；
- [ ] 无 `Load/Store access fault`、无 `Guru Meditation`。

**功能**（里世界）：

- [ ] WiFi 对时成功/失败/重试各几次（WiFi BSS 现在在 PSRAM）；
- [ ] 对时过程中写 NVS / SD 不崩（cache 关闭窗口不能碰 PSRAM 数据）；
- [ ] USB 传歌：拷贝大文件、断开重连、退出重启；
- [ ] 回到表世界后播放/蓝牙正常（合并固件时重点）。

**表世界回归**（合并固件时）：蓝牙 30~60 分钟 + 切歌 + 息屏亮屏 + 快速滚动，`sram`/`DMA` 不低于阈值。

---

## 7. 附：本次调查用过的临时验证手法

```powershell
# 1) 复现：role.inner + ext BSS（见 §1）
# 2) 若要用"手改生成脚本"验证方案 A（不改 IDF、不改组件）：
#    链接失败后，直接编辑构建目录里已生成的链接脚本，再只跑链接：
#    build_extbss_test/esp-idf/esp_system/ld/sections.ld
#      第 1062 行： . = _ext_ram_on_same_bus ? ORIGIN(...) ...  : 0;
#      改成：      . = _ext_ram_on_same_bus ? MAX(ABSOLUTE(.), ORIGIN(...) ...) : 0;
#    然后 `idfc idfpy -B build_extbss_test ... build`（ldgen 不会重跑，只重新链接）
```

注意两点：

- 该文件是 **ldgen 生成的**，任何一次 `reconfigure`/配置变化都会覆盖手改内容——只适合做可行性验证；
- 用 `idfc idfpy` 直跑时**没有 idfc 的过期检测**：改了 `sdkconfig.*` 必须显式
  `idfc idfpy … reconfigure` 再 build，否则新配置静默不生效（本次就踩过一次，见 §4.2 的 choice 问题）。

---

## 8. 参考

- `MERGED_FIRMWARE.md` §4.1/§4.2（内存预算，为什么合并必须开 ext BSS）、§7.1.1（本次结论摘要）
- `XIP_FROM_PSRAM.md`（XIP 段/PSRAM 堆/gap 跳过）
- IDF 6.1 源码：
  - `components/esp_system/ld/ld.ext_ram.sections`、`ld.flash.sections`、`ld/ld.common`
  - `components/esp_system/ld/esp32s31/memory.ld.in`（`ext_ram_seg` 别名）
  - `components/esp_psram/system_layer/esp_psram.c`（`ext_section_size` → heap 起点）
  - `components/esp_wifi/linker.lf`（`wifi_log_*` → `rodata_noload` 的条件表）
  - `components/log/Kconfig.level`（`LOG_MAXIMUM_LEVEL` 是 choice）
- 本项目 fork：`components/esp_psram/`（gap 跳过补丁，本方案的 A-2 也落在这里）
