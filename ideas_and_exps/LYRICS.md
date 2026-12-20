# 歌词解析、播放页歌词层与实时串口打印

> 2026-12-04 第一版：固件内解析标准 LRC，按播放进度把当前歌词实时打印到串口。
> 2026-12-11 起**优先读音频文件内置歌词**（ID3v2 USLT/SYLT、Vorbis comment、©lyr），
> `.lrc` 文件退为回退链，见 §10。
> 本文记录格式边界、数据结构、线程模型、真机实测数据与后续播放页接入计划。

## 1. 需求与查找顺序

歌曲示例与查找顺序（同一首歌最多命中一处）：

| 优先级 | 歌曲 | 歌词来源 |
|---|---|---|
| 1 | `/sdcard/musics/夜曲.mp3` | **音频文件内置标签**（USLT/ULT、SYLT/SLT、TXXX；FLAC/OGG 的 Vorbis comment；M4A 的 ©lyr） |
| 2 | `/sdcard/musics/夜曲.mp3` | `/sdcard/musics/夜曲.lrc` |
| 3 | `/sdcard/musics/夜曲.mp3` | `/sdcard/.ecov/musics/夜曲.lrc` |

- 内置歌词先提取并归一化成 UTF-8 LRC 文本，再走**同一套**解析（时间标签/双行/
  `[offset:]`/排序/统计）——显示逻辑完全没变。
- 内置歌词**解析不出时间标签**（纯文本 USLT 很常见）或编码非法时，自动回退 `.lrc`，
  不会把已有的 `.lrc` 顶掉；标签读取失败（损坏/超限）同样只回退、不报错。
- `.lrc` 之间：同目录优先；只有"文件不存在"才回退 `.ecov`，存在但损坏不回退（避免掩盖问题）。
- 构造方式：去掉歌曲扩展名（最后一个 `.`，隐藏文件不算），`.ecov` 路径保留相对目录：
  `/sdcard/<rel>/<stem>.mp3` → `/sdcard/.ecov/<rel>/<stem>.lrc`。
- `.npd` 是元数据（标题/封面/增益），与歌词无关；设备上的实际文件名是 `<stem>.mp3.npd`。

## 2. 数据结构（PSRAM）

解析后**不复制歌词文本**：整个 `.lrc` 读入 PSRAM 后原地按行切分，条目只保存
"文本池偏移 + 长度"。

```c
typedef struct {
    uint32_t time;        /* 起始时间 ms，已应用 [offset:] 且钳到 >=0 */
    uint32_t off_line1;   /* line1 相对 text 池的字节偏移 */
    uint32_t off_line2;   /* line2 偏移（len_line2==0 时无意义） */
    uint16_t len_line1;   /* line1 字节长度（0 = 空行） */
    uint16_t len_line2;   /* line2 字节长度（0 = 单行） */
} lyrics_line_t;          /* 16 字节 */
```

- 字段顺序是刻意设计：若按 `time/off1/len1/off2/len2` 排列，`off_line2` 的 4 字节
  对齐会插入 2 字节 padding，结构体变成 20 字节；现在 16 字节，**8192 条 = 128KB**
  （原顺序 160KB，省 32KB）。
- 文本池 = 读入的 `.lrc` 原文（≤256KB，去掉 BOM），每行在换行/斜杠处原地写 `'\0'`。
  行内可能有多个时间标签共享同一段文本（正常 1 个，双语歌词偶见 2 个）。
- `lyrics_t` 保存 `lines/count/text/text_size/offset_ms/flags/path/stats`；`lyrics_free`
  统一释放，失败路径也保证清零。

内存上限：文本 256KB + 条目 128KB ≈ 384KB PSRAM；小歌词（3KB/50 条）实际约 4KB。

## 3. 解析规则

### 3.1 文件与编码

- 只接受 UTF-8；严格校验：拒绝 NUL、overlong、UTF-16 代理区、>U+10FFFF。
- 支持 UTF-8 BOM（读入后 `memmove` 去掉，`flags.bom` 记录）。
- 支持 LF 与 CRLF（解析时去掉行尾 `\r`，`flags.crlf` 记录）。
- 文件 0 字节 / >256KB 拒绝；条目 >8192 拒绝（不输出半份歌词）。

### 3.2 时间标签

支持 `[mm:ss]`、`[mm:ss.x]`、`[mm:ss.xx]`、`[mm:ss.xxx]`，也接受 `[mm:ss:xx]`：

- 分钟 1~3 位（`[99:00.00]` 这种"纯音乐"占位合法）；秒 1~2 位且必须 `< 60`。
- 小数 1~3 位：2 位按**厘秒**（×10ms），3 位按毫秒，1 位按 100ms，无小数按 0。
- 一行可带多个连续时间标签（`[00:01.00][00:05.00]text`），每个标签生成一条；
  单行最多接受 8 个，超出忽略。
