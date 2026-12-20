# 解除音量限制（简化版：开启静音 + DAC 满音量）实施方案

> 状态：✅ 已实现（2026-11-17，设置菜单 →「音频输出」→「解除音量限制」）
> 实现记录：设置页采用警告弹窗（正文为滚动容器，**滚到底部才开始 10 秒倒计时**；
> 确认按钮倒计时结束前灰色不可点，结束后变红）；开启 Toast 分两行显示。
> 目标读者：后续维护者
> 相关代码：`core/hardware/audio/audio.{c,h}`、`core/storage/config_store.{c,h}`、
> `ui/notification_panel.c`、`ui/settings/settings_page_audio.c`、`main/main.c`

---

## 0. 一句话摘要

新增一个**默认关闭**的「解除音量限制」开关。开启后用户音量仍是 **0~30**，
但 DAC 有效档整体 **+9**（用户 1 档 = 原 10 档，用户 30 档 = 原 39 档），
用户 30 档直接打到 CS43131 的 **0x00（0 dB，芯片满音量）**。

**开启瞬间强制静音（音量置 0）并弹 Toast**；**关闭只关闭音限制，
不恢复开启前的音量**。下拉控制中心滑条上限由 **24 档** 变为 **15 档**
（15 + 9 = 24，保持同一物理安全线）。

> **Toast**：本功能的“开启提示”统一用 `ui_toast_show()` 的底部 Toast，
> 不是模态弹窗。

> 本版相对最初方案的简化：不再做“切换时 ±9 档保持响度”。
> 开启直接静音并弹 Toast，关闭不恢复；实现和测试都更简单，也不会出现
> “开启后音量数字只降 9 档”的困惑。

---

## 1. 需求拆解

| 编号 | 需求 | 验收口径 |
|---|---|---|
| R1 | 音量范围仍是 0~30 | 状态栏、通知栏、按键、配置存储的档位范围都不变 |
| R2 | 解锁后用户 1 档 = 原 10 档，用户 30 档 = 原 39 档 | 1..30 逐档 +9，映射到 DAC 有效档 10..39 |
| R3 | **开启瞬间强制静音并弹 Toast** | 开关变开的同时音量置 0、DAC 写 0xFF，并显示 Toast |
| R4 | **关闭不解除（不恢复音量）** | 关闭只把开关置 0；音量数字保持关闭前的值，不 +9、不回到开启前的值 |
| R5 | 下拉通知滑条上限 24 → 15 | 解锁时从低档上滑最多到 15；按键仍可到 30 |
| R6 | 默认关闭，升级不受影响 | NVS 无 `volunlock` 键时视为关闭，旧行为逐位不变 |
| R7 | 设置菜单有入口 | 由设置菜单重构 agent 按 §6.4 的接口接入 |

**术语**

- **用户档**：UI/按键/配置里看到的 0~30 档，代码里的 `volume_level` /
  `config_store` 的 `volume`。
- **DAC 有效档**：真正送进 `audio_volume_level_to_percent()` 的 1~39 档；
  只有 DAC 路径使用，蓝牙路径不用。
- **受限模式**：开关关闭（现状），DAC 有效档 = 用户档，1..30 → 35%..85%。
- **解锁模式**：开关开启，DAC 有效档 = 用户档 + 9，1..30 → 10..39 → 50%..100%。

---

## 2. 现状（改动前的事实）

### 2.1 映射链

```
UI / 按键 / 蓝牙远端
        │
        ▼
audio_set_volume_level(level)          // 用户档 0~30，越界钳到 30
        │
        ▼
audio_apply_volume_to_output()
        │  有线 DAC 分支：
        │    percent = audio_volume_level_to_percent(level)
        │    reg     = 255 - percent * 255 / 100
        ▼
cs43131_set_volume(reg)                // 写 PCM_VOL_A/B = 0x090002/0x090001
```

关键代码：

- `audio.c:436-450`：`audio_volume_level_to_percent()`
  - 现在：1 档 = 35%，30 档 = 85%，公式 `35 + (level-1)*50/29`；
    `level >= 30` 提前返回 85。
- `audio.c:470-490`：`audio_apply_volume_to_output()`
  - 0 档特殊：直接写 `0xFF`（CS43131 数字静音/最小），不走公式。
  - 1..30 档：`reg = 255 - percent*255/100`。
- `audio.h:125-133`：音量档端点常量。
- `cs43131.h:52-58`：`vol 0x00 = 0dB（最大）`，`0xFF = 数字静音`。
- `cs43131.c:53-54`：PCM 音量寄存器地址。

### 2.2 当前数值范围（已核对）

| 用户档 | 百分比 | 寄存器 | 说明 |
|---|---|---|---|
| 0 | — | 0xFF (255) | 静音，特殊分支 |
| 1 | 35% | 0xA6 (166) | 最小非静音档 |
| 30 | 85% | 0x27 (39) | 当前最大档 |
| （外推 39） | 100% | 0x00 (0) | 芯片满音量，当前不可达 |

即：现状只用了寄存器 **0xA6..0x27（166..39）** 这一段，外加 0 档的 0xFF；
应用层从未把 0x00 作为音量档写下去。

### 2.3 UI 侧上限

- 按键：0~30，`key_handler.c:56-62` 钳位。
- 通知栏音量滑条（**2026-12 起按"按下时的音量"分段**，实现见
  `notification_panel.c` 的 `vol_slide_event_cb`）：
  - 按下时音量 **< 上限**（受限 24 / 解锁 15）→ 默认灵敏度（20px/档），
    本次手势范围 `0..上限`，上滑到上限即停；
  - 按下时音量 **>= 上限** → 1/3 灵敏度（60px/档），本次手势范围 `0..30`
    （`AUDIO_VOL_LEVEL_MAX`）；
  - 所以想通过触控调到 25~30（解锁时 16~30）必须**两次按压**：先滑到上限 →
    抬手 → 再按下继续上调。灵敏度/范围在按下瞬间锁定，整个按压期间不变。
- 设置页/状态栏只显示 0~30 的数字，填充条按 `vol / 30` 计算。

### 2.4 其它相关事实

- 蓝牙绝对音量**不走** DAC 曲线：`bt_service.c:175-193` 是独立的
  1..30 → 1..127 线性映射；`audio_volume_level_to_percent()` 只服务 DAC。
- 配置槽位：音量属于“可切换字段”，打包在槽位 blob 里
  （`config_store.c:185-206`，`SLOT_BLOB_VERSION = 1`）。
