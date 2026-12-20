# CS43131 耳机插入检测（HPDETECT）：寄存器研究、极性问题与正式功能

> 2026-12-06 实验记录，2026-12-11 落地为正式功能（运行时开关 + 设置页状态 +
> 开机/播放中自动暂停）。实验代码最初在一个未入库的分支上完成，本文件是
> 合入 `master` 后的最终说明。
>
> 结论先行：
> 1. **插入状态在 `0x0D0001`（HP Status）的 bit6 `HPDETECT_PLUG_DBC`**；
>    `0x0D0000`（HP Detect）只是检测电路的配置（使能 / 反相 / 去抖时间）。
> 2. **本板插座检测脚的极性与数据手册假设的正好相反**，必须置
>    `HPDETECT_INV=1`（0x0D0000 写 `0xEA` 而不是 `0xCA`），否则插拔状态会反。
> 3. 本板 CS43131 的 INT 引脚没有接到主控 GPIO，所以只能 **I²C 轮询**；
>    实测 200ms 轮询 + 250ms 双向去抖，插拔都能在 ~0.5s 内正确上报。
> 4. 正式功能**默认关闭**（部分机器插座生产公差较大，检测可能不可靠）；
>    关闭时代码层视为"耳机始终插入"，设置页同时隐藏耳机状态条目。

---

## 1. 寄存器结论速览

| 地址 | 名称 | 访问 | 关键位 | 作用 |
|---|---|---|---|---|
| `0x0D0000` | HP Detect | R/W | `[7:6]` HPDETECT_CTRL、`[5]` HPDETECT_INV、`[4:3]` 上升去抖、`[2:1]` 下降去抖 | **配置**检测电路；默认 `0x04`（CTRL=00 关闭、下降 500ms、上升 0ms） |
| `0x0D0001` | HP Status | R/O | `[6]` HPDETECT_PLUG_DBC、`[5]` HPDETECT_UNPLUG_DBC | **插入状态就在这里**：bit6=1 已插入、bit5 是反相的去抖状态；默认 `0x00` |
| `0x0F0000` | Interrupt Status 1 | R/O | `[6]` plug、`[5]` unplug、`[7]` DAC_OVFL、`[4:0]` XTAL/PLL/PDN 事件 | 插拔**事件**的 sticky 位，读一次清；本板 INT 未接，故未使用 |
| `0x0F0010` | Interrupt Mask 1 | R/W | `[6]` plug、`[5]` unplug，默认全 `1`（masked） | 只有接了 INT 才有意义 |

数据手册章节：§4.5.1 Headphone Presence Detect、§7.5.11 HP Detect（p.131）、
§7.5.12 HP Status（p.132）、§7.6.1 Interrupt Status 1（p.134）、
§7.6.6 Interrupt Mask 1（p.137）、Example 5-17（p.94）。

### 1.1 0x0D0000 的位定义（手册 p.131）

| 位 | 名称 | 取值 | 说明 |
|---|---|---|---|
| 7:6 | HPDETECT_CTRL | `00` 关闭（默认）/ `11` 使能 | 关闭时检测数字电路掉电，**状态寄存器不更新**（plug/unplug INT 也会被清） |
| 5 | HPDETECT_INV | 0 不反相（默认）/ 1 反相 | 把检测电路的输出取反；**本板必须置 1**（见 §2） |
| 4:3 | HPDETECT_RISE_DBC_TIME | 00=0ms、01=250ms、10=500ms、11=1.0s | 上升沿（反相后的拔出）去抖 |
| 2:1 | HPDETECT_FALL_DBC_TIME | 00=0ms、01=250ms、10=500ms（默认）、11=1.0s | 下降沿（反相后的插入）去抖 |
| 0 | — | 0 | 保留 |

### 1.2 0x0D0001 的位定义（手册 p.132）

| 位 | 名称 | 含义 |
|---|---|---|
| 6 | HPDETECT_PLUG_DBC | 插入去抖状态；置了 INV 后 1 = 条件成立（本板修正极性后即"已插入"） |
| 5 | HPDETECT_UNPLUG_DBC | 拔出去抖状态；正常时与 bit6 互斥（去抖窗口内可能两个都是 0） |
| 4:0 | — | 保留 |

⚠ 手册 Example 5-17 第 2 步写"Read HP Status register (0xD0001) to clear any
sticky bits"，但 §7.5.12 的字段说明写的是电平语义（"Condition is present"）。
**实测结论：它是电平，不是读清事件**——耳机一直插着时连续轮询 20s，
`0x0D0001` 始终是 `0x40`，没有因为读而被清掉。真正的 sticky 事件位在
`0x0F0000`。

