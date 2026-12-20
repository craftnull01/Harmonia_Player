# LVGL 挂起 / 互斥量 死锁风险调查（2026-12）

> **状态：2026-12-04 已实施加固**（方案 A / B / C 部分 / D + 三处越界预防；
> 见文末 §11 实施记录）。屏/亮屏的 UX 决策保持不变。本文记录的是
> 2026-12 排查「双键不亮屏 + 长按两次才开机 + 电量掉 40%」时**顺带发现**的
> 一个**潜在**死锁，它在当次事故中**并未触发**；后续 2026-12-04 的 coredump
> （亮屏重刷时 `lv_draw_sw_image` 之后 4 字节越界写）与本死锁**不是同一现象**，
> 但同属"亮屏深链"路径，故一并做了预防。
>
> 关联文档：`ideas_and_exps/DONE_PLANS.md` #63（已加固；E 看门狗可选未实施）、
> `ideas_and_exps/PMU_RTC_DRIVERS.md`
> （PMU 侧结论）、`ideas_and_exps/reference_docs/hardware_v1.md`（GPIO61 = 下键/BOOT strap）。

---

## 1. 结论摘要

1. `lvgl_port_suspend()` 是**裸 `vTaskSuspend()`**，不检查 LVGL 任务是否持有
   `lvgl_mux`。一旦挂起时 LVGL 正在 `lv_timer_handler` 里持锁，**互斥量会跟着
   任务一起被冻住**。
2. `power_service_do_screen_on()` 的顺序是 **先 `lvgl_port_lock()`、后
   `lvgl_port_resume()`**。如果上一条发生，亮屏路径会**永久等在 `lvgl_mux` 上**，
   `display_sleep_exit()` 永远执行不到。
3. 正常路径（deep_worker、Core0、prio 6）恰好不会触发：`screen_off` 是
   "持锁 → 睡屏 → 解锁 → suspend"，同核高优先级保证解锁和挂起之间 LVGL 跑不进来。
   **但这条安全性依赖的是调度巧合，不是 API 保证**。
4. 只要出现下面任一条件，就会退化成永久死锁：
   - `deep_worker_call()` 返回 false（执行器没建起来 / 5 s 超时）→ 内联兜底在
     **Core1 的 `power_svc`** 上执行"解锁 → suspend"，Core0 的 LVGL 会在这条缝里
     抢到锁 → 被冻住；
   - 关机链在 `lvgl_port_suspend()` 之后、`lvgl_port_resume()` 之前卡住
     （SD 卸载 / NVS 提交 / PMU I2C 异常），LVGL 一直挂着锁。
5. 触发后的表现与 2026-12 事故的"三元组"**完全一致**（黑屏、按键全死、320 MHz
   空转耗电、只能靠 PMU 4 s 硬件长按断电），所以当时才会把它当成第一嫌疑。
   但实测（`POWER_TRACE`）两次挂起时 `mux=1`、PMU 软关机成功，**说明当次不是它**；
   当次真因是**关机状态下按双键 → GPIO61（BOOT strap）被拉低 → ROM 下载模式**。

---

## 2. 背景：一次被误判为"死锁"的事故

2026-12 用户报告（三个现象**只会同时出现**）：

- 息屏后（暂停放着超过 10 分钟）按双键不亮屏，像是关机；
- 但"开机"要长按两次，分不清到底开没开；
- 终于开机后发现电量掉了约 40%。

排查时先怀疑"息屏 → 自动关机"这条链死锁。为此临时加了 quickconfig
（`POWER_OFF_ANY` / `FAST_PAUSE_OFF` / `POWER_TRACE`），实测一次完整的
"暂停 → 30 s 息屏 → 60 s 自动关机"：

```
I power_service: screen off & not playing: auto shutdown in 1 min
W power_service: TRACE screen_on: enter (mux=1)
W lvgl_port: resume: lvgl_mux_count=1 (0=pending lock)
W fake_shutdown: TRACE: before LVGL suspend, lvgl_mux_count=1 (0=held)
W fake_shutdown: TRACE: after LVGL suspend, lvgl_mux_count=1 (0=held)
W axp2101: PMU soft power off (0x10[0]=1)
--- 紧接着 COM3 消失（PMU 真的断了 3.3V）
```

**两次挂起时 `mux` 都是 1（锁空闲），软关机写成功、USB 串口随断电消失** ——
这条路径本身是好的，死锁没有发生。