- 全局设置（亮度、电池健康、回放增益等）走单独 NVS 键，不随槽位切换
  （`config_store.c:108-157`）。
- 注释里的“1~30 映射 20%~80%”是**过期注释**，实际常量是 35/85
  （`audio.h:131-133`；`config_store.h:143`、`key_handler.c:26` 也还是旧说法）。
  本功能落地时顺手修正。

---

## 3. 目标映射（与开关的静音行为无关）

### 3.1 公式

保持现有“每档 50/29 个百分点”的比例不变，只把定义域从 1..30 延伸到 1..39：

```
用户档 d（1..30）  --解锁-->  DAC 有效档 e = d + 9（10..39）

percent(e) = 35 + (e - 1) * 50 / 29        // 整数运算，向下取整
reg(e)     = 255 - percent(e) * 255 / 100  // 0x00 = 满音量
```

- `e = 30` → `percent = 85%` → `reg = 0x27`（原最大档，保持不变）
- `e = 39` → `percent = 100%` → `reg = 0x00`（新增的满音量端点）
- `e = 10` → `percent = 50%` → `reg = 0x80`（解锁后的最小非静音档）
- `d = 0` 仍是静音，直接写 `0xFF`，不参与 +9。

> ⚠ 不是把 `AUDIO_VOL_PERCENT_MAX` 从 85 改成 100。
> 改成 100 会让“受限模式”的 30 档也变成 0x00，直接破坏现状。
> 正确做法是：保留 85 作为 30 档的端点，新增 `AUDIO_VOL_DAC_LEVEL_MAX = 39`，
> 让公式在 31..39 自然延伸到 100%。

### 3.2 关键点对照

| 用户档（解锁） | DAC 有效档 | 百分比 | 寄存器 | 备注 |
|---|---|---|---|---|
| 0 | — | — | 0xFF | 静音 |
| 1 | 10 | 50% | 0x80 | 解锁后的最小非静音档 |
| 5 | 14 | 57% | 0x6E | |
| 10 | 19 | 66% | 0x57 | |
| 15 | 24 | 74% | 0x43 | **= 原滑条上限 24 档** |
| 20 | 29 | 83% | 0x2C | |
| 21 | 30 | 85% | 0x27 | **= 原最大档 30** |
| 22 | 31 | 86% | 0x24 | 新增余量第 1 档 |
| 25 | 34 | 91% | 0x17 | |
| 30 | 39 | 100% | 0x00 | CS43131 满音量 |

完整 0~30 表见附录 A。

### 3.3 为什么滑条上限是 15

原滑条上限 24 档是“物理安全线”（防止误滑到更大音量）。
解锁模式下用户 15 档 = DAC 有效档 24 = 原 24 档，仍是同一条物理安全线；
所以上限从 `24` 变成 `24 - 9 = 15`，而不是随意定的数字。

---

## 4. 开关行为（简化版，必须按这个语义实现）

### 4.1 开启（关 → 开）

```
1. sleep_timer_fade_cancel()          // 手动接管音量，取消睡眠渐降
2. audio_set_volume_level(0)          // 当前输出立刻静音（DAC 写 0xFF）
3. bt_service_note_volume(0)          // 未连接时内部 no-op；连接时把耳机也记成 0
4. config_store_set_volume_unlock(true, 0)
                                      // 槽位音量=0，开关=1，一次 NVS 提交
5. ui_toast_show("已解除音量限制，音量已静音，请手动调大")
6. 刷新本行状态文字为“开”
```

要点：

- **先静音、再落开关**：这样即使并发有其它 `audio_apply`，也不会出现
  “旧音量 + 新开关=开”的瞬间 +9 变响；最坏只是继续静音。
- 开启前的音量**不保存、不恢复**；用户需要自己调大。
- 解锁后 1 档就是原 10 档（50%），从 0 档按一次“音量 +”会直接到 50%；
  这是“整体上移 9 档”的代价，Toast 文案和设置页说明要写清楚。
- 开启时如果本来就是 0 档，保持 0（仍然静音），Toast 照常弹。

### 4.2 关闭（开 → 关）

```
1. cur = config_store_get_volume()    // 当前用户档（可能是 0，也可能是用户后来调大的）
2. config_store_set_volume_unlock(false, cur)
                                      // 只关开关；音量数字保持不变（不恢复）
3. 如果当前不是蓝牙输出：audio_set_volume_level(cur)
                                      // 按受限映射重写 DAC；数字不变，物理音量可能变轻
4. 刷新本行状态文字为“关”
```

要点：

- **关闭不解除**：不把音量 +9，也不恢复到开启前的值；`cur` 原样保留。
- 如果开启后一直没调，`cur = 0`，关闭后仍然静音；用户手动调大即可。
- 如果用户在解锁期间把音量调到 30，关闭后数字仍是 30，但 DAC 有效档
  从 39（0x00）回到 30（0x27），声音会变小——这是限制恢复，不是 bug。
- 关闭时如果蓝牙输出，不需要重写 DAC：蓝牙映射不受开关影响；
  槽位音量已原样保留，断开蓝牙回 DAC 时按受限映射生效。

### 4.3 边界与蓝牙

- 0 档 ↔ 开关：始终 0 / 0xFF，不会把静音“解锁”成有声。
- 蓝牙连接时开启：`audio_set_volume_level(0)` 会把当前耳机音量压到 0
  （支持绝对音量时发 AVRCP 0；否则软件增益 0），并用
  `bt_service_note_volume(0)` 记住；关闭不恢复。
- 蓝牙连接时关闭：只关开关，不动耳机音量；槽位音量原样保留。
- 睡眠渐降中切换：先 `sleep_timer_fade_cancel()`，再按上面的流程；
  不会出现渐降任务随后覆盖音量。
- 滑条上限：解锁时 15，受限时 24；只影响“上滑增大”的方向，起点已高于
  上限时上滑不动、下滑仍可降（与现有 24 档语义一致）。

### 4.4 持久化与开机

- 开关是**全局设置**，NVS 键 `volunlock`（≤15 字符），默认 0（关）。
- **不进配置槽位 blob**，理由：
  1. 这是设备级安全策略，不应随 SAVE1~SAVE4 切换而变；
  2. 不碰 `SLOT_BLOB_VERSION`，老槽位不用作废；
  3. 与 `battcare` / `replaygain` / `touchtest` 同类，走独立全局键。
- 开关与**当前槽位音量**在同一次 `nvs_commit` 里落盘：
  开启写 `volume=0 + flag=1`；关闭写 `volume=cur + flag=0`。
  这样不会出现“开关已开、音量还是高的”的中间状态。