- 非时间标签（`[ti:]`/`[ar:]`/`[al:]`/`[by:]`/`[id:]`/`[length:]` 等）整行忽略。
- `[offset:±N]` 是整份歌词的毫秒偏移（正=延后），所有条目统一相加并钳到 `>=0`；
  取最后一个 offset 标签。示例文件 `[offset:-800]` 已覆盖。

### 3.3 双行歌词（原文 + 翻译）

两条规则，结果都是 `len_line2 != 0`：

1. **同时间戳两条**：排序后相邻且 `time` 相同，前一条单行、当前条非空 →
   当前条 line1 作为前一条 line2。
2. **单条中间 " / "**：斜杠两侧都至少有一个空格/制表符，且两侧都非空 →
   拆成 line1/line2。只拆第一个符合条件的斜杠；`AC/DC` 这类无空格斜杠不拆。

边界处理：

- 空文本、全空白、`//`（Q:\MP3Player 有声书/纯音乐用 `//` 占位）都视为空；
  同时间戳的第二条若是空行，直接丢弃，不生成"空翻译"。
- 前一条是空行、当前条有内容 → 用当前内容替换空行（不会出现"空 line1 + 有内容 line2"）。
- 前一条本身已是双行（同时间戳出现第 3 条，异常）→ 当前条另起一条，不静默丢歌词。
- **两行内容完全相同 → 按一行显示**（2026-12-04）：合并/斜杠拆分完成后统一扫描，
  `len_line1 == len_line2` 且 `memcmp` 字节相等时把 `len_line2` 清 0，计入
  `stats.same_line_pairs`。有些歌词把原文重复一遍当翻译（或同时间戳写两条相同行），
  UI 上不再出现上下两行一模一样的字。Q:\MP3Player 语料实测 14 处。
- 空行条目保留（`len1=len2=0`），实时打印为 `<blank>`，供间奏清屏；连续重复空行只留一条。

### 3.4 排序、长度与统计

- 解析时按文件顺序追加，同时检测 `time` 是否递增；**已有序（绝大多数）零排序成本**。
- 乱序时用 `(time << 32 | 原始序号)` 的 64 位 key `qsort`，再按原始序号重建数组，
  保证同时间戳的原文/翻译顺序不被 qsort 打乱（稳定排序）。
- 单行 ≤512 个 UTF-8 字符（按字符截断，不切坏多字节字符）；字节兜底 ≤2048。
  超长行截断并计数，不放弃整份歌词。
- `lyrics_stats_t` 记录：原始条目/合并次数/丢弃数/截断数/多标签行/两位·三位标签数/
  最长行/读文件·解析·排序·合并耗时，供串口摘要与后续诊断。

## 4. 串口调试打印（当前阶段）

歌词系统的核心是**拉取式**的，不主动通知：

- `lyrics_find_at(lyr, pos_ms)`：二分找最后一个 `time <= pos` 的条目，纯查表。
- `lyrics_tick(pos_ms)`：缓存"当前条目 + 上次拉取位置"。pos 仍落在当前条目的
  `[lines[idx].time, lines[idx+1].time)` 区间内时直接返回缓存索引（大多数 100ms
  拉取都走这条，不做二分）；换行/seek/回退等超出区间时才重新二分查找。
  调试开关打开时索引变化才打印。未来播放页的 UI timer 每 100~200ms 调它即可。

串口打印只是一个**普通 100ms 轮询任务**（`CONFIG_LYRICS_SERIAL_LIVE`），
未来播放页不需要它：

```
lyrics_init()                 // player_controller_init 里调用
  └─ 创建 4KB PSRAM 栈任务 lyrics_print（仅调试，Core1，优先级 2，100ms vTaskDelay）
       ├─ 仅当 mp3_player_get_state()==PLAYING
       ├─ pos = mp3_player_get_position_ms()   // 已播放帧数/采样率，毫秒精度
       ├─ lyrics_tick(pos) → 二分最后一个 <= pos 的条目
       └─ 索引变化才打印（双行一起）；暂停/停止不打印
```

- 打印是**纯调试功能**：`CONFIG_LYRICS_SERIAL_LIVE` 控制，release 关闭；后续播放页
  直接调 `lyrics_tick()` / `lyrics_find_at()`，不依赖这个任务。
- 切歌：`lyrics_load_current()` **先摘掉旧歌词**（互斥量内），再读 SD/解析（不持锁，
  几十 ms），最后挂上新歌词并重置 `s_last_index=-1`。这样新播放位置不会拿旧歌词匹配，
  下一次拉取从当前行开始（恢复播放位置/seek 后的歌也能直接对上）。