### 1.3 手册假设的检测原理（§4.5.1.2）

- 无插头：HP_DETECT 引脚悬空，被芯片内部弱电流源上拉为高 → 未插入。
- 插入：检测脚短接到 HPOUTA（耳机放大器的 tip），被输出级/钳位拉低 →
  下降沿 → `HPDETECT_PLUG_DBC` 置 1。
- 所以手册的语义是 **"低电平 = 已插入"**；`HPDETECT_INV` 就是留给
  "插座检测脚接反"的平台用的。

---

## 2. 关键发现：本板极性是反的

### 2.1 实测数据（2026-12-06，FakePodNano Pro / ESP32-S31）

| 物理状态 | `0x0D0001`（INV=0） | `0x0D0001`（INV=1，最终方案） | 说明 |
|---|---|---|---|
| 耳机**插着** | `0x20`（bit6=0, bit5=1） | `0x40`（bit6=1, bit5=0） | INV=0 时被误判为"未插入" |
| 耳机**拔着** | `0x40`（bit6=1, bit5=0） | `0x20`（bit6=0, bit5=1） | INV=0 时被误判为"已插入" |
| 刚好拔出的瞬间 | — | `0x00` | PLUG_DBC 立即清 0，UNPLUG_DBC 还要等 250ms 上升去抖才置 1，是过渡态 |

> 表中"拔着 / INV=1 = 0x20"由 INV 语义与"插着 / INV=0 = 0x20"的实测对称推出
> （拔出一侧的日志在 250ms 去抖窗口内读到的是过渡态 `0x00`，没有直接采到
> 稳定的 `0x20`）。其余三格都是真机直接读到的初始值。

### 2.2 为什么反

手册假设"插入 → 检测脚短接到 tip → 低电平"。本板插座的检测脚接法相反：
**插入时引脚为高、空插时被插座开关拉低**，于是 INV=0 时 PLUG_DBC 的"1"
对应的是拔出。用芯片自带的 `HPDETECT_INV=1` 在检测电路内部先翻一次，
比在软件里取反更干净——之后 `PLUG_DBC=1` 始终表示"已插入"，与手册、
Example 5-17 的语义完全一致。

最终写 `0x0D0000 = 0xEA`：
`CTRL=11`（0xC0）+ `INV=1`（0x20）+ `RISE=01`（0x08）+ `FALL=01`（0x02）。

### 2.3 为什么用 250ms/250ms 而不是手册默认的 500ms/0ms

手册默认上升 0ms：插入瞬间的机械抖动会立刻产生一次"拔出"边沿，
容易误报。两个方向都取 250ms 可以滤掉抖动；配合轮询，最坏 ~450ms
确认一次变化，对"插拔提示 / 自动暂停"这类功能足够。

### 2.4 为什么只能轮询

`hardware_v1.md` 的 CS43131 引脚表里只有 I²S、RESET、I²C，没有 INT；
全项目也没有第二份 HPDETECT 相关接线记录。因此：
- 不能用 `0x0F0000` 的中断 + INT 脚唤醒；
- 只能读 `0x0D0001`（400kHz I²C 下单次读 <1ms，CPU 开销可忽略）；
- 如果以后硬件把 INT 接到主控 GPIO，可以改成中断 + 读 `0x0F0000` 清 sticky，
  功耗和实时性都更好。

---

## 3. 最终实现（2026-12-11 合入 master）

### 3.1 驱动层：`main/core/hardware/audio/cs43131.[ch]`

1. **`cs43131_apply_full_config()` 末尾**打开检测：
   ```c
   cs43131_read_reg(REG_HP_STATUS, &scratch);   // 手册例程：先读一次清残留
   cs43131_write_reg(REG_HP_DETECT, 0xEA);      // CTRL=11 + INV=1 + 250/250ms
   ```
   这一步与设置开关无关，**芯片侧检测始终使能**（浮空脚约 2.91µA，
   可忽略），设置里的开关只在软件层决定是否采纳该状态。

2. **公开 API**：
   ```c
   esp_err_t cs43131_hp_detect_read(bool *plugged);
   uint32_t  cs43131_hp_detect_settle_left_ms(void);
   ```
   读 `0x0D0001`，返回 `bit6 != 0`。DAC 未初始化（关机/复位中）返回
   `ESP_ERR_NOT_FOUND`，不产生 I²C 流量。**刚初始化后 300ms 内也返回
   `ESP_ERR_NOT_FOUND`**：检测电路使能后状态位要经过 250ms 去抖窗口才可靠，
   窗口内读到默认 0 会被误判成"未插入"。开机检查若落在窗口内，先用
   `cs43131_hp_detect_settle_left_ms()` 等剩余时间（2026-12-11 实测：音频
   初始化到播放器初始化约 400ms，本来就在窗口外；此前把窗口设成 600ms 导致
   开机检查被当成"已插入"，先播起来、5 秒后才被暂停——用户反馈的正是这个）。