- 开机顺序已满足：`config_store_init()` → `config_store_load_active_slot()`
  → …… → `audio_init()` → `audio_set_volume_level(config_store_get_volume())`
  （`main.c:88-96`、`229-234`）。`audio_apply_volume_to_output()` 每次直接读
  `config_store_get_volume_unlock()`，因此**不需要额外的开机恢复调用**。
- 降级兼容：旧固件不认 `volunlock`，会忽略；由于开启时槽位音量已经是 0，
  降级后最多是静音，不会突然变响（安全方向）。

---

## 5. 改动面总览

| # | 文件 | 改动 | 预估 |
|---|---|---|---|
| 1 | `main/core/storage/config_store.h` | 新增 `CONFIG_STORE_VOLUME_UNLOCK_DEFAULT`、getter、setter 声明与注释 | ~30 行 |
| 2 | `main/core/storage/config_store.c` | 新增 `KEY_VOLUME_UNLOCK`、静态 `s_volume_unlock`、开机读取、getter/setter（音量+开关一次 NVS 提交） | ~55 行 |
| 3 | `main/core/hardware/audio/audio.h` | 新增 `AUDIO_VOL_UNLOCK_OFFSET`、`AUDIO_VOL_DAC_LEVEL_MAX`、`audio_volume_effective_level()` 声明；修正 20%/80% 旧注释 | ~25 行 |
| 4 | `main/core/hardware/audio/audio.c` | 百分比函数扩到 1..39；新增 effective helper；DAC 分支按开关加偏移 | ~35 行 |
| 5 | `main/ui/notification_panel.c` | 滑条上限动态化：24 / 15；更新注释 | ~15 行 |
| 6 | `main/ui/settings/`（重构后的菜单） | 新增「解除音量限制」入口/子页、开关回调、Toast 与说明（由设置菜单重构 agent 接入） | ~70~100 行 |
| 7 | `main/main.c` | **预期 0 行**（只需验证开机顺序；可选加一行启动日志） | 0 |
| 8 | `main/CMakeLists.txt` | **不改**。设置页片段仍由 `settings_main.c` `#include`，不要单独列进 CMake | 0 |
| 9 | 注释/文档 | 修正 `audio.h`、`config_store.h`、`key_handler.c`、`notification_panel.c` 里的旧说法 | ~15 行 |

**不新增核心源文件**；设置菜单若新增页面片段，按 unity build 规则只被主文件
`#include`，不要加进 `main/CMakeLists.txt`。

---

## 6. 详细改动说明

### 6.1 `config_store`：开关的持久化

#### 6.1.1 头文件

在音量常量附近加：

```c
#define CONFIG_STORE_VOLUME_UNLOCK_DEFAULT 0u   /* 解除音量限制默认关 */
```

在音量 getter/setter 附近加：

```c
/** @brief 是否已解除 DAC 音量限制（全局键 volunlock，不进配置槽位） */
bool config_store_get_volume_unlock(void);

/**
 * @brief 一次性切换“解除音量限制”开关与当前槽位音量
 *
 * @param unlock true=解除限制（DAC 有效档 = 用户档 + 9）
 * @param volume 切换后的用户音量档（0~30，越界钳位）
 *               开启时调用方传 0；关闭时传当前音量（保持不变）
 *
 * ⚠ 内部把槽位音量与开关放在同一次 nvs_commit 里，避免出现
 *   “开关已开、音量还是高的”的中间状态。
 * ⚠ 本函数只负责存储 + 通知，不操作 DAC；开启时的静音由调用方先做。
 */
void config_store_set_volume_unlock(bool unlock, uint8_t volume);
```

> 名字固定为 `config_store_get_volume_unlock()` /
> `config_store_set_volume_unlock()`，设置菜单重构 agent 直接按这两个名字接。

#### 6.1.2 源文件

键名常量（放在 `KEY_VOLUME` 附近）：

```c
#define KEY_VOLUME_UNLOCK    "volunlock"   /* 解除 DAC 音量限制：0=关（默认），1=开 */
```

静态状态（放在 `s_batt_care` 等全局设置附近，**不要放进 `config_live_t`**）：

```c
/* 解除音量限制：全局键，不进槽位；true = DAC 有效档 = 用户档 + 9 */
static bool s_volume_unlock = (CONFIG_STORE_VOLUME_UNLOCK_DEFAULT != 0);
```

`config_store_init()` 里，读完 `KEY_VOLUME` 之后加：

```c
uint8_t vol_unlock = 0;
if (nvs_get_u8(s_nvs, KEY_VOLUME_UNLOCK, &vol_unlock) != ESP_OK) {
    s_volume_unlock = (CONFIG_STORE_VOLUME_UNLOCK_DEFAULT != 0);
} else {
    s_volume_unlock = (vol_unlock != 0);
}
```

getter（放在 `config_store_get_volume()` 附近）：

```c
bool config_store_get_volume_unlock(void)
{
    return s_volume_unlock;
}
```

setter（放在 `config_store_set_volume()` 附近）：

```c
/* 先做一个小重构：把 slot_persist_live() 拆成“带 commit 参数”的版本。
   它当前固定提交，下面需要“先 set、最后统一 commit”的能力。 */
static void slot_persist_live_ex(bool commit)
{
    s_volume_dirty = false;
    if (!s_slot_active_saved) {
        /* ... 原 slot_persist_live 里的兼容 cfg_set_* 全部原样保留 ... */
    }
    slot_save_active(commit);
}

static void slot_persist_live(void)
{
    slot_persist_live_ex(true);   /* 现有调用点行为不变 */
}

void config_store_set_volume_unlock(bool unlock, uint8_t volume)
{
    if (volume > CONFIG_STORE_VOLUME_MAX) {
        volume = CONFIG_STORE_VOLUME_MAX;
    }
    if (unlock == s_volume_unlock && volume == s_live.volume && !s_volume_dirty) {
        return;
    }

    /* RAM 赋值顺序按“安全方向”排：开启先降音量再翻开关；关闭先关开关
       再写音量。并发 audio_apply 若读到中间状态，最多是“更安静”。 */
    if (unlock) {
        s_live.volume = volume;      /* 调用方传 0 */
        s_volume_unlock = true;
    } else {
        s_volume_unlock = false;
        s_live.volume = volume;      /* 调用方传当前音量，保持不变 */
    }
    s_volume_dirty = false;

    /* 槽位 blob（含音量）+ 兼容旧全局键 + 开关，全部 set 后一次 commit。
       一次 4KB 页写；与 switch_slot 的多键一次提交同思路。 */
    slot_persist_live_ex(false);
    cfg_set_u8(KEY_VOLUME_UNLOCK, unlock ? 1 : 0);
    cfg_commit();
    config_notify();
}
```

