# CS43131_FILTER_OPTIONS — DAC 内插滤波器选项（过采样 / 滚降 / 相位）调研

> 2026-11-17。起因：试听反馈两份固件音色差异明显——「本项目低音多，官方固件高音飘渺」，并怀疑
> 「官方选了某个过采样算法、我们的固件是 NOS（无过采样）」。
> 本文按数据手册 **DS1155F2**（`tempdir/CS43131/CS43131.pdf`，逐页截图在
> `tempdir/CS43131/CS43131_screenshot_full/`）核对：**我们既不是 NOS、也没有"选"任何算法，
> 写的就是芯片复位默认值**；但 CS43131 确实有 **5 种内插滤波响应** 可切，且差异足以解释这种听感。
> 2026-11-17 已实现：`cs43131_set_pcm_filter()` + NVS `dacfilter`（默认 0x02）+
> 设置菜单「音频输出 → DAC 滤波」子菜单 5 档（无过采样 / 线性相位缓降 /
> 线性相位陡降 / 最小相位缓降 / 最小相位陡降）。本文保留调研数据与手册依据。

---

## 1. 一句话结论

| 问题 | 结论 |
|---|---|
| 我们的固件是 NOS 吗？ | **不是**。`0x090000 = 0x02`，其中 bit5 `NOS = 0`（过采样正常开启）。 |
| 官方固件"选了其中一个"可信吗？ | **很可能**。芯片有 5 种响应（快速/慢速滚降 × 低延迟/相位补偿 + NOS），我们用的是默认组合，官方换任何一个都会改变音色。 |
| 默认值是什么？ | `0x090000` 复位默认 = **`0x02`** = 快速滚降 + 最低延迟（最小相位）+ NOS 关 + 高通开 + 去加重关。**我们写的正是这个默认值**（也等于手册 Example 5-7 的示例值）。 |
| 听感差异最可能来自哪一位？ | **bit6 `PHCOMP_LOWLATB`（最小相位 ↔ 线性相位）** 最像"低音多 vs 高音飘渺"；其次是 bit7（快/慢滚降）。NOS 反而会让高音**变暗**（20 kHz 衰减 3.2 dB），与"高音飘渺"矛盾。 |
| 怎么确认官方到底用了哪个？ | 用逻辑分析仪抓官方固件开机时对 I2C1（0x30）的写，看 `0x09 0000` 写了什么。这是我行里最省事的一锤定音办法。 |

---

## 2. 手册依据

### 2.1 §4.8 Filtering Options（p.46）

> "For PCM/TDM mode, the following interpolation filtering options can be selected:
> • Fast roll-off and slow roll-off interpolation filter options.
> • In each option above, both low-latency and normal phase-compensation filtering options can be used.
> • **Nonoversampling (NOS) mode is provided, which minimizes the internal digital processing. Once NOS mode
>   is set, the settings on the above two options are ignored.**"

p.47 接着说明："The combination of the options results in **five** different filter combinations. The
specifications for each filter can be found in Table 3-9, and **response plots can be found in Section 9**."

### 2.2 寄存器 7.5.2 PCM Filter Option，地址 `0x09000`（p.128）

| bit | 名称 | 含义 | 默认 |
|---|---|---|---|
| 7 | `FILTER_SLOW_FASTB` | 0 = **Fast** roll-off；1 = Slow roll-off | 0 |
| 6 | `PHCOMP_LOWLATB` | 0 = **Low-latency**（最小相位）；1 = Phase-compensated（线性相位） | 0 |
| 5 | `NOS` | 1 = NOS 仿真模式（忽略 bit7/bit6） | 0 |
| 4:3 | — | Reserved（**必须写 0**） | 0 |
| 2 | `PCM_WBF_EN` | 宽带平坦模式，**仅 192 kHz 用**；且**必须在 `PDN_HP=1` 时改** | 0 |
| 1 | `HIGH_PASS` | 1 = 高通使能（DC 阻断，−3 dB @ ≈0.86 Hz @44.1k） | **1** |
| 0 | `DEEMP_ON` | 1 = 44.1 kHz 去加重 | 0 |

> 默认整字节 = `0b0000_0010` = **`0x02`**。
> 我们的写入位置：[`cs43131.c`](../main/core/hardware/audio/cs43131.c) 的 `cs43131_apply_full_config()` 里
> `cs43131_write_reg(REG_PCM_FILTER, 0x02)`，注释写的是"快速滤波器 + 低延迟 + 高通使能（默认值）"——**注释是对的**。