3. 没有常驻轮询任务：读操作由上层按需发起（设置页 1s、播放控制器 5s），
   比实验分支的 200ms 常驻任务省一次任务栈与无用日志。

### 3.2 音频层封装：`main/core/hardware/audio/audio.[ch]`

```c
bool audio_hp_is_plugged(void);          // 采纳设置开关；关闭/读取失败 → true
bool audio_has_valid_audio_output(void); // 关闭 || 已走蓝牙 || 耳机插着
```

- 设置关闭（默认）：`audio_hp_is_plugged()` 直接返回 true（**代码层视为
  耳机始终插入**），不产生 I²C 流量；
- 设置开启：读芯片；DAC 未就绪 / 去抖窗口内 / I²C 失败一律按"已插入"
  处理——检测不可用不应该导致误暂停；
- `audio_has_valid_audio_output()` 是需求里的统一封装：只有
  "设置开启 + 未走蓝牙 + 耳机已拔出" 才返回 false。蓝牙判断用 audio 层
  自己的 `s_bt_active`（`audio_bt_output_enable/disable` 维护），不反向依赖
  `bt_service`。

### 3.3 配置：`main/core/storage/config_store.[ch]`

- 全局键 `hpdetect`（u8，0=关默认 / 1=开），不进配置槽位；
- `config_store_get_hp_detect()` / `config_store_set_hp_detect()`；
- 默认关：部分机器插座生产公差较大，检测可能不可靠。

### 3.4 播放控制：`main/core/player/player_controller.c`

1. **开机**：`player_controller_init()` 里先等检测去抖窗口结束，再检查一次：
   ```c
   if (config_store_get_hp_detect()) {
       uint32_t settle_ms = cs43131_hp_detect_settle_left_ms();
       if (settle_ms > 0) vTaskDelay(pdMS_TO_TICKS(settle_ms + 10));
   }
   const bool boot_output_invalid = !audio_has_valid_audio_output();
   const bool start_paused = resume_paused || boot_output_invalid;
   ```
   无效时按"关机前已暂停"同样处理：恢复上次歌曲/上次播放位置后投递
   `CMD_PAUSE`（无上次记录时播第一首后也立即暂停）。功能关闭时
   `boot_output_invalid` 恒 false，默认行为完全不变。
   ⚠ 这一步必须在**投递第一首播放命令之前**完成，否则会出现"先播起来、
   5 秒后才停"。
2. **播放中**：控制器任务队列空闲（每 500ms 超时）时累计计时，每 **5 秒**
   采样一次输出有效性，**只在 有效→无效 的边沿暂停**（用户 2026-12-11 要求）：
   ```c
   const bool output_valid = audio_has_valid_audio_output();
   if (s_output_valid_last && !output_valid &&
       mp3_player_get_state() == MP3_STATE_PLAYING) {
       player_cmd_pause();
   }
   s_output_valid_last = output_valid;
   ```
   基线 `s_output_valid_last` 在开机检查时建立。效果：
   - 拔掉耳机：一次边沿 → 暂停一次；
   - 蓝牙播放中拔耳机：输出仍有效 → 不暂停；
   - 断开蓝牙（耳机未插）：有效→无效 → 暂停；
   - 拔掉自动暂停后**手动再播放**：状态一直无效，没有新边沿 → 不会被反复
     暂停（用户明确要求）。
   功能关闭时函数恒 true，相当于没有这段逻辑。

### 3.5 设置页：`main/ui/settings/settings_page_playback.c`

播放设置页新增两行（不加大段说明文字，用户 2026-12-11 要求页面简洁）：
- 「耳机拔出检测」：点击切换，右侧 开/关；
- 「耳机状态」：已插入（黄）/ 未插入（灰），**约 1 秒刷新一次**；
  功能关闭时整行隐藏（`LV_OBJ_FLAG_HIDDEN`，flex 布局自动让位）。

轮询用 LVGL 定时器（`lv_timer_create`，1000ms）。设置菜单是懒加载且常驻，
定时器只在首次构建本页时创建一个；`settings_menu_hide` 时 `lv_timer_pause`、
`show` 时 `resume + ready`，页面若被销毁还有 `LV_EVENT_DELETE` 兜底
`lv_timer_delete`。回调里再判 `s_visible` 与当前页，非播放设置页不做 I²C 读。