说明：

- `slot_persist_live()` 是 `config_store.c` 内部静态函数，已经处理
  “槽位从未保存过时同步写旧全局键”的兼容逻辑；`_ex` 版只多一个
  `commit` 参数，兼容逻辑原样保留。
- ⚠ `slot_save_active(bool)` 定义在文件后半段（约 963 行）。
  `slot_persist_live_ex` 在它之前定义时，需要在文件前部补一行
  `static void slot_save_active(bool commit);` 前向声明；或者把
  `slot_persist_live_ex` 放到 `slot_save_active` 之后。
- 一次 `cfg_commit` = 一次 4KB 页写。开关是低频操作，不需要更复杂的批处理。
- ⚠ 本 setter 会写 flash：调用任务栈必须在**内部 RAM**（设置菜单的 LVGL
  任务满足；不要从 PSRAM 栈任务调用，见 `FLASH_WRITE_VS_PSRAM.md` §五）。
- 如果 NVS 初始化失败（`s_nvs == 0`），`cfg_set_*` 会返回错误并打日志；
  内存值仍更新，DAC 行为正确，只是重启后不保留；与其它 setter 一致。

### 6.2 `audio`：映射扩展

#### 6.2.1 头文件

在 `AUDIO_VOL_LEVEL_*` 附近加：

```c
/* 解除音量限制：DAC 有效档 = 用户档 + 9（1..30 → 10..39）。
   注意 AUDIO_VOL_LEVEL_MAX 仍是 30（用户可见上限），不要改。 */
#define AUDIO_VOL_UNLOCK_OFFSET  9u
#define AUDIO_VOL_DAC_LEVEL_MAX  (AUDIO_VOL_LEVEL_MAX + AUDIO_VOL_UNLOCK_OFFSET) /* 39 */
```

修正旧注释（当前写的是 20%/80%，实际 35%/85%）：

```c
/** 音量档位：0 = 静音，1~30 线性映射 35%~85%（人耳有效区间线性化） */
#define AUDIO_VOL_LEVEL_MUTE    0u
#define AUDIO_VOL_LEVEL_MIN     1u   /* 最小非静音档（对应 35%） */
#define AUDIO_VOL_LEVEL_MAX     30u  /* 最大用户档（对应 85%） */

/* 档位→百分比端点：1 档 = 35%，30 档 = 85%（每档约 1.72 个百分点）；
   ⚠ AUDIO_VOL_PERCENT_MAX 的“MAX”指受限模式的 30 档端点，不是 DAC 满码；
   解除限制后 31..39 档线性延伸到 39 档 = 100%（DAC 0x00）。 */
#define AUDIO_VOL_PERCENT_MIN   35u
#define AUDIO_VOL_PERCENT_MAX   85u
```

新增一个纯函数声明：

```c
/**
 * @brief 用户音量档 → DAC 有效档（纯函数，不读写硬件/配置）
 *
 * unlock=false：原样返回（0~30）。
 * unlock=true ：0 仍为 0；1~30 → 10~39（+9，钳到 AUDIO_VOL_DAC_LEVEL_MAX）。
 */
uint8_t audio_volume_effective_level(uint8_t level, bool unlock);
```

`audio_volume_level_to_percent()` 的注释改成：

```c
/**
 * @brief DAC 有效档 → 百分比（1 档 = 35%，30 档 = 85%，39 档 = 100%）
 *
 * 输入是 DAC 有效档（不是用户档）：受限模式 1..30，解锁模式 10..39。
 * 1..30 的输出与旧实现逐值一致；31..39 为线性延伸；>39 钳到 100%。
 * ⚠ 只有 DAC 路径调用；蓝牙绝对音量用 bt_service.c 的独立 1..127 映射。
 */
```

#### 6.2.2 源文件

```c
uint8_t audio_volume_effective_level(uint8_t level, bool unlock)
{
    if (level == AUDIO_VOL_LEVEL_MUTE) {
        return 0;
    }
    if (level > AUDIO_VOL_LEVEL_MAX) {
        level = AUDIO_VOL_LEVEL_MAX;
    }
    if (!unlock) {
        return level;
    }
    uint16_t eff = (uint16_t)level + AUDIO_VOL_UNLOCK_OFFSET;
    return (eff > AUDIO_VOL_DAC_LEVEL_MAX)
               ? (uint8_t)AUDIO_VOL_DAC_LEVEL_MAX
               : (uint8_t)eff;
}
```

`audio_volume_level_to_percent()` 改成（**去掉原来的 `level >= MAX` 提前返回**）：

```c
uint8_t audio_volume_level_to_percent(uint8_t level)
{
    if (level <= AUDIO_VOL_LEVEL_MUTE) {
        return 0;
    }
    if (level > AUDIO_VOL_DAC_LEVEL_MAX) {
        level = AUDIO_VOL_DAC_LEVEL_MAX;
    }
    return (uint8_t)(AUDIO_VOL_PERCENT_MIN +
                     ((uint32_t)(level - AUDIO_VOL_LEVEL_MIN)
                      * (AUDIO_VOL_PERCENT_MAX - AUDIO_VOL_PERCENT_MIN)
                      / (AUDIO_VOL_LEVEL_MAX - AUDIO_VOL_LEVEL_MIN)));
}
```

> 逐值校验：`level=30` → 35 + 29*50/29 = 85（与旧实现一致）；
> `level=39` → 35 + 38*50/29 = 35 + 65 = 100；
> `level=40` → 先钳到 39 → 100。可以加一条编译期断言：
> `_Static_assert((35 + (39 - 1) * 50 / 29) == 100, "DAC full scale mismatch");`

DAC 分支：

```c
static uint8_t audio_dac_effective_level(void)
{
    return audio_volume_effective_level(
        volume_level, config_store_get_volume_unlock());
}

static esp_err_t audio_apply_volume_to_output(void)
{
    /* ... 蓝牙分支保持不变 ... */

    /* CS43131 音量 0x00 = 0dB（最大），0xFF = 最小。
       0 档静音：直接写最小音量 0xFF；1..30 档按当前开关换算 DAC 有效档。 */
    uint8_t reg = 0xFF;
    if (volume_level > AUDIO_VOL_LEVEL_MUTE) {
        uint8_t percent = audio_volume_level_to_percent(
            audio_dac_effective_level());
        reg = (uint8_t)(255u - ((uint32_t)percent * 255u / 100u));
    }
    return cs43131_set_volume(reg);
}
```