- seek：位置跳变 → 二分重新定位 → 索引变化即打印新行；回退 seek 也会重新打印。
- 暂停/恢复：暂停时位置冻结、任务跳过；恢复后位置继续，索引不变则不重复打印。
- 摘要：每次加载打印一行
  `loaded <path>: <size>B, <entries> entries (<double> double), read=<us> parse=<us>`，
  不再全量刷屏。
- 线程：`s_lock` 保护 `s_current`/`s_last_index`；`lyrics_tick` 在锁内二分并打印
  （歌词每 2~5 秒一行，UART 6~10ms 不构成瓶颈）。`lyrics_get_current()` 仍是
  **无锁只读快照**，仅供调试；播放页接入时要改成引用计数/双缓冲（见 §7）。
- 任务生命周期：`lyrics_init()` 幂等；`player_controller_deinit()` 调 `lyrics_deinit()`
  停任务（等 2s 自然退出，**不强制删除**：强删可能留下 ESP_LOG 内部锁），然后释放歌词。
- 配置：`CONFIG_LYRICS`（模块总开关，默认 y）；`CONFIG_LYRICS_SERIAL_LIVE`
  （调试串口打印，debug 默认 y，**release overlay 关闭**）。

串口示例（《加州旅馆》，全部为斜杠双行）：

```
I (2654) lyrics: loaded /sdcard/musics/vintage/加州旅馆 - 华语群星.lrc: 2508 B, 35 entries (35 double), read=14271us parse=390us
I (48051) lyrics: [03:17.540] any time of year
I (48051) lyrics:             一年的任何时候,
I (49851) lyrics: [03:20.790] you can find it here
I (49851) lyrics:             你都能找到这里
```

## 5. 真机实测（2026-12-04，debug，COM11）

| 项目 | 数据 |
|---|---|
| 《江南》1778B / 51 条 | 读 SD 27~30ms，解析 285~304us |
| 《加州旅馆》2508B / 35 条全双行 | 读 SD 14ms（热缓存），解析 390us |
| 实时打印 | 每行 6~10ms（115200），平均 CPU 占用 <1% |
| 播放/UI | `fps=62`、`cpu0=2~5%`、`cpu1=14~15%`，与未开歌词时一致 |
| 内存 | `MEM: heap` 稳定 `+0`；调试任务栈 4KB PSRAM，无按曲泄漏 |
| 启动 | `App started` 约 2.49s（含歌词加载+摘要，比无歌词多约 100ms） |
| 双行/斜杠 | 加州旅馆 35/35 条正确拆成原文+翻译 |
| BOM/CRLF | 加州旅馆（BOM+CRLF）解析正常 |
| 两位/三位毫秒 | 江南 51 条两位；Q 盘夜曲 6 条三位，解析逻辑覆盖 |
| seek | 恢复到 3:17 后直接打印 `[03:17.540]`，未打印前面条目 |
| 空行 | 江南 `[00:02.700] <blank>` 正确 |

### Q:\MP3Player 139 个歌词实例统计

- 122 个带 BOM，124 个 CRLF，全部 UTF-8；最长行 274 字节 / 153 字符；最多 337 条。
- 两位小数 6592 个标签，三位 215 个；`" / "` 行 3252 条；同时间戳重复 74 对；
  1 个文件时间戳乱序；2 行含多个时间标签；3 个文件带 `[offset:]`。
- 最大文件 14KB（大悲咒），远低于 256KB 上限。

## 6. 代码位置

- `main/core/music/lyrics.h/.c`：查找链（内置 → 同目录 → `.ecov`）、读文件、UTF-8 校验、
  解析、双行合并、排序、实时打印任务、摘要/全量 dump。
- `main/core/music/embedded_lyrics.h/.c`：内置歌词提取（见 §10）。
- `main/core/audio_decoders/mp4_demux.c`：`mp4_demux_find_lyrics()`（`ilst/©lyr/data`）。
- `main/core/hardware/audio/mp3_player.c`：新增 `mp3_player_get_position_ms()`。
- `main/core/player/player_controller.c`：
  `init → lyrics_init()`；`play_global → lyrics_load_current(path)`（在 `mp3_player_play` 之后，
  按 `config_store_get_lyrics()` 决定加载或卸载）；`deinit → lyrics_deinit()`；
  新增 `CMD_RELOAD_LYRICS` / `player_controller_reload_lyrics()`（开关切换用）。
- `main/Kconfig.projbuild`：`LYRICS` / `LYRICS_SERIAL_LIVE`。
- `main/CMakeLists.txt`：`CONFIG_LYRICS` 时把 `core/music/lyrics.c` 与
  `core/music/embedded_lyrics.c` 加入 PLAYER 源列表；
  `ui/now_playing_lyrics.c` 加入 PLAYER 源列表（`CONFIG_LYRICS` 关闭时提供空实现）。
- `sdkconfig.defaults.release`：关闭 `LYRICS_SERIAL_LIVE`。
- 播放页歌词层/开关的代码位置详见 §7.7。