### 2.3 Table 3-9 关键数值（Single-Speed = 32/44.1/48 kHz，p.19–p.20）

按 44.1 kHz 换算（手册数值以 Fs 归一化，乘 Fs 即得；下表的 kHz 为折算值）：

| 选项 | Bit7/6 | 通带 −0.01 dB 拐点 | −3 dB 拐点 | Fs/2 处衰减 | 阻带起点 | 阻带衰减 | 群延迟（最小相位/线性相位） |
|---|---|---|---|---|---|---|---|
| Fast + Low-latency（**现状**） | 0 / 0 | 20.0 kHz | 21.3 kHz | 8.44 dB | 24.1 kHz | **110 dB** | 143 µs / — |
| Fast + Phase-comp | 0 / 1 | 20.0 kHz | 21.3 kHz | 8.44 dB | 24.1 kHz | 110 dB | — / 896 µs |
| Slow + Low-latency | 1 / 0 | 18.4 kHz | 21.3 kHz | 6.45 dB | 25.7 kHz | **64 dB** | 127 µs / — |
| Slow + Phase-comp | 1 / 1 | 18.4 kHz | 21.3 kHz | 6.45 dB | 25.7 kHz | 64 dB | — / 782 µs |
| **NOS** | 1 / x | **1.15 kHz** | 19.5 kHz | — | — | — | 61 µs |

**NOS 的杀手数据**：Table 3-9 明确给出 `Passband droop 10 Hz to 20 kHz = **3.2 dB**`（Single-Speed）。
即 44.1 kHz 下 NOS 在 20 kHz 处比 1 kHz 低约 **3.2 dB**（正是 sinc 函数 droop：`sin(πf/fs)/(πf/fs)`，
`f/fs = 0.4535` 时算得 −3.17 dB，与手册吻合）。

> 顺带：NOS 的 droop 随采样率下降——Double-Speed（88.2/96k）只有 **0.73 dB**，Quad-Speed（176.4/192k）只有
> **0.17 dB**（p.20）。也就是**将来若支持 96k，NOS 才真正"能听"**；44.1k 下它是明显偏暗的。

### 2.4 脉冲/阶跃响应（§9.1，p.141）

手册给了 Slow Roll-Off @32k 的实测图（Fig 9-3 / 9-4）：

- **Linear Phase（PHCOMP=1）**：脉冲响应**前后对称**，有预振铃（pre-ringing）。
- **Minimum Phase（PHCOMP=0）**：振铃**全部落在脉冲之后**，无预振铃。

这就是"相位补偿 vs 低延迟"在听感上的真正差别来源（稳态幅频几乎一样），也是
「低音多 / 高音飘渺」最可能的解释（见 §4）。

---

## 3. 五种组合的取值与含义

基值保持 `0x02`（含 HPF），只改 bit7/6/5：

| 名称 | 寄存器值 | 说明 |
|---|---|---|
| Fast + Low-latency（**现状/默认**） | `0x02` | 平坦到 20 kHz、110 dB 阻带、最小相位、延迟最低（143 µs） |
| Fast + Phase-comp | `0x42` | 幅频同 `0x02`，但线性相位、延迟 896 µs、有预振铃 |
| Slow + Low-latency | `0x82` | 18.4 kHz 开始滚降、64 dB 阻带、最小相位 |
| Slow + Phase-comp | `0xC2` | 18.4 kHz 滚降 + 线性相位 |
| NOS | `0x22` | 关掉内插滤波（bit7/6 被忽略），20 kHz 衰减 3.2 dB + 超声镜像 |

⚠ 若以后要写 `PCM_WBF_EN`（仅 192k），必须 `PDN_HP=1` 时改；⚠ bit4:3 保持 0。

---

## 4. 听感映射：为什么"低音多 vs 高音飘渺"不像 NOS

| 现象 | Fast | Slow | NOS | 相位（LL vs PC） |
|---|---|---|---|---|
| 20 kHz 处电平 | 0 dB | ≈−0.3 dB | **−3.2 dB** | 不变 |
| 10 kHz 以上"空气感" | 最足 | 略收 | **明显变暗** | 不变 |
| 阻带残留（24 kHz 以上镜像） | −110 dB | −64 dB | **大（无滤波）** | 不变 |
| 瞬态/振铃 | — | — | — | LL：只有后振铃，攻击感强；**PC：前后对称预振铃，听感更"软/宽松/有空间"** |
| 常见主观描述 | "干净、锐利" | "柔、耐听" | "模拟味、糊、暗" | LL"冲击力强、低频更实" vs PC"声场宽、高音飘" |