说明：

- `audio_get_volume_level()` 仍返回**用户档 0~30**，不要返回有效档；
  UI/按键/配置都按用户档工作。
- `audio_set_volume_level()` 的钳位（>30 → 30）不变；有效档的 39 只存在于
  内部换算，不暴露给调用方。
- `audio_bt_profile_enter/leave`、`audio_recover_after_failed_shutdown`、
  `config_slots_switch`、`main.c` 开机恢复都只需要调用现有的
  `audio_set_volume_level()`；因为 DAC 分支每次都读开关，它们**不需要改**。
- 蓝牙分支（`s_bt_active`）完全不受映射影响：开关只改变 DAC 的有效档；
  开启瞬间的“静音”是调用方显式调用 `audio_set_volume_level(0)` 完成的。

### 6.3 `notification_panel.c`：滑条上限动态化

把固定上限改成“按开关取上限”：

```c
/* 音量滑动上限：受限模式 24；解除限制时 15。
   15 + 9 = 24：解锁档位的 15 档正好是受限模式的 24 档，物理响度相同，
   滑条仍然停在同一条安全线上。 */
static int32_t vol_slide_max_level(void)
{
    return config_store_get_volume_unlock()
               ? (int32_t)(VOL_SLIDE_MAX_LEVEL - AUDIO_VOL_UNLOCK_OFFSET)
               : (int32_t)VOL_SLIDE_MAX_LEVEL;
}
```

在 `vol_slide_event_cb()` 的 `LV_EVENT_PRESSING` 里替换原来的
`VOL_SLIDE_MAX_LEVEL`：

```c
int32_t cap_level = vol_slide_max_level();
int32_t cap = (vol_start_level >= cap_level) ? vol_start_level : cap_level;
if (level > cap) {
    level = cap;
}
```

说明：

- **2026-12 行为变更**：改为在 `LV_EVENT_PRESSED` 时缓存本次手势的档位段
  （上限 `vol_ceil_level` + 灵敏度 `vol_px_per_level`），不再每次 PRESSING
  重读开关。低段（起点 < 上限）上滑到上限即停；第二次按下（起点 >= 上限）
  才进入 1/3 灵敏度的高段，可继续上调到 30 档。原"受限 25~30、解锁 16~30
  仅按键可调"的约束，改为"需第二次按压才可触控上调"。
- 现有语义不变：起点高于上限时，下滑仍可降。
- 填充条仍按 `vol / 30` 计算，不做改动（范围仍是 0~30）。
- 上限只看开关，不区分输出；若希望蓝牙保持 24，可在 helper 里加
  `!audio_bt_profile_active()` 条件（可选微调，不影响 DAC 映射）。

### 6.4 设置菜单接入（交给重构 agent）

#### 6.4.1 放置建议

> **接口契约**：UI 只调用 `config_store_get_volume_unlock()`、
> `config_store_set_volume_unlock()`、`audio_volume_effective_level()`（调试用）；
> 不要直接读 NVS，不要直接写 CS43131。

- 这是**用户可见的音频/听力安全设置**，不要塞进「开发者选项」。
- 如果重构后的设置菜单有「音频」或「播放」分类，放在该分类下；
  如果没有，建议新建一个「音频设置」子页，根页面加入口行：
  标题「音频设置」/ 图标 `LV_SYMBOL_VOLUME_MAX`。
- 子页内容建议：
  1. 「解除音量限制」开关行，右侧状态「开 / 关」；
  2. 说明：开启会立刻静音，并把 30 档提到 DAC 满音量；1 档 = 原 10 档，
     30 档 = 原 39 档；
  3. 说明：下拉滑条上限从 24 档变为 15 档；关闭不会恢复开启前的音量；
  4. 警告：满音量可能损伤听力。

#### 6.4.2 回调逻辑（与菜单布局无关）

> ⚠ `vol_unlock_refresh()` 在回调之后定义；照抄时要先加
> `static void vol_unlock_refresh(void);` 前向声明，否则
> `-Werror=implicit-function-declaration` 会编译失败。
>
> 需要的头文件：`core/hardware/audio/audio.h`、`core/storage/config_store.h`、
> `core/hardware/bt/bt_service.h`、`core/utils/sleep_timer.h`、`ui/toast.h`
> （当前 `settings_main.c` 已包含前四个和 toast）。

```c
static lv_obj_t *s_vol_unlock_status = NULL;   /* 本行右侧“开/关” */
static void vol_unlock_refresh(void);          /* 前向声明 */

static void vol_unlock_row_cb(lv_event_t *e)
{
    (void)e;
    const bool on = !config_store_get_volume_unlock();

    /* 用户手动接管音量：与按键调音量一致，取消睡眠渐降 */
    sleep_timer_fade_cancel();

    if (on) {
        /* ⚠ 先静音、再落开关：并发 audio_apply 也不会先变响 */
        audio_set_volume_level(0);
        bt_service_note_volume(0);   /* 未连接时 no-op；连接时把耳机也记成 0 */
        config_store_set_volume_unlock(true, 0);
        ui_toast_show("已解除音量限制，音量已静音，请手动调大");
    } else {
        /* 关闭：只关开关，音量数字保持不变（不恢复） */
        const uint8_t cur = config_store_get_volume();
        config_store_set_volume_unlock(false, cur);
        if (!audio_bt_profile_active()) {
            /* 受限映射重新写 DAC；数字不变，物理音量可能变轻 */
            audio_set_volume_level(cur);
        }
    }

    vol_unlock_refresh();   /* 刷新本行“开/关” */
    ESP_LOGI(TAG, "volume unlock %s (bt=%d, level=%u)",
             on ? "on" : "off", (int)audio_bt_profile_active(),
             (unsigned)config_store_get_volume());
}
```

> 关闭时 `cur` 必须在 `config_store_set_volume_unlock(false, cur)` 之前读，
> 因为 setter 会保持它不变；先读后写只是让代码更直观。

行创建（按重构后的 helper 名调整）：

```c
lv_obj_t *row = menu_row_create(page, LV_SYMBOL_VOLUME_MAX,
                                "解除音量限制", &s_vol_unlock_status);
lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
lv_obj_add_event_cb(row, vol_unlock_row_cb, LV_EVENT_CLICKED, NULL);

menu_note_row_create(page,
    "开启后会立即静音，并把音量上限提到 DAC 满音量："
    "1 档 = 原 10 档，30 档 = 原 39 档。请手动调大。");
menu_note_row_create(page,
    "下拉控制中心的音量滑条上限会从 24 档变为 15 档"
    "（两者是同一物理音量安全线）。关闭不会恢复开启前的音量。");
menu_note_row_create(page,
    "满音量输出可能损伤听力，请勿长时间大音量使用。");
```