## 7. 播放页歌词层（2026-12-04 接入）

### 7.1 开关与状态

- 位置：播放设置页（第 4 页）九宫格第 **7** 格；图标 = `ICON_LYRICS`
  （`assets/icons/ic_lyrics.png` 烘成的 PUA 字形 U+E00F，见 `font_icons.h`）。
- 持久化：全局键 `lyrics`（`config_store_get_lyrics/set_lyrics`，默认开），
  **不进配置槽位**。
- 文字规则：
  - 开关关闭 → `歌词关闭`；
  - 开启且 `lyrics_get_state()==LYRICS_STATE_OK` → `歌词开启`；
  - 开启但 `NO_FILE` → `无歌词`；
  - 开启但 `INVALID`（空文件/非 UTF-8/超限/没有时间标签）→ `无效歌词`；
  - 开启但尚未加载（无歌曲）按 `无歌词` 处理。
- 点击只写配置 + `player_controller_reload_lyrics()` 投递命令；控制器任务
  根据开关调用 `lyrics_load_current()` / `lyrics_unload()`。**不在 LVGL 任务里
  同步读 SD**（冷读约 30ms）。切歌路径也按同一开关决定是否解析 `.lrc`。

### 7.2 显隐条件

同时满足才显示并更新，否则隐藏且**不读取播放位置/歌词**：

1. 标题栏/控制栏已隐藏（`s_ui_visible == false`，点击封面或挂机 10s 自动隐藏）；
2. 亮屏（`!power_service_is_screen_off()`；息屏时 LVGL timer 本身就挂起）；
3. 当前停在正在播放页（`main_ui_get_current_tab() == 2`）；
4. 歌词开关打开；
5. `lyrics_get_state() == LYRICS_STATE_OK`。

**自动息屏**：满足以上条件（歌词层显示）期间，自动息屏改用
`config_store_get_lyrics_timeout_s()`（「显示设置 → 歌词显示屏幕超时」，
档位与屏幕超时相同 10 秒~10 分钟，默认 10 分钟）；其它时候用
`config_store_get_screen_off_s()`。**进入/退出歌词显示都会把空闲计时从 0
重新开始**：进入后完整享受歌词超时；退出到普通界面/无歌词曲目后，普通屏幕
超时也从 0 开始，不会因为之前看歌词积累了时间而立刻黑屏。实现见
`power_service_set_lyrics_showing()`（由歌词层 30ms timer 调用，只在状态变化时动作）。

### 7.3 几何与文字

- 矩形：屏幕宽 460px，黑色 + `alpha 0.75`（`bg_opa=191`，与标题栏/控制栏一致），
  直角、无边框，不可点击（点击穿透到封面，隐藏控制器后仍能点回控制器）。
- 位置：矩形**中心**在屏幕高度的 82%（2026-12-04 按用户要求从 75% 下移；
  `460×82/100 = 377`）；高度变化时中心不动，上下同时伸缩。
- 高度：**三行**（上一行 / 当前行 / 下一行）= 3 行高 + 8px（24px 系统字体行高
  32 → 104px）；当前行带翻译（第二行）时变四行 → 136px。
- 文字：`UI_SYSTEM_FONT`（24px NPF 全字库，支持中文/生僻字），居中，**三行配色
  不同**（2026-12 用户要求）：
  - **当前行（中间那行）**：青色 `#00FFFF`；
  - **上一行 / 下一行**：灰白 `#F8F8FF`；
  - 当前行的翻译（同时间戳第二行 / 斜杠后半）仍为青色，紧跟在当前行下方。
- 竖直排布（始终"当前歌词在第二行"）：

```
  上一行（#F8F8FF）
  当前行（#00FFFF）
  [当前行翻译（#00FFFF）]
  下一行（#F8F8FF）
```

- 上一行 / 下一行只显示该条目的**第一行**文本、不参与横向滚动；
  取上下文文本时用的是同一次 `lyrics_view_lock()` 内的条目（`idx-1` / `idx+1`）。

### 7.4 渐变与高度动画（对齐参考项目）

参考 `Q:\Projects\fantastic-music-player` 的 `updateLyric()` / `animatedUpdateLyric()`：
它每帧把 `updateLyricCd` 从 32 减到 0，前 16 帧旧歌词淡出、第 16 帧换内容、
后 16 帧新歌词淡入；背景矩形在同一切换里独立过渡透明度。它跑在 60Hz 渲染循环，
即 **16 帧 ≈ 267ms、32 帧 ≈ 533ms**。本项目取：

- `NP_LYRIC_TRANS_MS = 260ms`：旧文字淡出、背景目标透明度过渡；
- `NP_LYRIC_FADE_MS = 520ms`：前半段 260ms + 后半段 260ms（换内容 + 新文字淡入）。
- 背景只在一个"有内容 ↔ 空"的切换里过渡（191 ↔ 0）；两句都有歌词时背景保持
  191，只有文字交叉淡入淡出。