### 3.6 改动文件清单

| 文件 | 改动 |
|---|---|
| `main/core/hardware/audio/cs43131.c` | `0x0D0000/0x0D0001` 定义、检测配置、`cs43131_hp_detect_read()`（含去抖窗口屏蔽） |
| `main/core/hardware/audio/cs43131.h` | 新增 API 声明 + 寄存器/极性/INT 说明 |
| `main/core/hardware/audio/audio.c` | `audio_hp_is_plugged()`、`audio_has_valid_audio_output()` |
| `main/core/hardware/audio/audio.h` | 上述两个接口声明与语义 |
| `main/core/storage/config_store.c` | 全局键 `hpdetect`、载入、日志、get/set |
| `main/core/storage/config_store.h` | 默认值 `CONFIG_STORE_HP_DETECT_DEFAULT=0` + 接口声明 |
| `main/core/player/player_controller.c` | 开机（等去抖后）检查一次、5s 边沿检测 |
| `main/ui/settings/settings_page_playback.c` | 开关行 + 状态行 + 1s 定时器（暂停/恢复/销毁回收） |
| `main/ui/settings/settings_menu.h` | 播放设置页说明更新 |
| `ideas_and_exps/CS43131_HP_DETECT.md` | 本文 |

---

## 4. 真机验证记录

### 4.1 驱动实验（2026-12-06）

**第一次实现（INV=0，0xCA）**：耳机插着时启动读到 `0x20`，日志却报
`UNPLUGGED`——与用户观察一致，**极性反了**。

**修正（INV=1，0xEA）**：

```
I (1749) cs43131: HP detect poll task started (200 ms)
I (2349) cs43131: HP detect: PLUGGED initial (0x0D0001=0x40)
I (6184) cs43131: HP detect: UNPLUGGED (0x0D0001=0x00)
I (14992) cs43131: HP detect: PLUGGED (0x0D0001=0x40)
I (24607) cs43131: HP detect: UNPLUGGED (0x0D0001=0x00)
I (35531) cs43131: HP detect: PLUGGED (0x0D0001=0x40)
```

- 插着启动：`0x40` → `PLUGGED initial`（正确）；
- 拔出：`0x00`（过渡态）→ `UNPLUGGED`；
- 插回：`0x40` → `PLUGGED`；
- 连续两轮插拔都正确，无抖动误报。
- 静置 20s（耳机插着）无任何多余日志，说明状态稳定、读操作不会清掉状态位。

### 4.2 正式功能（2026-12-11 用户真机验证）

已确认（2026-12-11 用户真机验证）：
1. 设置 → 播放设置：「耳机拔出检测」默认显示"关"，且没有「耳机状态」行；
2. 打开后状态行出现，插着显示"已插入"、拔出显示"未插入"，约 1s 内更新；
3. 关闭后状态行立即消失；
4. 开启 + 播放中拔出耳机：暂停（边沿触发，只停一次）；
5. 开启 + 蓝牙耳机连接中拔出有线耳机：**不暂停**；
6. 断开蓝牙连接（耳机未插）：暂停；
7. 拔掉耳机自动暂停后**手动再播放**：不会被反复暂停；
8. 开启 + 未插耳机开机：**一开始就不播放**（开机检查等到去抖窗口结束后
   再做，不再先播 5 秒再停）；
9. 开启 + 插着耳机开机：正常自动播放。

大信号/高音量下播放中插拔的稳定性尚未专门压测，边界见 §5。

---

## 5. 已知边界与后续

1. **播放中的稳定性**：实验阶段的验证主要在开机/静音状态下完成。手册说
   耳放运行时检测脚跟随输出信号并"被输出级拉到阈值以下"，理论上仍可检测；
   正式功能合入后需要补一轮"大信号/高音量下播放中拔插"的真机验证。
2. **插入延迟**：插入侧要等 250ms 去抖 + 最多 1s（设置页）/ 5s（暂停检查）；
   拔出侧 `PLUG_DBC` 立即清 0。对"拔耳机自动暂停"足够。
3. **INT 未接**：若硬件改版把 INT 接到 GPIO，应该改成中断驱动
   （读 `0x0F0000` 清 sticky），比轮询省电且实时。
4. **蓝牙优先**：当前判定是"未走蓝牙才检查耳机"，蓝牙连接/切换的瞬间
   `s_bt_active` 可能短暂为 false；由于检查周期是 5s，实际影响可以忽略。
5. **默认关闭**：生产公差较大的机器检测可能不可靠，所以不做默认开启；
   用户可在播放设置里自行打开并观察状态行是否稳定。