刷新函数：

```c
static void vol_unlock_refresh(void)
{
    if (s_vol_unlock_status != NULL) {
        lv_label_set_text(s_vol_unlock_status,
                          config_store_get_volume_unlock() ? "开" : "关");
    }
}
```

构建子页/入口时调用一次 `vol_unlock_refresh()`；如果菜单有统一的
`menu_refresh_root()`，也可以把 `vol_unlock_refresh()` 挂进去（多刷无害）。

#### 6.4.3 当前代码结构下的接入点（供参考，重构后以新结构为准）

- `settings_main.c` 用 unity build 把 `settings_nav.c` / `settings_page_*.c`
  拼进同一个编译单元（`settings_main.c:273-283`）。
- 新页面片段建议命名 `settings_page_audio.c`，在 `settings_main.c` 的
  `#include` 列表里加一行；**不要**加进 `main/CMakeLists.txt`（会重复定义）。
- 在 `settings_main.c` 的前向声明区加 `static lv_obj_t *audio_page_build(void);`。
- 在 `settings_page_root.c` 的根页面用 `lazy_row_create(...)` 加入口行。
- `settings_nav.c` 的懒加载表容量是 16，当前已用约 12，加一个页面没问题；
  如果重构后超过容量，按原注释同步增大 `LAZY_ENTRY_MAX`。
- 开关行写法可参考 `settings_page_about.c` 的「触摸测试白点」行
  （点击切换 + 就地刷新状态文字）。
- 如果重构后改用页面注册表/分类列表，按新注册方式接入，**回调逻辑不变**。

#### 6.4.4 不要做的事

- 不要把开关写进配置槽位 blob（见 §4.4）。
- 不要做“关闭时 +9 恢复”或“开启前音量记忆”（本版明确不恢复）。
- 不要在关闭时把音量重置为 0：关闭只关开关，`cur` 原样保留。
- 不要把 `AUDIO_VOL_LEVEL_MAX` 改成 39（用户范围必须仍是 0~30）。

### 6.5 开机与其它调用点

以下调用点**不需要改**，但实现后要逐一验证：

| 调用点 | 行为 |
|---|---|
| `main.c:229-234` | `audio_init()` 先按默认 16 档写一次（此时已带开关），随后按槽位音量再写一次；开启时槽位是 0，最终静音 |
| `config_slots.c:43-52` | 切槽位调 `audio_set_volume_level(config_store_get_volume())`，自动带开关 |
| `audio.c:529-546` | 蓝牙断开回 DAC，恢复槽位音量时自动带开关 |
| `audio.c:400-417` | 关机失败恢复音频，`audio_set_volume_level(volume_level)` 自动带开关 |
| `sleep_timer.c:127-156` | 渐降目标档按用户档算，DAC 分支自动换算；终点 0 = 静音 |
| `key_handler.c:50-71` | 按键改的是用户档，逻辑不变；上限仍 30 |
| `notification_panel.c:270-294` | 滑条改的是用户档，逻辑不变；只有上限动态化 |

### 6.6 注释与文档修正

本功能落地时顺手修正这些**过期/矛盾注释**（不改行为）：

- `audio.h:125-133`、`audio.h:135-144`：20%/80% → 35%/85%；
  `audio_set_volume_level()` 的注释补一句“开关开启时内部 DAC 有效档 +9”。
- `config_store.h:143`：`1~30 线性映射 20%~80%` → 35%~85%。
- `key_handler.c:25-29`：20%~80% → 35%~85%。
- `audio.h:156-161`：`audio_volume_level_to_percent()` 的“供蓝牙绝对音量换算复用”
  已过时；蓝牙现在用 `bt_service.c` 的独立映射，DAC 函数只服务 DAC。
- `config_store.c:610-612`（`config_store_init` 里的音量迁移注释）：同样是旧说法。
- `config_store.h` 文件头的“全局设置”说明补一句：`volunlock`（解除音量限制，
  不进槽位，设备级安全策略）。
- `notification_panel.c` 里所有“滑动上限 24 档 / 25~30 仅按键”的注释同步改成
  “受限 24 / 解锁 15；受限 25~30、解锁 16~30 仅按键可调”。
- `settings_menu.h` 的文件头菜单内容列表补一项「解除音量限制」（如果重构后
  仍有这个总览注释）。

---

## 7. 实施计划

> 顺序：先存储 → 再映射 → 再滑条 → 最后 UI。
> 每一步都能独立验证；设置菜单重构 agent 可以在 UI 到位前先用串口/临时调用验证。

### 阶段 0：接口冻结（0.5 天）

- 固定以下名字（本文档即契约）：
  - `CONFIG_STORE_VOLUME_UNLOCK_DEFAULT`
  - `config_store_get_volume_unlock()`
  - `config_store_set_volume_unlock(bool unlock, uint8_t volume)`
  - `AUDIO_VOL_UNLOCK_OFFSET` / `AUDIO_VOL_DAC_LEVEL_MAX`
  - `audio_volume_effective_level()`
- 与设置菜单重构 agent 对齐：谁写 `config_store` / `audio`，谁写 UI；
  避免两边同时改同一文件。

### 阶段 1：`config_store`（0.5 天）

- 加常量、键、静态变量、开机读取、getter、合并 setter。
- 验收：
  - 无 NVS 键时 `get_volume_unlock()` 返回 false。
  - 设置后重启，值保持。
  - 切换配置槽位，开关不跟着变（全局）。
  - 脏数据（>1）按“非 0 即开”处理（与其它 bool 键一致）。

### 阶段 2：`audio` 映射（0.5 天）

- 加常量、effective helper、扩展百分比函数、DAC 分支加偏移。
- 验收（不接 UI，可用临时测试代码/串口）：
  - 受限模式：0→0xFF、1→0xA6、30→0x27，与改动前逐值一致。
  - 解锁模式：0→0xFF、1→0x80、15→0x43、21→0x27、30→0x00。
  - 蓝牙输出时，DAC 寄存器不被解锁开关影响（耳机音量走 AVRCP）。

### 阶段 3：通知栏滑条上限（0.5 天）

- 加 `vol_slide_max_level()`，替换 PRESSING 里的固定宏。
- 验收：
  - 受限：从 10 档上滑最多到 24；从 30 档上滑不动、下滑可降。
  - 解锁：从 10 档上滑最多到 15；从 30 档上滑不动、下滑可降。
  - 面板打开期间切换开关，下一次拖动立即用新上限。