**推论**：

1. 「官方高音飘渺」+「我们低音多」**最符合 PC（线性相位）↔ LL（最小相位）的差异**——两者幅频相同，只有相位/群延迟不同，正好能造成"空间感/高频飘"与"低频更厚实"这类主观差别。
2. 若官方是 **Slow roll-off**，高音只会更暗、更"柔"，一般不会被形容成"飘渺"，但也不排除（18.4 kHz 起的缓降有时被听成"柔和的高频延伸"）。
3. 若官方是 **NOS**，高音应该**明显发暗发糊**（−3.2 dB @20 kHz + 镜像），与"飘渺"相反；所以"官方=NOS"的可能性最低，**"我们=NOS"更是与代码事实相反**（bit5=0）。

> 另外一个容易被忽略的混淆项：**音量不同**（Fletcher-Munson）。我们满档只有 −19.5 dB 数字衰减、官方可能不是同一映射；响度差 3~6 dB 就足以让人把"更响"描述成"低音更多"。盲测时必须先对齐响度。

---

## 5. 如何设置（手册给的流程）

### 5.1 上电时（现状做法，保持即可）

在 `PDN_HP=1`（耳机放大器未上电）阶段直接写一次 `0x09000`，无副作用。我们的 init 就是这么做的
（`cs43131_apply_full_config()` 在 HP 上电之后才写 `0x090000`——严格说手册没要求此时 PDN_HP，但
`PCM_WBF_EN` 是要求 PDN_HP 的；如果以后要动 WBF，必须挪到 HP 上电之前）。

### 5.2 运行时切 Fast/Slow 或 LL/PC

`0x090003` 的 `PCM_RAMP_DOWN=1` + `PCM_SZC=soft ramp`（我们的 `0xEC` 已满足）时，手册说明
**滤波模式改变会自动"先静音→切换→再取消静音"**（7.5.5 `PCM_RAMP_DOWN` 描述）。所以理论上直接写
`0x090000` 即可。但为了与 NOS 流程统一、也避免依赖芯片内部时序，建议统一走显式静音路径：

```
1. 0x090003 = (data & 0xEF) | 0x20        // PCM_RAMP_DOWN=0，PCM_SZC=10（软斜坡）
2. 0x090003 |= 0x03                        // 双声道静音
3. 等 150 ms                               // 手册 NOS 流程用的值；按 1 dB/ms 斜坡，-19.5 dB 只需 20 ms，
                                           //   但 150 ms 覆盖任何音量档，统一用它
4. 写 0x090000 = 新值（保持 bit1=1、bit4:3=0）
5. 视需要恢复 PCM_SZC（写回 0xEC 即可）
6. 0x090003 &= 0xFC                        // 取消静音
```

### 5.3 运行时切 NOS（§5.9.1，p.69，手册给的是完整 6 步，必须照抄）

```
1. 0x090003 = (data & 0xEF) | 0x20        // RAMP_DOWN=0 + SZC=10（仅软斜坡静音）
2. 0x090003 |= 0x03                        // 双声道静音
3. 等 150 ms
4. 0x090000 |= 0x20                        // NOS=1（关闭：& 0xDF，见 §5.9.2）
5. 恢复 PCM_SZC 到期望值（我们写回 0xEC）
6. 0x090003 &= 0xFC                        // 取消静音
```

⚠ 与我们现有代码的两个冲突点，实现时必须处理：

1. `audio.c` 的 `AUDIO_STOP_MUTE_WAIT_MS` 只有 **30 ms**，不够 NOS 流程要求的 150 ms；
2. `cs43131_set_mute()` 是"读-改-写 `0x090003`"，而 NOS 流程会临时改 `PCM_SZC`/`RAMP_DOWN`——切换期间不能让别的路径（暂停/切歌/音量）插进来改同一个寄存器，建议切换集中在 `cs43131` 内部完成、并加一个"正在切滤波"标志，或干脆只在**暂停/停止状态**切换。

---

## 6. 建议实现（供后续落地）

### 6.1 驱动层

```c
typedef enum {
    CS43131_FILTER_FAST_LL = 0x02,   /* 默认/现状 */
    CS43131_FILTER_FAST_PC = 0x42,
    CS43131_FILTER_SLOW_LL = 0x82,
    CS43131_FILTER_SLOW_PC = 0xC2,
    CS43131_FILTER_NOS     = 0x22,
} cs43131_filter_t;

esp_err_t cs43131_set_pcm_filter(cs43131_filter_t f);  /* 内部按 §5.2/§5.3 流程，含静音保护 */
cs43131_filter_t cs43131_get_pcm_filter(void);         /* 读回 0x090000 & 0xE2 后映射 */
```