- 行数变化（当前行无翻译 ↔ 有翻译，即 3 行 ↔ 4 行）：在 260ms 换内容的同一时刻
  启动 260ms 的高度动画（`ease_in_out`），中心固定。
- 整层显隐复用同一组时间：显示 = 背景先淡入 260ms、文字后淡入 260ms；
  隐藏 = 文字与背景一起在 260ms 内淡出。

### 7.5 横向滚动

只有文本宽度超过可视宽度（460 - 2×20 = 420px）才滚动；不超宽时始终水平居中。
时间线（`pos` = 当前播放毫秒）：

```
line_start = 本行 time
roll_start = line_start + 520ms          # 扣掉渐变动画占用的时长
roll_end   = 下一行 time（最后一行用歌曲总时长；未知给 8s 窗口）
span       = roll_end - roll_start
q1 = roll_start + 25% span   # 前 25% 不滚动
q3 = roll_start + 75% span   # 中间 50% 线性滚到末尾，后 25% 停在末尾
```

- 偏移 0 时从左边距开始（长行），滚到 `w - 420` 时右端对齐右边距；
- 双行的两行各自按自己的文本宽度独立滚动（翻译通常短，不滚）；
- 行太短（`roll_end <= roll_start`）时直接显示末尾，保证"当前歌词结束前滚到最后"；
- 暂停时 `mp3_player_get_position_ms()` 冻结，滚动自然停住；seek 后按新位置
  直接计算偏移。

### 7.5.1 长时间不换行自动淡出（对齐参考项目 lyricAlpha）

参考 `FantasticMusicPlayer` 的 `lyricAlpha`：每次换行把它设为 `字符数 × 0.7`，
每帧减 `1/128`，绘制时 `alpha = min(1, lyricAlpha)`，并同时乘到**背景与文字**上。
效果是：这一行显示很久都没有下一行（也没有空行来清屏）时，整层慢慢变透明，
不会永久占着屏幕；下一行出现时再重新出现。

换算成时间（60Hz：0.7×128×16.7ms ≈ 1500ms/字符）：

- “字符数”按 **UTF-8 字节数 / 3** 估算（中文 3 字节正好一字；英文按 3 字节
  一字符会偏少），不足 3 字节的非空行至少算 1；双行只看两行中**较长**的一行；
- 保持完全不透明：`字符数 × 1500ms - 2200ms`（不足 0 按 0），最多 60s；
- 之后用 **2200ms** 线性淡出（背景 191→0、文字 255→0 同一比例）；
- 示例（中文）：10 字（30B）≈ 12.8s 后开始淡出、15s 全透明；20 字 ≈ 27.8s / 30s；
  38 个英文字符（38B）≈ 15.8s / 18s（英文按字节/3 会明显短于逐字符计算）。

实现细节：

- `np_lyric_auto_reset()` 在 `np_lyric_apply_pending()`（新行真正换到 label 上）
  时按两行中**字节数较长**的一行重算计时的 hold；
- `np_lyric_update_auto_fade()` 由 30ms timer 推进，用**活动时间累加**而不是
  绝对时钟： `s_anim_running` 期间只更新时钟不累计；单拍增量钳到 200ms，
  避免息屏恢复/长卡顿后一次加满、亮屏瞬间歌词就消失；
- 淡出完成后 `s_auto_faded=true`，同一行不重复触发；新行 apply 时复位；
- 空行仍走正常的 520ms 切换动画清屏，本机制只处理"后面没有空行/没有下一行"
  的长时间停留；
- 暂停时 timer 仍在跑，所以暂停也会按同样节奏淡出（与参考项目的渲染循环一致）。

### 7.6 线程安全

- UI 通过 `lyrics_view_lock()` / `lyrics_view_unlock()` 在**歌词锁内**读取
  `lyrics_get_current()`、`lyrics_find_at()` 并把文本复制到本模块的 PSRAM 缓冲
  （各 2049B）。切歌时 `lyrics_load_current()` 先持锁摘掉旧指针、锁外释放，
  因此 UI 不会读到已释放的歌词。
- `lyrics_view_lock()` 返回数据代次（每次挂上/摘掉都 +1）；UI 用它判断
  "同一首歌重新加载"（仅比较指针会被 malloc 复用骗过）。
- UI 使用 `lyrics_find_at()` 而不是 `lyrics_tick()`：`tick` 的"当前条目/上次位置"
  缓存是串口调试任务的状态，UI 不应与它抢。
- 30ms 的 `lv_timer` 在 LVGL 任务里跑，天然持 LVGL 锁；渐变/高度用 `lv_anim`
  每帧驱动，滚动偏移由这个 timer 推进。

### 7.7 代码位置