### 阶段 4：设置菜单接入（由重构 agent，0.5~1 天）

- 按 §6.4 加页面/入口/回调/Toast/说明。
- 验收：
  - 入口在设置菜单里可达，显示当前开/关。
  - 开启：音量立即变 0，弹出 Toast，行状态变“开”。
  - 关闭：只变“关”，音量数字保持；不恢复。
  - 不新增 CMake 源文件条目（片段由主文件 include）。
  - 页面懒加载仍然有效（首次进入才构建）。

### 阶段 5：联调（0.5~1 天）

- 覆盖 §8 的测试清单，尤其是：重启、切槽位、蓝牙断开回 DAC、
  睡眠渐降、关机失败恢复。
- 用 `idfc build`（player debug）和 `idfc build -t release` 各编一次；
  如里世界固件也链接 `config_store.c`，顺手 `idfc build -o role=inner`
  确认没有编译/链接回归。

### 阶段 6：文档与清理（0.5 天）

- 修正 §6.6 的过期注释。
- 在本文件补“实现记录/实测数据”（如果实现时有偏差）。
- 功能稳定后，按仓库惯例把要点移入 `DONE_PLANS.md`（本文件保留细节）。

---

## 8. 测试计划

### 8.1 映射表校验（软件/串口）

先关开关，逐档读 `audio_volume_level_to_percent()` / 实际寄存器：

| 用户档 | 受限 % | 受限 reg | 解锁有效档 | 解锁 % | 解锁 reg |
|---|---|---|---|---|---|
| 0 | 0 | 0xFF | — | 0 | 0xFF |
| 1 | 35 | 0xA6 | 10 | 50 | 0x80 |
| 5 | 41 | 0x97 | 14 | 57 | 0x6E |
| 10 | 50 | 0x80 | 19 | 66 | 0x57 |
| 15 | 59 | 0x69 | 24 | 74 | 0x43 |
| 20 | 67 | 0x55 | 29 | 83 | 0x2C |
| 21 | 69 | 0x50 | 30 | 85 | 0x27 |
| 24 | 74 | 0x43 | 33 | 90 | 0x1A |
| 29 | 83 | 0x2C | 38 | 98 | 0x06 |
| 30 | 85 | 0x27 | 39 | 100 | 0x00 |

重点：**受限模式的 0~30 必须与改动前逐值一致**；解锁模式 30 必须是 0x00。

### 8.2 开关行为（简化版）

| 场景 | 操作 | 预期 |
|---|---|---|
| 开启 | 受限 30 → 开 | 音量立即变 **0**；DAC 0xFF；弹 Toast；行状态“开” |
| 开启 | 受限 10 → 开 | 同上：音量 0，不是 1 或 21 |
| 开启 | 受限 0 → 开 | 保持 0；Toast 照常弹 |
| 解锁后调大 | 开状态下按 + | 1 档 = 0x80、15 档 = 0x43、30 档 = 0x00 |
| 关闭 | 开状态 0 → 关 | 音量保持 0；DAC 0xFF；行状态“关”；不恢复 |
| 关闭 | 开状态 30 → 关 | 音量保持 30；DAC 从 0x00 回到 0x27；不 +9、不恢复 |
| 关闭 | 开状态 15 → 关 | 音量保持 15；DAC 从 0x43 回到 0x69（受限 15 档） |
| 反复 | 开→关→开 | 每次开启都先静音；关闭保持当时音量 |

### 8.3 UI

- 状态栏/通知栏音量数字始终 0~30，开启后立即显示 0。
- 通知栏滑条：受限上限 24，解锁上限 15；从高于上限的档位下滑仍有效。
- 填充条高度仍按 `vol/30`，30 档满格。
- 设置菜单：入口状态开/关正确；开启后音量 0 + Toast；关闭后状态“关”、音量不变。
- Toast 文案清楚说明“请手动调大”。

### 8.4 持久化/开机

- 开启后重启：开关仍开，音量仍 0，DAC 静音。
- 解锁后调到 15，重启：开关开、音量 15、DAC 0x43。
- 关闭后重启：开关关，音量保持关闭时的值。
- 切换 SAVE1~SAVE4：开关不跟着变；各槽位音量按当前映射解释。
- NVS 无 `volunlock` 键（模拟升级）：默认关闭，旧行为逐位一致。
- 手动把 NVS 值改成 2/0xFF：不应崩溃，按“非 0 即开”处理。

### 8.5 音频路径

- 有线播放中开启：立即静音、无爆音；Toast 出现。
- 有线播放中关闭（音量 0）：保持静音，无爆音。
- 有线播放中关闭（解锁后调到 20）：数字仍 20，物理音量降到受限 20 档。
- 蓝牙连接中开启：耳机立即静音；`bt_store` 记住 0；关闭不恢复。
- 蓝牙连接中关闭：耳机音量不变；槽位音量不变；断开后按受限映射。
- 睡眠渐降中切换：渐降取消；开启则静音，关闭则保持当前音量。
- 关机失败恢复：恢复后仍带开关映射。
- 切槽位：音量立即按新槽位 + 当前开关写入 DAC。

### 8.6 构建/回归

- `idfc build`（player debug）通过。
- `idfc build -t release` 通过。
- `idfc build -o role=inner` 通过（`config_store` 是共享源文件；本功能 UI 不进里世界）。
- 检查没有新增 `main/CMakeLists.txt` 条目、没有 bump `SLOT_BLOB_VERSION`。
- 检查旧槽位 blob 仍能读出（开关不在 blob 里，不应受影响）。
- `slot_persist_live` 拆分后，切槽位/关机保存/音量拖动等现有配置写入路径回归正常。

---

## 9. 风险、边界与决策记录