- 上电路径：`cs43131_apply_full_config()` 里把硬编码 `0x02` 换成 `s_filter & 0xE2`（bit1 强制 1，bit4:3 强制 0）；
- 运行时路径：只允许在"已静音/暂停/停止"时调用，或内部自己完成 mute→150ms→写→unmute。

### 6.2 配置与 UI

- 存储：NVS 键 `dacfilter`（config_store 新增 `get/set_dac_filter`，默认 `0x02`）；**默认值必须等于现状**，保证老用户升级后音色不变；
- UI：已落地为 设置菜单 →「音频输出」→「DAC 滤波」子菜单，5 个单选项（点击立即切换
  并持久化）。⚠ 演变：2026-12-13 曾从设置菜单删掉、只留在播放设置页的「输出设置」弹窗里，
  同一天又把弹窗整体搬回设置菜单，最终形态就是本页的子菜单；配置键始终是 `dacfilter`。
- 文档同步：`MULTI_FORMAT_AUDIO.md` 里加一句"DAC 滤波档位见 CS43131_FILTER_OPTIONS.md"。

### 6.3 盲测方案（建议先做这个再决定默认值）

1. 素材：44.1k/16bit 的熟悉曲目（含人声齿音、弦乐泛音、低频鼓点各一首）+ 一段 15 kHz~20 kHz 扫频；
2. 对齐响度（1 kHz 处 ±0.2 dB），避免 Fletcher-Munson 干扰；
3. 5 档 ABX 或强制选择，每人至少 10 轮；
4. 记录："低音厚度 / 高频空气感 / 声场 / 攻击感"四项主观分；
5. 结论以多数人盲听结果为准，再决定默认档（倾向：默认保持 `0x02`，因为它是芯片默认且阻带最好）。

---

## 7. 风险与注意

- **NOS 有代价**：20 kHz −3.2 dB、超声镜像（22.05 kHz 以上）无滤除。对耳放/高音单元不友好（互调风险），且"暗"很可能被误判成"暖/模拟"。若做，建议在 UI 上标注"NOS（实验性）"。
- **Slow roll-off 的阻带只有 64 dB**（Fast 是 110 dB）：44.1k 时 25.7 kHz 以上镜像抑制变差，理论上更容易被下游电路拾取互调。
- **别动 bit4:3（Reserved）和 bit1（HIGH_PASS）**：前者未定义，后者关掉会引入 DC 偏置（虽然 0.86 Hz 高通对音频无害，没有关的理由）。
- **切滤波必须静音**：不静音直接写会出爆音（手册专门给了"先软斜坡静音 150 ms"的流程）。
- **别把"低音多/高音飘"全归给滤波**：还要先排除音量响度差、EQ 是否真的关闭、以及上一轮报告的 16bit 截断（对高频细腻度影响很小，但不是零）。

---

## 8. 参考页码（DS1155F2，本地截图目录 `tempdir/CS43131/CS43131_screenshot_full/`）

| 内容 | 页 | 文件 |
|---|---|---|
| §4.8 Filtering Options（5 种组合的出处） | 46–47 | `CS43131_46.jpeg`、`CS43131_47.jpeg` |
| Table 3-9 滤波特性（快/慢滚降、NOS、群延迟、droop） | 19–20 | `CS43131_19.jpeg`、`CS43131_20.jpeg` |
| §9.1 滤波响应曲线（线性/最小相位脉冲与阶跃） | 141 | `CS43131_141.jpeg` |
| §5.9.1 / §5.9.2 NOS 开关流程 | 69–70 | `CS43131_69.jpeg` |
| 7.5.2 PCM Filter Option（位定义与默认 `0x02`） | 128 | `CS43131_128.jpeg` |
| 7.5.5 PCM Path Signal Control 1（`PCM_RAMP_DOWN`/`PCM_SZC`/`AMUTE`） | 129 | `CS43131_129.jpeg` |
| Example 5-7（PCM 上电流程，示例写 `0x90000 = 0x02`） | 75–83 | `CS43131_75.jpeg` 起 |

---

## 9. 待办

- [ ] 抓官方固件的 I2C 写，确认 `0x090000` 实际值（一锤定音）。
- [x] `cs43131_set_pcm_filter()` + NVS `dacfilter` + 设置菜单 5 档（2026-11-17）。
- [ ] 5 档盲测；有结论后回填本文 §4 的听感表。