- `main/ui/now_playing_lyrics.c/.h`：歌词层对象、渐变/高度动画、滚动、显隐判断。
- `main/ui/now_playing.c`：在封面之后创建歌词层；`np_set_ui_visible()` /
  `now_playing_force_show_ui()` 同步 `now_playing_lyrics_set_bars_visible()`。
- `main/ui/settings_page.c`：第 7 格开关、状态文字、`player_controller_reload_lyrics()`。
- `main/core/player/player_controller.c`：`CMD_RELOAD_LYRICS`；切歌按开关加载/释放。
- `main/core/music/lyrics.c`：`lyrics_get_state()`、`lyrics_view_lock/unlock()`、
  `s_generation`、空时间标签判定为 `INVALID`、两行内容相同压成单行
  （`lines_merge` 末尾扫描 → `stats.same_line_pairs`）。
- `main/core/storage/config_store.c/.h`：全局键 `lyrics`、`lyr_timeout`。
- `main/core/utils/power_service.c/.h`：`power_service_set_lyrics_showing()`；
  显示歌词时用 `lyr_timeout`，进入/退出都重置空闲计时。
- `main/ui/settings/settings_page_display.c`：显示设置新增「歌词显示屏幕超时」子页
  （档位与屏幕超时相同）；`settings_main.c` 的前向声明与根页面刷新。
- `main/CMakeLists.txt`：`ui/now_playing_lyrics.c` 加入 PLAYER 源列表。

### 7.8 真机验证（2026-12-04，debug，COM11）

```
I (2300) np_lyrics: lyric layer created (h=72/104, center y=377)
I (2334) settings_page: settings page created (grid: ... /more features/lyrics/config slot)
I (2387) lyrics: loaded .../02 - Christmas Carol.lrc: 3489 B, 52 entries
                  (48 double, 1 same-line), read=149133us parse=16359us
I (2491) np_lyrics: layer hide (bars=1 screen_off=0 tab=2 lyrics=1 state=1)
I (2515) app_main: App started
I (3071) np_lyrics: layer show (bars=0 screen_off=0 tab=2 lyrics=1 state=1)
...
I (12240) lyrics: [00:44.650] I'm not dreaming of a white Christmas
```

- 启动：歌词层/设置页均创建成功，无 assert；`MEM: heap` 稳定、`fps=62`。
- 默认（控制器可见）打印 `layer hide (bars=1 ...)`，符合"显示了控制器就不显示"。
- 82% 位置生效：日志 `center y=377`。
- **相同双行去重实测**：当前曲 `02 - Christmas Carol.lrc` 的
  `[00:44.65] I'm not dreaming of a white Christmas / I'm not dreaming of a white Christmas`
  被压成单行（摘要 `1 same-line`），串口只打印一行，用户确认界面只显示一行。
- 用户实机观察：歌词显示效果正常（2026-12-04）。
- 视觉/滚动细节建议继续确认：点击封面隐藏控制器后应打印 `layer show (bars=0 ...)`，
  歌词层按 260/520ms 淡入；再次点击封面应立即淡出。测试曲目建议覆盖：
  - 单行短句（居中不滚）；
  - 单行超宽句（25%/50%/25% 滚动到末尾）；
  - 双行/斜杠歌词（矩形 104px、两行各自滚动）；
  - 间奏空行（背景与文字淡出）；
  - 无歌词/无效歌词（播放页不出现歌词层，设置页文字正确）；
  - 暂停/seek/切歌/息屏/控制器显隐。

## 8. 后续：播放页显示计划

已完成（见 §7）：

- 数据安全：`lyrics_view_lock/unlock` + 数据代次，UI 锁内复制文本；
- UI 接入：`now_playing_lyrics` 30ms 拉取、双行 label、渐变/高度动画、横向滚动；
- 异常 UI：设置页区分"无歌词/无效歌词"；播放页无有效歌词时不出现歌词层；
- 开关：全局键 + 播放设置第 7 格，切歌与开关切换都按开关加载/释放。

仍待做：

1. **预加载/缓存**：切歌前预读下一首 `.lrc`，保留最近 2~4 首（PSRAM 富余），
   避免快速切歌反复读 SD（实测冷读 30ms/首）。
2. **延迟校准**：`mp3_player_get_position_ms()` 是"已解码帧数"，比耳机实际听到的
   领先约一个 I2S DMA 缓冲（约 93ms）；可在歌词查找/滚动前减去该延迟。
3. **滚动视觉细调**：当前按像素线性滚动；若 30ms 推进不够顺滑，可在
   `np_lyric_timer_cb` 里改用 16ms，或把偏移量交给 `lv_anim` 按行时长一次性驱动。
4. **回归测试**：覆盖双行/斜杠/BOM/CRLF/三位毫秒/offset/乱序/空行/超长行/无歌词/
   快速切歌/暂停 seek；139 个实例可作为回归语料。