| # | 风险/决策 | 处理 |
|---|---|---|
| 1 | 误把 `AUDIO_VOL_PERCENT_MAX` 改成 100 | **禁止**。保留 85 作为 30 档端点；新增 39 有效档上限，让公式自然到 100 |
| 2 | 受限模式映射被改动 | 用 §8.1 表逐值回归；`level=30` 必须仍是 85%/0x27 |
| 3 | 开启时没先静音，出现瞬间变响 | 回调严格按“先 `audio_set_volume_level(0)`，再落开关”的顺序 |
| 4 | 关闭时误做 +9 / 恢复 | **明确不做**；关闭只 `set_volume_unlock(false, cur)`，`cur` 保持不变 |
| 5 | 蓝牙连接时开启 | 先静音当前输出；`bt_service_note_volume(0)` 记住；关闭不恢复 |
| 6 | 掉电导致“开关开但音量没降” | 音量与开关同一次 `nvs_commit` 提交；RAM 赋值也按“先降音量/先关开关”的安全顺序 |
| 7 | 开关放进槽位导致切槽位突变 | 放全局键，不进 blob；见 §4.4 |
| 8 | 切槽位后音量跳变 | 开关全局、音量按槽位存；不同槽位保存的是用户档，解锁后按 +9 解释。若某槽位原本 30，切过去会到满音量，属于“解锁”的预期效果 |
| 9 | 设置菜单重构并行改动 | 接口名固定；`config_store`/`audio` 与 UI 分开提交；UI 片段不要进 CMake；合并时先看 diff |
| 10 | NVS 写预算 | 开关低频，一次 commit 可接受；不要接到拖动/循环/播放路径 |
| 11 | 睡眠渐降与切换竞争 | 回调先 `sleep_timer_fade_cancel()`，再静音/关开关 |
| 12 | 状态栏/通知栏把 30 当 DAC 满音量 | 它们只显示用户档；DAC 有效档只在 audio.c 内部使用。不要改 UI 显示范围 |
| 13 | `audio_volume_level_to_percent()` 的外部调用 | 目前只有 `audio.c` DAC 分支；蓝牙不用。实现前再 grep 一次确认 |
| 14 | 低电量/关机路径 | 关机保存的是用户档；开机恢复带开关；不需要额外处理 |
| 15 | 旧注释 20%~80% 误导实现 | 顺手修正（§6.6） |
| 16 | 用户误以为关闭会恢复开启前音量 | UI 说明 + Toast 文案明确“关闭不恢复”；本版就是这么设计的 |
| 17 | 开启前音量不保存 | 不做记忆；开启即 0，关闭保持当时值。简化实现，也避免“恢复到一个很响的旧值” |

---

## 10. 明确不做的事

- ❌ 不把用户音量范围改成 0~39；UI、按键、配置仍是 0~30。
- ❌ 不把 `AUDIO_VOL_LEVEL_MAX` / `CONFIG_STORE_VOLUME_MAX` 改成 39。
- ❌ 不改蓝牙绝对音量 1..127 的映射。
- ❌ 不把开关写进配置槽位 blob / 不 bump `SLOT_BLOB_VERSION`。
- ❌ 不保存“开启前音量”、不在关闭时恢复或 +9。
- ❌ 不改变 CS43131 0 档静音方式（仍写 0xFF，不走 mute 位）。
- ❌ 不新增 CMake 源文件条目（除非重构后确实新增页面片段，且由主文件 include）。

---

## 11. 实现检查清单（给实现 agent）

- [ ] `config_store`：默认常量、`volunlock` 键、静态变量、开机读取、getter、
      合并 setter（一次 NVS 提交）。
- [ ] 若 `slot_persist_live_ex` 放在 `slot_save_active` 之前，已补
      `static void slot_save_active(bool commit);` 前向声明。
- [ ] `config_store`：开关**没有**进 `config_live_t` / 槽位 blob，
      `SLOT_BLOB_VERSION` 未变。
- [ ] `audio`：`AUDIO_VOL_UNLOCK_OFFSET=9`、`AUDIO_VOL_DAC_LEVEL_MAX=39`、
      effective helper、百分比函数扩到 1..39、DAC 分支加偏移。
- [ ] 受限模式 0~30 的百分比/寄存器与改动前**逐值一致**（尤其 30 = 85%/0x27）。
- [ ] 解锁模式 30 = 100%/0x00；1 = 50%/0x80；15 = 74%/0x43。
- [ ] 通知栏滑条上限：受限 24 / 解锁 15，且每次 PRESSING 动态读。
- [ ] 设置菜单入口/开关回调/Toast/说明/状态刷新；片段未加进 `main/CMakeLists.txt`。
- [ ] 新页面片段已加入 `settings_main.c` 的 `#include` 列表，页面构建器前向声明已补。
- [ ] 开启：先 `audio_set_volume_level(0)`，再落开关；音量立即 0；Toast 出现。
- [ ] 关闭：只关开关；音量数字保持；不 +9、不恢复、不重置为 0。
- [ ] 蓝牙连接时开启：耳机也静音并记住 0；关闭不恢复。
- [ ] 重启、切槽位、蓝牙断开回 DAC、睡眠渐降、关机失败恢复均验证。
- [ ] `slot_persist_live` 拆分后，切槽位/关机保存/音量拖动等既有配置写入路径回归正常。
- [ ] `audio.h` / `config_store.h` / `key_handler.c` 的“20%~80%”旧注释已修正。
- [ ] `idfc build`、`idfc build -t release`、`idfc build -o role=inner` 均通过。

---

## 附录 A：解锁模式完整映射表（0~30）

| 用户档 | DAC 有效档 | 百分比 | 寄存器 |
|---|---|---|---|
| 0 | — | 0 | 0xFF |
| 1 | 10 | 50 | 0x80 |
| 2 | 11 | 52 | 0x7B |
| 3 | 12 | 53 | 0x78 |
| 4 | 13 | 55 | 0x73 |
| 5 | 14 | 57 | 0x6E |
| 6 | 15 | 59 | 0x69 |
| 7 | 16 | 60 | 0x66 |
| 8 | 17 | 62 | 0x61 |
| 9 | 18 | 64 | 0x5C |
| 10 | 19 | 66 | 0x57 |
| 11 | 20 | 67 | 0x55 |
| 12 | 21 | 69 | 0x50 |
| 13 | 22 | 71 | 0x4A |
| 14 | 23 | 72 | 0x48 |
| 15 | 24 | 74 | 0x43 |
| 16 | 25 | 76 | 0x3E |
| 17 | 26 | 78 | 0x39 |
| 18 | 27 | 79 | 0x36 |
| 19 | 28 | 81 | 0x31 |
| 20 | 29 | 83 | 0x2C |
| 21 | 30 | 85 | 0x27 |
| 22 | 31 | 86 | 0x24 |
| 23 | 32 | 88 | 0x1F |
| 24 | 33 | 90 | 0x1A |
| 25 | 34 | 91 | 0x17 |
| 26 | 35 | 93 | 0x12 |
| 27 | 36 | 95 | 0x0D |
| 28 | 37 | 97 | 0x08 |
| 29 | 38 | 98 | 0x06 |
| 30 | 39 | 100 | 0x00 |