后来真因确认：设备**真关机**时按双键，上键给 PMU 上电、下键把 GPIO61
（ESP32 BOOT strapping）拉低 → SoC 进 **ROM 下载模式**：屏幕永不初始化（黑）、
没有固件（双键无反应）、芯片空转耗电几小时；第一次 4 s 长按只是 PMU 硬件断电，
第二次才是正常开机。PMU 的 `0x27` 又被上一份第三方固件留成了 `0x10`
（ONLEVEL=128 ms），于是"单击就开机"，与死锁无关。

> 结论：**本文的死锁是真实存在的代码缺陷，但不是 2026-12 事故的原因。**
> 它属于"概率低、一旦命中就完全不可恢复"的那类风险，适合作为未来可选加固。

---

## 3. 代码现状：四个危险点

### 3.1 `lvgl_port_suspend()` 不碰锁（核心）

[lvgl_port.c:702](../main/core/ui/lvgl_port.c#L702)：

```c
void lvgl_port_suspend(void)
{
    if (s_tick_pause_start_us < 0) s_tick_pause_start_us = esp_timer_get_time();
    if (s_lvgl_task != NULL) {
        vTaskSuspend(s_lvgl_task);   /* ← 不管 LVGL 是否持有 lvgl_mux */
    }
}
```

FreeRTOS 的互斥量不会因为任务被挂起而自动释放。LVGL 任务每帧在
`lvgl_port_task()` 里 `lvgl_port_lock(-1) → lv_timer_handler() → lvgl_port_unlock()`，
挂起若落在 handler 中间，`lvgl_mux` 就被永久占用，直到有人 `lvgl_port_resume()`。

### 3.2 `power_service_do_screen_on()` 先抢锁、后恢复

[power_service.c:440](../main/core/utils/power_service.c#L440)：

```c
if (lvgl_port_lock(-1)) {          /* ← 若锁被"挂起的 LVGL"持有，这里永久阻塞 */
    display_sleep_exit();          /* ← 面板醒不来 → 黑屏 */
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
    display_set_brightness(config_store_get_brightness());
    lvgl_port_unlock();
}
lvgl_port_resume();                /* ← 要等上面拿到锁之后才执行 */
```

顺序反了：**恢复任务必须在任何 `lvgl_port_lock()` 之前**；或者保证挂起时
LVGL 从不持锁。

### 3.3 `fake_shutdown_run()` 在长窗口后裸挂起

[fake_shutdown.c:195](../main/core/utils/fake_shutdown.c#L195)：

```c
fake_shutdown_ui_show(msg);        /* 最后一次 unlock */
player_controller_save_last_position();
config_store_flush_pending(true);  /* NVS */
mp3_player_stop();                 /* 最多等 1 s */
audio_shutdown();                  /* CS43131 150 ms + I²C */
lvgl_port_suspend();               /* ← 这期间 LVGL 一直在正常跑帧 */
```

从最后一次解锁到 suspend 至少几百毫秒，LVGL 有很高概率正处在
`lv_timer_handler` 里（`POWER_TRACE` 实测该点 `mux` 可能是 0）。**正常关机时
这无所谓（马上断电）；但关机失败路径会先 `lvgl_port_resume()` 再取锁，
所以这里单独看是"侥幸安全"**——它真正的问题是给路径 B 提供了种子。

### 3.4 `s_mux` 跨 `deep_worker_call()` 持有 + 内联兜底

[power_service.c:475](../main/core/utils/power_service.c#L475) /
[power_service.c:498](../main/core/utils/power_service.c#L498)：

```c
xSemaphoreTake(s_mux, portMAX_DELAY);
s_screen_off = true;
if (!deep_worker_call(power_service_do_screen_off, (void *)1)) {
    power_service_do_screen_off(NULL);   /* ← 内联！可能在 Core1 / PSRAM 3KB 栈上 */
}
xSemaphoreGive(s_mux);
```

- `s_mux` 全程持有（最长 `DEEP_WORKER_TIMEOUT_MS` = 5 s，[deep_worker.c:48](../main/core/utils/deep_worker.c#L48)）；
- 兜底路径把**整条深链**（含 `lv_refr_now` 全屏重刷，需 ~12KB 栈）跑在调用方
  3KB/4KB 栈上；
- 更关键的是：如果调用方是 `power_svc`（Core1），`do_screen_off` 里的
  "解锁 → suspend" 会跨核，见 §4.2 A。

一旦 `s_mux` 被永久持有，`button_svc` 的所有按键都会卡在
[power_service.c:477](../main/core/utils/power_service.c#L477) / `500` 的
`portMAX_DELAY` 上——这就是"按键全死"的直接原因。

### 3.5 关机链预算与 `deep_worker` 超时贴得太近

`fake_shutdown_run` 最坏约 4.4 s（停播放 1 s + 音频 0.2 s + SD 0.2 s + 提示补时
0.5 s + 断电等待 2.5 s），而 `deep_worker_call` 超时是 5 s。NVS/SD 稍慢就会
超时：调用方打印 "cannot run shutdown chain"、把 `s_shutting_down` 复位，
但**链还在跑**——之后再来一次关机请求就会和它排队/交错。

---

## 4. 死锁成立的精确条件

### 4.1 需要维持的不变量

> **LVGL 任务被 `vTaskSuspend()` 的那一刻，绝不能持有 `lvgl_mux`。**

只要这条成立，`lvgl_port_lock()` 永远能拿到锁；`screen_on` 先锁后 resume 也没问题
（resume 之后 LVGL 自己会去拿锁）。

### 4.2 正常路径为什么暂时没触发

- `power_service_do_screen_off()` 在 deep_worker（**Core0、prio 6**）上跑：
  持锁睡屏 → 解锁 → suspend。解锁时若 LVGL（Core0、prio 2）在等锁，它会被唤醒，
  但**低优先级不会抢占**；deep_worker 在下一个语句就把它挂起了（此时它还没真正
  拿到锁）。"同核 + 高优先级"是这条路径唯一的安全来源。
- `fake_shutdown_run()` 的失败路径先 `lvgl_port_resume()` 再
  `fake_shutdown_ui_show()`（取锁），所以即使 suspend 冻住了锁，resume 之后也会
  释放。

### 4.3 可触发路径 A：deep_worker 不可用 → 内联兜底跨核

1. `deep_worker_call()` 返回 false（执行器创建失败，或上一个深调用超时 5 s）；
2. `power_service_screen_off()` 在 **`power_svc`（Core1、prio 1）** 上内联执行
   `power_service_do_screen_off(NULL)`；
3. 它持锁 `display_sleep_enter()`、解锁；**Core0 的 LVGL 立刻拿到锁并进入
   `lv_timer_handler`**；
4. Core1 紧接着 `vTaskSuspend(LVGL)` → **LVGL 持锁被冻住**；
5. 之后任何一次亮屏（双键 / 关机前的 `power_service_screen_on()`）都在
   `lvgl_port_lock(-1)` 上永久阻塞；
6. `s_mux` 被调用方一直持有；`button_svc` 的下一次 `screen_toggle` 卡在
   `s_mux` → 所有按键事件停止生成；
7. `deep_worker` 也被卡在 `lvgl_port_lock` → 后续 `deep_worker_call` 全部 5 s 超时
   → 关机链根本走不到 `axp2101_power_off()`。

### 4.4 可触发路径 B：关机链在 suspend 后卡住

1. `fake_shutdown_run()` 在 suspend 时把持锁的 LVGL 冻住（§3.3，概率不低）；
2. 后面的 `sd_card_deinit()` / NVS / PMU I2C 卡住（例如 SD 已掉卡、I²C 总线被
   冻住的任务占着）；
3. `lvgl_port_resume()` 永远执行不到 → 锁永久被占；
4. 与 A 的第 5~7 步相同。

> 注：`axp2101_power_off()` 的 I²C 事务有 100 ms 超时
> （`AXP2101_I2C_TIMEOUT_MS`），所以"PMU 写失败"本身会返回，不会永久卡；
> 但**如果 LVGL 正冻在触摸读的 I²C0 事务里**，这次写就会超时失败，
> 设备停在"关机失败"界面（亮屏）——这是另一条耗电路径，见 §4.5。

### 4.5 触发后的外在表现

| 现象 | 机制 |
|---|---|
| 屏幕黑、不亮 | `screen_on` 卡在 `lvgl_mux`，`display_sleep_exit()` 没执行；`s_screen_off` 已被置 false，双键实际执行的是"关屏" |
| 双键/上键全部无反应 | `button_svc` 卡在 `s_mux`（或它自己卡在 `lvgl_port_lock`），事件不再生成 |
| 长按 4 s 才能断电、要按两次 | 固件不再产生 `UP_LONG`；第一次 4 s 是 PMU 的 OFFLEVEL 硬件断电，第二次才是 ONLEVEL 开机 |
| 电量掉几十 % | 死锁前已 `power_service_apply_freq()` 到 320 MHz；面板 SLEEP IN 但 DAC/耳放、SD、BT 仍上电，空转数小时 |
| 不会自己恢复 | 这些任务都没订阅 TWDT；PMU 也不会因为 SoC 卡死而复位（除非另开 watchdog） |

---

## 5. 实测记录（2026-12-04，debug，COM3）

- 固件：`idfc build -qc POWER_OFF_ANY -qc FAST_PAUSE_OFF -qc POWER_TRACE`
- 场景：暂停 → 30 s 自动息屏 → 60 s 自动关机（插着 USB，强制真断电）
- 关键日志：

```
I (32708) lvgl_port: LVGL task suspended
W (32713) power_service: TRACE screen_off: after suspend, mux=1 (0=held/frozen)
I (34025) PWR: scr_off=1 shutting=0 mux=1 deep=1/0 | LVGL=S btn=B pwr=B dw=B pmu=B
W (136733) fake_shutdown: TRACE: before LVGL suspend, lvgl_mux_count=1 (0=held)
W (136753) fake_shutdown: TRACE: after LVGL suspend, lvgl_mux_count=1 (0=held)
W (137026) axp2101: PMU soft power off (0x10[0]=1)
```

- 结论：当次两次挂起都没冻住锁，PMU 断电成功（串口消失）。**未复现死锁**，
  也说明"息屏 → 自动关机"在正常条件下是可用的。

---

## 6. 现有诊断工具（已加入代码，默认全关；启用需 `-qc`）

| 工具 | 作用 |
|---|---|
| `POWER_TRACE` quickconfig | 每 2 s 打一行 `PWR:`；在 suspend/resume 前后打 `lvgl_mux_count`。`mux=0` 且 `LVGL=S` 就是"锁被冻住"的铁证 |
| `POWER_OFF_ANY` | 忽略充电状态强制真断电、插电也进播放器（否则插着 USB 到不了关机链） |
| `FAST_PAUSE_OFF` | 把"息屏未播放"自动关机从 10 min 缩到 60 s |
| `PWR` 行字段 | `scr_off` / `shutting` / `mux` / `deep=可用/忙` + `LVGL/btn/pwr/dw/pmu` 任务状态（R/r/B/S/D/-） |
| `lvgl_port_mux_count()` | 1=空闲、0=被持有（只读，不加锁） |
| `deep_worker_is_available()/is_busy()` | 区分"执行器没建起来"与"执行器卡死" |
| `fake_shutdown_in_progress()` | 判断关机链是否已进入并卡住 |

**强制复现路径 A**（仅调查用）：临时让 `power_service_screen_off()` 跳过
`deep_worker_call()`、直接内联执行，多试几次息屏/亮屏，观察 `PWR` 行是否出现
`mux=0 + LVGL=S` 后不再变化。⚠ 改完记得恢复，不要留在正式构建里。

启动构建：

```powershell
idfc build -qc POWER_OFF_ANY -qc FAST_PAUSE_OFF -qc POWER_TRACE
idfc flash ; idfc monitor --grep "PWR:|TRACE|shutdown"
```

---

## 7. 修复方案（2026-12-04 已按此实施，见 §11）

### A. 让 suspend/resume 与 `lvgl_mux` 同生命周期（推荐，根治）

- 在 `lvgl_port_suspend()` 内部先 `xSemaphoreTake(lvgl_mux)`、再 `vTaskSuspend`、
  然后 `xSemaphoreGive`；或提供 `lvgl_port_suspend_locked()`，要求调用方已持锁
  （照抄 `boot_flow.c` 的 `charging_screen_off_do` 写法）。
- 这样"被挂起的 LVGL 持锁"从根上不可能；`screen_on` 先锁后 resume 也就安全了。
- 风险：`lvgl_port_suspend` 的调用方（power_service / fake_shutdown / rescan）
  若已持锁会自锁——需要一并改成新 API。

### B. `fake_shutdown_run()` 的挂起用锁包住

- 在 `lvgl_port_suspend()` 前后加锁/解锁（同 `charging_screen_off_do`），
  或等 A 完成后自然安全。

### C. `s_mux` 不跨 `deep_worker_call()`；内联兜底不要跑全屏重刷

- 用"请求中"状态位代替全程持锁；快速连按用状态机串行化。
- deep_worker 不可用时，退化为"直接 `axp2101_power_off()`"或只做最小动作，
  **不要**在 3KB PSRAM 栈上跑 `lv_refr_now`（需要 ~12KB）。

### D. 关机链超时与互斥标志

- 给关机链单独放宽 `deep_worker` 超时（10~15 s）或改成异步投递；
- `s_shutting_down` 由链自己清（现在调用方超时也会清），避免"以为失败、其实还在跑"。

### E. 关机/挂起 watchdog（可选，和"下载模式救援"一起评估）

- 固件级 15 min dead-man（只救固件卡死，刷机不受影响）；
- PMU TWSI watchdog 最长 **128 s**（可救 ROM 下载模式，但刷写必须在 128 s 内完成，
  且复位会清 PMU 寄存器）。是否需要、选哪种，另立计划评估。

---

## 8. 验证清单（改动后）

- [ ] 连续 100 次"双键息屏 → 双键亮屏"，`PWR` 行不得出现 `mux=0 + LVGL=S` 持续；
- [ ] 连续 20 次"息屏 → 1 min 自动关机"，每次 `0x21 soft=1`（串口/下次开机日志）；
- [ ] 强制内联兜底（跳过 `deep_worker_call`）跑 50 次息屏/亮屏，不死锁；
- [ ] 关机失败注入（拔 SD / 占住 I2C）后，设备仍能亮屏、按键仍响应；
- [ ] 充电界面 10 s 息屏 → 按任意键亮屏正常（`charging_screen_off_do` 的持锁
      版本是正确写法，可作为对照）；
- [ ] `MEM: stk:` 里 `LVGL` 高水位无异常下降（新 API 不额外吃栈）。

---

## 9. 相关代码索引

| 位置 | 内容 |
|---|---|
| [lvgl_port.c:702](../main/core/ui/lvgl_port.c#L702) | `lvgl_port_suspend()` 裸 `vTaskSuspend` |
| [lvgl_port.c:727](../main/core/ui/lvgl_port.c#L727) | `lvgl_port_resume()` |
| [lvgl_port.c:63](../main/core/ui/lvgl_port.c#L63) | `lvgl_port_mux_count()` 诊断 |
| [power_service.c:396](../main/core/utils/power_service.c#L396) | `power_service_do_screen_off()` |
| [power_service.c:440](../main/core/utils/power_service.c#L440) | `power_service_do_screen_on()`（先锁后 resume） |
| [power_service.c:475](../main/core/utils/power_service.c#L475) | `s_mux` + 内联兜底 |
| [fake_shutdown.c:195](../main/core/utils/fake_shutdown.c#L195) | 关机链裸 suspend |
| [deep_worker.c:48](../main/core/utils/deep_worker.c#L48) | 5 s 超时 |
| [boot_flow.c:552](../main/ui/boot_flow.c#L552) | 已知危险写法的正确示范（持锁 suspend） |

---

## 10. 附记：调查中顺带发现的 SD 卸载错误

同一次关机日志里还有：

```
E SD_HOST: invalid argument: null pointer
E sdmmc_periph: sdmmc_host_deinit(185): failed to delete controller
I sd_card: SD card unmounted, sdmmc host deinit
```

`sd_card_deinit()`（[sd_card.c:155](../main/core/hardware/sd_card.c#L155)）里
`esp_vfs_fat_sdcard_unmount()` 之后再显式 `sdmmc_host_deinit()`，疑似重复反初始化
/ 顺序问题。它不影响 PMU 断电，但会让 SD 卡没有干净地进 Standby，属于独立小 bug，
未在本文展开。

---

## 11. 实施记录（2026-12-04）

### 11.1 方案 A：suspend 与 `lvgl_mux` 同生命周期（已实施）

`lvgl_port_suspend()`（[lvgl_port.c:702](../main/core/ui/lvgl_port.c#L702)）内部判断
"当前任务是否已持锁"：

- **已持锁**（boot_flow 充电界面、fake_shutdown、power_service 的 minimal 路径）：
  直接 `vTaskSuspend`，绝不再 take（同一互斥量会自锁）；
- **未持锁**（power_service 的"先解锁再 suspend"、rescan）：
  先 `lvgl_port_lock(-1)` 把 LVGL 从 `lv_timer_handler` 里赶出来 →
  `vTaskSuspend` → `lvgl_port_unlock()`。

这样"被挂起的 LVGL 持锁"从根上不可能，`screen_on` 先锁后 resume 也安全。
拿不到锁时（理论不发生）跳过挂起并打 ERROR，绝不带着锁冻死。

### 11.2 方案 B：fake_shutdown 显式持锁挂起（已实施）

`fake_shutdown_run()` 的 suspend 改为 `lock → suspend → unlock`，与
`charging_screen_off_do` 的正确写法一致。

### 11.3 方案 C（部分）：兜底不跑深链 + `s_mux` 短超时（已实施）

- `power_service_screen_off()`：`deep_worker` 不可用时只调
  `display_sleep_enter()` + `lvgl_port_suspend()`（**不调 esp_pm_configure**，
  CPU 维持 320MHz），避开历史 2KB 栈爆栈的跨核 CCOMPARE 调用；
- `power_service_screen_on()`：`deep_worker` 不可用时**不**执行
  `display_sleep_exit + lv_refr_now`（12KB 栈需求），保持 `s_screen_off=true`
  等下一次按键重试；
- `s_mux` 取锁从 `portMAX_DELAY` 改为 **300ms 超时**：上一个深链卡住时丢弃
  本次请求并打 WARN，`button_svc` 不会再被永久冻结（"按键全死"的直接来源）。
  s_mux 仍跨深调用持有以串行化正常切换（保留快速连按语义）。

### 11.4 方案 D：关机链超时与 busy 标志（已实施）

- 新增 `deep_worker_call_timeout(fn, arg, ms)`；`deep_worker_call()` 是其
  默认 5s 的包装；
- 关机链 / 进充电界面链改用 **15s**；
- 超时返回 false 时不再无条件清 `s_shutting_down`：执行器不存在
  （`!deep_worker_is_available()`）才清，否则视为"链可能仍在跑"，由链自己清，
  避免两条关机链交错。

### 11.5 越界写预防（针对 2026-12-04 coredump）

**背景（这次 coredump 是什么时候、怎么来的）**：2026-12-04 用户用 esptool
刷入第三方作者的 `sgl_local_s31_flash_fonts_full_0x0.bin` 做对比测试，随后
刷回本项目 `81c7659` 固件并恢复 NVS 备份；约 10 分钟后用户报告"似乎出现了
一次死机"。当时没有接串口，panic 文本没有留下，只能靠 coredump 分区反推
——这也是为什么本节把"提取 + 解析"的方法一并记下来。

**提取与解析（下次遇到死机照此操作）**：

```powershell
# 1) 读 coredump 分区（本项目分区表：coredump @0xC00000，1MB）
python -m esptool -p COM11 -b 921600 read-flash 0xC00000 0x100000 backup\coredump.bin

# 2) 解析：ELF 必须是崩溃固件那一份（否则栈回溯会错位）；
#    IDF 6 的 esp-coredump 找不到 gdb 会报 "GDB executable not found"，
#    需要 --gdb 显式指定 riscv 工具链里的 gdb
esp-coredump info_corefile -c backup\coredump.bin -t raw `
  -g 'C:\Espressif\tools\riscv32-esp-elf-gdb\17.1_20260402\riscv32-esp-elf-gdb\bin\riscv32-esp-elf-gdb.exe' `
  build\debug\FakePodNanoNightPlayer.elf
```

- 有效镜像 16,576 B（分区其余为 0xFF），`Crashed task` = `deep_worker`；
- ⚠ 拿到后要**尽快**读：下一次 panic 会覆盖 coredump 分区；
- 本次的原始镜像与解析输出保留在 `backup/coredump_20261204.bin`、
  `backup/coredump_info.txt`，方便以后比对。

**结论**：`deep_worker` 在 `power_service_do_screen_on` 的
`lv_refr_now` 里，`lv_draw_sw_image` 返回后 `draw_sw_unit->task_act` 已被写成
像素值 `0x4cbac000`（不在 `SOC_EXTRAM 0x50000000~0x54000000`），
`sw a4,80(a5)` 触发 Store access fault。

**为什么只做预防、不追单点根因**：用户随后做了大量"反复亮屏/息屏/息屏切歌
再亮屏"实验（含 `POWER_TRACE`），均未复现；结合只有一次样本，判定为低概率
越界写，优先用"栈路径加固 + 三处入口校验"把风险压下去，而不是继续追一个
无法稳定复现的写入点。三处预防：

1. `power_service_do_screen_on()`：`lv_scr_act()` 为空时跳过整屏重刷；
   `CONFIG_MEM_TRACE` 构建下重刷后调用
   `heap_caps_check_integrity_all(true)`，堆元数据被写坏时立刻报错；
2. `cover_jpeg.c: cover_fill_image()`：校验 w/h/buf 与 32 位字节数，
   挡住"描述符尺寸与实际缓冲不一致"这一类越界写源头；
3. `lvgl_mem.c: lvgl_mem_alloc()`：拒绝 >64MB 的分配（尺寸计算溢出的典型
   症状），避免把堆分配成离谱大小后再踩内存。

### 11.6 验证

- 编译：`idfc build -t debug` 通过，无新增 warning；
- 启动：`idfc monitor --wait-for "App started"` 正常，曲库/封面/断点续播恢复；
- **息屏/亮屏**：真机 5 轮双键息屏→亮屏全部正常，无 `state mux busy`、
  无 `deep_worker unavailable`、无堆完整性报错（`build/monitor_verify.log`）；
- **`POWER_TRACE` 专项**（`idfc build -qc POWER_TRACE` 构建）：
  ```
  TRACE screen_off: before suspend, mux=1
  LVGL task suspended
  TRACE screen_off: after suspend, mux=1     ← 挂起后锁空闲，未冻住
  TRACE screen_on: enter (mux=1)
  TRACE screen_on: lock released, resuming LVGL (mux=1)
  LVGL task resumed
  ```
  只有一次 2 s 采样撞上 LVGL 正常持锁跑帧的瞬间（`mux=0 + LVGL=r`），
  不是 `mux=0 + LVGL=S` 的病态，符合预期（`build/monitor_trace.log`）；
- 验证后已重建并烧回默认 debug 构建。

**关机链实测（2026-12-04）**：

- 长按关机（未插线、无串口日志）：用户实测行为正常（黑屏断电）；
- 超时自动关机（`-qc POWER_OFF_ANY -qc FAST_PAUSE_OFF -qc POWER_TRACE`，
  暂停 → 不操作）：
  ```
  I (62771) display: display sleep in (screen off)              ← 30s 自动息屏
  I (62814) power_service: screen off: AMOLED sleep in, LVGL suspended
  I (63831) power_service: screen off & not playing: auto shutdown in 1 min
  W (124072) power_service: screen off & not playing for 1 min, PMU shutdown
  W (124073) fake_shutdown: === shutdown requested: auto/regular ===
  I (124076) fake_shutdown: screen off, waking up to show shutdown message
  I (124441) fake_shutdown: shutdown: UI shown "正在关机...", saving data
  I (124511) cs43131: pop-free power down: mute -> HP -> ASP -> XTAL -> RESET
  I (124691) fake_shutdown: TRACE: before LVGL suspend, lvgl_mux_count=1
  I (124706) lvgl_port: LVGL task suspended (caller held lock)   ← 方案 A/B 生效
  I (124712) fake_shutdown: TRACE: after LVGL suspend, lvgl_mux_count=1
  I (124739) sd_card: SD card unmounted, sdmmc host deinit
  W (124950) axp2101: PMU soft power off (0x10[0]=1)
  --- 串口随断电消失
  ```
  关机链 303ms + 提示补时，PMU 真断电成功（`build/monitor_autooff.log`）。
  ⚠ 中间 PC 驱动重置导致串口断开约 24s，计时与关机结果不受影响。
  ⚠ 关机日志里仍有已知的 `SD_HOST: invalid argument: null pointer` /
  `sdmmc_host_deinit failed`（本文 §10 的独立小 bug，不影响断电）。

**未验证**：方案 E（watchdog）未实施。

---

*本文记录风险、方案与实施；#63 已移入 `DONE_PLANS.md`，仅 E（看门狗）为可选未实施项。*