## 9. PC 端：从音乐标签提取歌词（2026-12-04）

工具：`related_project/MP3InfoScanner2`（`NightPlayerNanoInfoScanner.exe`）。

### 9.1 需求与开关

- 有的曲库把 LRC 直接存在音频标签里（ID3v2 `USLT`/`SYLT`、Vorbis `LYRICS`、MP4 `©lyr`），
  设备上没有同名 `.lrc`。工具负责把它们提取到 `.ecov` 下，路径规则与固件查找顺序一致：
  `<音乐库>/<rel>/<stem>.mp3` → `<音乐库>/.ecov/<rel>/<stem>.lrc`。
- 主界面勾选 **「提取内嵌歌词」**（默认开，写入 `%APPDATA%\NightPlayerNanoInfoScanner\settings.ini`
  的 `lyrics=1`）。**只有 `.npd` 需要生成/重写时**（即该文件没有被增量跳过）才读取歌词并写 `.lrc`；
  已经是最新的文件不会为了歌词再读一遍标签。
- 新增扫描模式 **「只提取歌词」**（`ScanMode.LyricsOnly`）：只写 `.lrc`，不写 `.npd`、不解码封面，
  用于给已有曲库补歌词。增量判断看 `.lrc` 的 mtime（5 秒容差），「全量重扫」可强制覆盖。

### 9.2 提取规则

| 来源 | 说明 |
|---|---|
| ID3v2 `SYLT`/`SLT` | 时间格式 2（毫秒）逐条转 `[mm:ss.xx]`；格式 1（MPEG 帧序号）无法脱离帧头换算，跳过 |
| ID3v2 `USLT`/`ULT` | 标签编辑器常把整份 LRC 存进 USLT；带时间标签就原样保留（`[mm:ss:xx]` 也保留） |
| ID3v2 `TXXX` | `LYRICS` / `LYRIC` / `UNSYNCEDLYRICS` / `SYNCEDLYRICS` 兜底 |
| FLAC / OGG | Vorbis comment `LYRICS` / `UNSYNCEDLYRICS` / `SYNCEDLYRICS` / `LYRIC` |
| M4A | `moov/udta/meta/ilst/©lyr` |

- 多条歌词帧：优先带时间标签 → 再优先中文（`chi`/`zho`/`cmn`）→ 再按帧顺序。
- **没有时间标签的歌词跳过，并记一条警告**（`[WARN] 内嵌歌词无时间标签（USLT:chi），已跳过：…`）。
  原因：固件解析器只接受带时间标签的 LRC，纯文本歌词写进去也只会显示“无效歌词”。
- 写盘前按固件上限处理：UTF-8 无 BOM、LF、去掉 NUL；超过 256KB / 8192 条按整行截断并警告；
  单行超长由固件自己截断（512 字符 / 2048 字节）。
- 工具**不会删除**已有 `.lrc`：标签里没有歌词时保持原样（可能是手工整理的歌词）。
  标签里歌词被删掉后想清理 `.ecov` 需要自己动手。

### 9.3 实测（2026-12-04）

- Q:\MP3Player 5838 个音频，`只提取歌词` 全量 6.2s：**37 个文件写出 `.lrc`，16 个纯文本歌词被跳过并警告**。
- 产物用 `related_project/MP3InfoScanner2/tests/check_lrc.py` 按固件边界校验
  （UTF-8 / 256KB / 8192 条 / 单行 512 字符）全部通过；其中 `[00:00:00]`（冒号毫秒）与
  三位毫秒 `[00:04.432]` 两种写法都正常保留。
- 合成样本由 `tests/make_lyrics_test_files.py` 生成到 `tests/lib`（USLT/UTF-16 USLT/SYLT/
  TXXX/FLAC/M4A/纯文本）7 个文件：6 个写出、1 个纯文本按预期警告；`扫描并保存` 同时写
  `.npd` + `.lrc`，二次运行 7/7 增量跳过，`只提取歌词` 二次运行 6 个 `.lrc` 跳过、
  纯文本文件重新解析并再次警告。
- 代码位置：`Core/Id3/Id3Lyrics.cs`、`Core/Tags/VorbisLyrics.cs`、`Core/Lyrics/LrcText.cs`、
  `Core/Scan/LibraryScanner.cs`（`ProcessLyrics` / `IsUpToDate`）、`ViewModels/MainViewModel.cs`、
  `Views/MainWindow.xaml`。

> 2026-12-11 起固件自己会读内置歌词（§10），PC 工具的「提取内嵌歌词」不再是必需步骤；
> 保留它是因为：① 老固件/别的播放器还需要 `.lrc`；② 手工整理的 `.lrc` 仍然优先于
> 内置纯文本歌词被回退命中。

## 10. 设备端直接读内置歌词（2026-12-11）

**动机**：曲库里大量文件的歌词只存在标签里（没有同名 `.lrc`），以前必须先在电脑上跑
一次「提取内嵌歌词」。现在切歌时设备自己取，`embedded_lyrics.c` 在播放控制器任务里
（非 LVGL 任务）执行，提取后交给 §3 的解析器——**解析/显示逻辑一个字没改**。

### 10.1 支持的来源

| 容器 | 标签 | 说明 |
|---|---|---|
| MP3、WAV 的 `ID3 ` chunk | ID3v2.3/2.4 `USLT`、v2.2 `ULT` | 非同步歌词；标签编辑器常把整份 LRC 存进来 |
| 同上 | ID3v2.3/2.4 `SYLT`、v2.2 `SLT` | 同步歌词：逐条转 `[mm:ss.cc]`（时间格式 2 = 毫秒；格式 1 = MPEG 帧序号无法换算，跳过） |
| 同上 | `TXXX`（LYRICS / LYRIC / UNSYNCEDLYRICS / SYNCEDLYRICS，含带空格的写法） | 自定义帧兜底 |
| FLAC | Vorbis comment `SYNCEDLYRICS` / `LYRICS` / `UNSYNCEDLYRICS` / `LYRIC` | |
| OGG Vorbis | 同上（第 2 个 Ogg 包，注释头可跨页） | |
| M4A | `moov/udta/meta/ilst/©lyr/data` | UTF-8 原文 |

### 10.2 多条歌词的取舍（与 PC 工具一致）

评分 = **带时间标签 +2** + **中文语言 +1**，取最高分；同分保留**先出现**的（帧顺序 /
键顺序）。语言来自 USLT/SYLT 的 3 字节语言码（`chi`/`zho`/`cmn`/`zh` 算中文），
Vorbis 没有逐条语言，用整份 comment 的 `LANGUAGE` 字段代替。

### 10.3 编码与归一化

- ID3 文本编码统一转 UTF-8：0=ISO-8859-1、1=UTF-16（BOM 判定大小端，无 BOM 按小端）、
  2=UTF-16BE、3=UTF-8；代理对合并，落单代理替换成 U+FFFD。
- 归一化：首个 NUL 之后丢弃（标签常用 NUL 补位）→ 去 UTF-8 BOM → CRLF/CR 统一成 LF →
  去尾部空白 → 末尾补一个 `\n` → 超过 **256KB**（= `LYRICS_MAX_FILE_BYTES`）时按**整行**
  截断（不切坏多字节字符）。
- SYLT 每条事件里的多行文本会压成一行（避免产生没有时间标签的残行）。

### 10.4 回退与状态

- 内置歌词解析不出时间标签（纯文本 USLT，曲库里很常见）或编码非法 → `lyrics_free()`
  丢掉半成品，继续试同目录 `.lrc`、`.ecov/.lrc`；标签读取失败（损坏/超限）同样只回退。
- `lyrics_t.path` 会写成 `embedded(USLT:chi) /sdcard/...`，串口摘要一眼能看出命中来源；
  `LYRICS_FLAG_EMBEDDED`（bit4）标记"来自内置标签"，`lyrics_dump()` 的 `emb=` 字段打印它。
- 命中内置歌词时 `read_us` 里包含读 SD 标签的时间（典型几十 ms；APIC 封面帧只跳过不读）。

### 10.5 上限与内存

- 单个 ID3 帧体 / Vorbis 注释块 ≤ **1MB**（歌词帧罕见超过几十 KB；超限直接跳过不进内存）。
- 输出文本 ≤ 256KB；所有中间缓冲（帧体、注释块、OGG 包）用完即 `free`，不常驻。
- 封面 `APIC` 帧**不会被读入**：逐帧 `fseek` 跳过，只有歌词帧才 `fread`。

### 10.6 为什么没有复用 `cover_art.c` 的容器解析

封面那套（`ca_id3_parse` / `ca_flac_find` / `ca_ogg_find` / `ca_wav_find`）与 JPEG 校验、
封面类型（front cover）判断缠在一起，改成通用要动封面路径，而封面没有自动化测试、
真机也难以批量回归。所以本模块**自带**一份只认歌词的容器解析，两条路径互不影响；
将来若要做统一的 `song_tags` 抽象，应把两边一起迁并补上回归样本。

### 10.7 验证状态

- `idfc build`（debug / release）编译通过，无新增告警。
- **真机未验证**（本次开发机上没有接设备）：建议用 PC 工具的
  `tests/make_lyrics_test_files.py` 生成的 7 个样本（USLT / UTF-16 USLT / SYLT / TXXX /
  FLAC / M4A / 纯文本）回归，观察串口 `embedded lyrics: ... (USLT:chi, N B)` 与
  `loaded embedded(USLT:chi) ...` 两行日志，再确认播放页歌词层显示正常。
