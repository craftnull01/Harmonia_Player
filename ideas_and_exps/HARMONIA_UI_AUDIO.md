# Harmonia Grid 4.0：交互 UI、渲染隔离与音频优先

> 2026-12-22 起本工程只构建、烧录和交付 release 固件，不再输出 debug 固件；
> 下文 §5 中早期 debug 记录仅作为历史验证留档。

## 1. 工程来源与边界

- 目标工程：`G:\work\Harmonia_Player`。开始实施时该目录为空，因此从
  `G:\work\fake-pod-nano-new` **按实际构建依赖选择性复制**，再在副本上改造；
  没有整目录复制源工程，也没有修改源工程源码。
- 实际复制的构建输入：`main/`、`components/`、`patches/`、`managed_components/`、
  `CMakeLists.txt`、`partitions.csv`、`sdkconfig.defaults*`、`dependencies.lock`、
  `idfc_buildconfig.json`、`LICENSE` 和运行时全字库 `spiffs/system.npf`。
  没有复制源工程的 `.git/`、`assets/`、`tools/`、`doc/`、`related_project/`、
  `build/`、现成日志等。
- 新界面与新频谱模块均为本工程代码；`G:\theme.txt` 仅作为视觉与交互示意，
  其中的静态假数据、占位回调和控件频繁改坐标的写法没有照搬。
- 本工程没有 `.idfc` 配置，本机实际可用的工具链入口是
  `G:\work\esp\activate-idf.ps1`（ESP-IDF 6.1 / esp32s31），因此用该环境中的
  `idf.py` 直接构建。现在只保留并交付 `build/release` 的 release 固件。

## 2. 交互界面

### 2.1 主界面

- 460×460 AMOLED，暖纸底 `#EDEBE7`、次级灰 `#DCD8D0`、墨黑 `#131211`、
  信号橙 `#F04E1F`、`#B5B1AA` 等辅助灰；橙色只出现在频谱峰值帽、波形播放头、
  当前歌词标记等焦点。
- 顶部不再保留播放状态带、工业网格装饰标题和条形电量；信息行改为「格式 /
  标题 / 电量」三格，x 起点为 10 / 144 / 390，分隔竖线在 x=134 与 x=384。
  三个灰色小标题贴各自区域左上角（y=8）；格式主信息、曲名和电量值在 y=32 起排。
  格式与曲名用 16px 字库再以 `transform_zoom=384` 放大到 1.5 倍（视觉字号 24px，
  曲名排版宽 154px，仍保留 5.2s 横向循环滚动）；电量保持 24px 百分比。
- 格式信息分两行：第一行只显示当前播放编码（如 `FLAC`），第二行在 y=67 显示
  `比特率/采样率`（如 `24bit/44.1kHz`），整数 kHz 不显示小数位，1024/44100 等
  非整千采样率保留实际小数并去掉末尾零，单位严格为小写 `bit` / `kHz`。曲名去掉
  扩展名，第二行显示 `TRACK 当前序号 / 目录曲目数`，不再显示目录名；TRACK 与格式
  详情使用相同字号和 y=67 基线，分别贴齐各自区域底部，视觉高均为 13px。
- 右格只保留真实电池计的大号百分比，不再显示「已充满 / 充电中 / 放电中 / 待机中 /
  未就绪」等状态，也不改变供电策略。
- 26 根频谱柱与 7px 橙色峰值帽整体上移，删除右上角「频谱 / 26 段」说明与
  右下角「40 赫兹 - 16 千赫」范围文字；24 段波形进度与播放头位于 y=292..324，
  进度分隔线 y=286、时间 y=328、底栏 y=360。相比上一版，分隔线/波形/时间
  整组再上移 12px（原进度带 62px 的约 20%），频谱面积与 33ms 刷新保持不变。
- 底栏控制区占满整个左中区域：上一首 / 播放 / 下一首是 70 / 84 / 70px 的
  墨黑 1px 实线方框（x=17/130/257，y=375/368/375），方框本身就是可点击对象，
  不再另外叠加透明命中区。三个图标的几何中心对齐同一水平中轴 y=410，图标为
  32/38/32px，中间方框比两侧精确大 20%。原下一首右侧的 CS43131 采样、滤波/增益
  标签及导出函数已删除，x=344 的竖线只隔开播放控制区和右侧音量栏。
- 当前进度时间用等宽字库再以 `transform_zoom=333` 放大 30%（左右锚点固定，避免
  扩大后越出栏位）。音量数字与下一首图标共用 y=410 中轴并贴右栏左侧左对齐，只
  显示读数、不带 `%`；「音量」小标题保留在右下作标识。
- 底栏播放控制调用真实 `player_controller` / `mp3_player`。波形触摸区域用于
  进度寻址；原「盘面」上的循环/随机触控入口随盘面改为电量而移除。

### 2.2 手势与页面

- 主界面边缘手势：上缘（y<40）下滑 → 控制中心；左缘（x<40）右滑 → 曲库抽屉；
  下缘（y>420）上滑 → 全屏歌词。沿对应方向移动 6px 且该方向分量大于另一轴才
  开始拖动；越过方向阈值后才创建浮层，避免按下即误建整页对象。
- 三个浮层共用抽屉状态机，行程 `SHEET_TRAVEL=460px`（progress 0=完全收起，
  460=完全展开）。展开/收回都只用 `lv_obj_set_pos` 平移覆盖层，不销毁重建子树，
  不重排控件；打开期间下层播放页保持可见，控制中心为不透明纸色、曲库和歌词为
  可露出播放页的半透明/分区覆盖。覆盖层根对象可点击并接手势，所有子对象设置
  `LV_OBJ_FLAG_EVENT_BUBBLE`，让根能在任意子对象上识别手势。
- 跟手：越过阈值后调用 `lv_indev_wait_release()` 接管本次按压，LVGL 在持续按住
  期间暂停派发 PRESSING/滚动；33ms 主定时器用 `lv_indev_get_point()` 读实时触点、
  用 `lv_indev_get_state()` 发现松手。拖动位移 1:1 映射到 progress，手指反向拖动
  时同一条路径回退，滑出边界夹紧。`RELEASED`/`PRESS_LOST` 到达时先补采样最后
  触点位置，避免比实际手指位置少几像素；随后由 `sheet_drag_finish()` 做松手判定。
- 松手阈值：从主屏正向打开仍看已展开 progress，超过 130px 用 180ms `ease_out`
  展开，否则 180ms 回退关闭；已展开浮层反向收回看推回量 `460-progress`，超过
  115px 用 180ms 收回，**恰好 115px 或更小则用 160ms 弹回完全展开**。反向拖动
  途中反向推回会实时增大 progress，推回量重新落回 115px 以内松手仍会弹回，形成
  可逆的双向跟手。控制中心与歌词的反向边缘 55px 只需 3px 同向位移起手。曲库
  自 2026-12-22 的改版起改为只允许从右侧露出的 404..460 区域左滑收回，抽屉内
  （x<404）与左侧起手的横滑不再触发关闭，点击露出区也不关闭。吸附动画期间整段
  按压被吞掉，防止落点误触移动中的控件。
- 控制中心：顶部左侧为大号时钟，其下日期用字号更大的 24px 中文字体
  `YYYY年M月D日 星期X`（约为时间字号一半）；右上只显示小号百分比电量，
  不再有「控制中心 / 01」「和声 / 本地」、日期状态或关闭按钮。日期下方三格
  直接以「蓝牙 / 播放模式 / 音效」为标题：标题左侧 10px 方块作状态指示（蓝牙
  橙色开、灰色关，另两项为灰色指示块），整格可点。蓝牙关闭显示「已关闭」，
  打开未连接显示「已打开」，已连接显示设备名；播放模式按
  `随机播放 → 顺序播放 → 单曲播放` 循环并同步播放器与配置；音效按
  `原声 → 流行 → 古典` 循环，复用 `sound_preset_apply()`（流行即人声预设）。
  音量/亮度仍为 20 段方条并接真实 `audio_set_volume_level()` /
  `display_set_brightness()`，滑条先判方向，竖向滑仍让给抽屉收回。
- 控制中心底栏去掉 01–04 编号和说明小字，四格分别为设置（进入系统设置）、
  睡眠（`关 / 15m / 30m / 45m / 60m / 120m` 循环）、输出（`耳机 / 线路`，
  从耳机切到线路，再切回时恢复 `config_store_get_hp_gain()` 记忆的耳机档位，
  不在该入口暴露直通档）、
  时钟（先收起抽屉，再 `watchface_request_lock()` 进入 EVA 待机表盘）。
  睡眠使用原 `sleep_timer_set()` 绝对到期时刻；`sleep_timer_note_activity()`
  保留为空操作，切歌、调音量等任何活动都不再延长倒计时，只有切时长或关闭才重设。
  原先「控制中心」标题已被删除，任意位置（含日期、滑条、功能格）上滑仍可跟手收回。
- 曲库抽屉：只保留「文件夹 / 全部曲目」两标签，默认进入全部曲目；删除顶部
  路径标题与前导编号、删除播放列表及轮询，列表整体上移并加宽。「文件夹」与
  「全部曲目」两个页签以 `transform_zoom=384`（256=1.0x）实际放大到 1.5 倍，
  并在 46px 页签栏内居中；列表行序号、标题、格式仍用原字号。文件夹页的
  目录行不再显示行尾「文件夹」字样，只留 `>` 作为可进入提示。歌曲行删除父目录
  路径列，标题列由 x=36..206 向右扩展到 x=36..296（170→260px），格式标记仍在
  行尾 x=304；列表只维护 9 个可见槽位，滚动时复用行对象。右侧
  增加自定义滚动条与按实际数据动态生成的拼音首字母索引（最多 18 项、`#` 归尾），
  可拖滑块/槽、按住或拖动字母轨定位到分组首项，列表滚动时滚条和当前字母同步。
  点歌曲仍先收抽屉再切歌；关闭手势仅限右侧露出的抽屉外区域左滑。
- 全屏歌词：删除顶部歌曲信息与分隔线，整屏都是歌词视口。在上一版字号的基础上
  整体放大 50%：当前行 `transform_zoom=492`、相邻行 384、次邻行 360、更远行 338
  （256=1.0x，当前行视觉约 31px）；当前行墨黑，其余逐级变浅，两侧只保留短橙准星。
  11 行窗口按 320ms `ease_out` 居中滚动，跨窗口/快速跳转直接定位。
- 歌词分行参考 `G:\歌词分行.txt`：`lyrics_bilingual_split_pos()` 用 UTF-8 解码，
  同一段里先出现拉丁字母、后遇到汉字（含扩展 A 与基本区）就在首个汉字前插入
  `\n`，并剥掉英文尾部残留的空格、`/`、`|`；纯中/英文保持原样。`lyrics_entry_text()`
  先应用分行，再保留歌词数据原本由 `/` 合并的双行分隔。每行用
  `LV_LABEL_LONG_WRAP` 按缩放后的排版宽度自动折行，`line_space=2` 让同句中英紧贴；
  填写 11 行后调用 `lv_obj_update_layout()` 读取实际高度，以视觉高度累加 18px 块间距，
  更新每行 `transform_pivot_y=row_h/2`，并把当前块视觉中心移到屏幕中心。这样长句
  可占两行以上同时保持居中滚动，无需固定单行槽。删除底部「下滑返回」、点击返回
  入口与右侧进度条/滚动条。上/下游数据仍来自 `lyrics` 模块，打开/关闭 Lyrics 屏幕
  超时唤醒锁的逻辑不变；任意位置下滑收回仍保留。
- 设置九宫格：安全飞地（USB / 声卡模式）、数字滤波、音量解锁、蓝牙连接、
  时间格式、电池保护、歌词显示、睡眠定时、返回播放。解除音量限制使用纸色确认框，
  确认后先静音保护听力。
- 安全飞地：先保存播放位置和待办配置、停 DAC 音频，再通过现有
  `fw_switch_to_inner()` 写 RTC 一次性请求位进入原里世界（USB 传歌 / USB 声卡）；
  失败则恢复音频并提示「安全飞地 / 时钟不可用」，成功则显示重启过渡并重启。
  没有把蓝牙接收/UAC 功能硬塞进表世界，也没有削弱原有回切路径。
- 待机表盘：`app_ui_create()` 创建 `watchface_create()` 并通过
  `power_service_set_auto_off_cb(watchface_request_lock)` 把无操作自动熄屏改为
  先进入 EVA 锁屏表盘；控制中心「时钟」也调用同一入口。表盘沿用原 `watchface.c`
  的绘制与解锁逻辑，倒计时和真实熄屏仍由 `power_service` 管理。

## 3. 渲染与音频隔离

### 3.1 音频解码/播放优先级

- `main/core/hardware/audio/mp3_player.c` 中播放任务优先级从 `9` 提高到
  `configMAX_PRIORITIES - 1`，高于 LVGL、UI 辅助任务、`deep_worker` 等；
  仍固定在 Core1。解码/播放任务只在 SD 读、I2S 写或 DMA 等待时阻塞，不忙等。
- Harmonia 原有硬约束是 LVGL 固定 Core0、解码/封面固定 Core1。`隔离.txt`
  中“Core0 音频 / Core1 UI”和 `-2` 优先级是举例；本工程保留原分核与外设
  初始化约定，不盲目交换核号，隔离目标仍由独立物理核 + 最高业务优先级保证。

### 3.2 频谱数据通路

- 新增 `main/core/hardware/audio/harmonia_spectrum.c/.h`。
- 在 `audio_pcm_write()` 的任何输出/DSP 分支之前调用
  `harmonia_spectrum_push_pcm(samples, frames)`，因此 DAC 与蓝牙通路看到同一份
  解码后 PCM；它不改变音频写入时序、音量/EQ 结果或返回码。
- 音频任务只做：左右声道混成单声道写入 512 点环形缓冲；以奇数/偶数发布序号
  保护地复制最新 512 点镜像（2KB）。没有 FFT、动态分配、锁、日志或 LVGL 调用。
- FFT 由 LVGL 的 33ms 主定时器调用 `main_update_dynamic()` →
  `harmonia_spectrum_copy()` → `harmonia_spectrum_analyze()` 完成，每拍检查一次；
  序号不一致时本拍跳过并沿用旧柱高，音频尚未产生新采样时保持静默占位柱。
  512 点 Hann 窗基 2 FFT，映射到 40Hz–16kHz 对数的 26 段（−54dBFS…−6dBFS
  映射到 0…100），仅在采样 epoch 改变时重算。
- FFT 的 re/im/窗函数/正余弦表共约 8KB 放 PSRAM ext BSS，UI 采样镜像
  `s_pcm_snapshot[512]` 也放 PSRAM；不占 12KB LVGL 任务栈或内部 DMA RAM。

### 3.3 显示更新策略

- 主界面静态骨架、普通频谱、波形、峰值帽直接写两块 64B 对齐的 PSRAM
  RGB565 全屏缓冲：`s_canvas_buf` 供 LVGL canvas，`s_static_buf` 保存无动态
  元素底图，各 460×460×2=423,200B。动态绘制前只从底图恢复目标矩形，再通过
  `lv_obj_invalidate_area()` 失效真实变化的区域（频谱区/波形区），不再对
  26×2 个峰值/柱对象每帧 `lv_obj_set_pos/set_size`。本轮没有新增第三块频谱
  专用帧缓冲（否则还会多占约 154KB PSRAM）：将参考稿的独立频谱画布等价映射为
  全屏画布上的局部 428×180 物理像素区，直接绘制并只失效该区。
- 主界面 UI 主定时器 33ms 一拍，但状态文本最多 10Hz 更新、电量读取限 2Hz，
  且数字/字符串用 `label_set_if_changed` 去重；频谱每拍读取最新 PCM 快照，
  只有柱高或峰值帽的**像素高度**变化才恢复底图并重绘 428×180 频谱区。
- 底部波形/播放头仍按 `WAVE_STEP_MS=220` 门槛步进（33ms 拍下实际约 231ms /
  4.3Hz）；33ms 定时器本身不暂停，触控、按钮、Toast 和状态文字保持原响应。
  切歌、播放切换、波形寻址和返回主界面会置 `s_wave_force`，让新波形在下一拍
  立即绘制。音频解码/播放任务与优先级未因本轮频谱升级而改动。
- 中央频谱按 `G:\波形图.txt` 重写为 Q4 定点（×16）：分析输出的 raw 0…100
  先映射为像素目标 `target_q4=((raw*158)/100+4)<<4`（4…162px，raw 上限 100）；
  每拍 `diff=target_q4-cur`，上升 `cur+=(diff*7)>>4`（差值仅 1 个 Q4 单位时
  至少走 1，避免右移归零导致柱顶永久差 1px），回落 `cur+=(diff*3)>>4` 且不
  越过目标。橙色峰值帽使用独立 `s_spec_cap_q4[]` 与重力速度
  `s_spec_cap_vel_q4[]`：若 `cur>=cap` 则 `cap=cur` 且速度清零；否则
  `vel+=3; cap-=vel; if (cap<cur) cap=cur;`。柱高/帽高都取 `>>4` 的整像素；
  26 根柱位于局部区域 x=18+i×16.5（取整），宽 11，底边 y=272，帽高 7、
  与柱顶间隔 10px 并夹在频谱区顶边 y=94 以下。没有播放/暂停时 raw 目标为 0，
  仍会按参考稿保留 4px 最低柱；峰值帽下落与柱体回落相互独立。
- 曲库虚拟列表固定 9 行槽位；各浮层在打开时创建、切换/关闭时销毁；
  `overlay_clear_refs()` 清掉所有缓存指针，避免悬空对象访问。
- 歌词显示修复：`lyrics_update()` 原先在 `lyrics_view_lock()` 持有的非递归
  mutex 内再调用会取同一把锁的 `lyrics_get_state()`，打开歌词会死锁。
  现在先在锁外取 `state`，锁内只读当前歌词、行号与复制文本，并把
  `last_state` 纳入刷新条件，覆盖取状态与加锁之间切歌的竞态。

## 4. 实际修改文件

| 文件 | 作用 |
|---|---|
| `main/ui/main_ui.c` | 新增 Harmonia Grid 4.0 全部界面、手势、真实数据/控制接线、歌词死锁修复、中文文案；频谱改为 33ms Q4 实时绘制与独立重力峰值帽，底部波形保留 220ms 步进 |
| `main/ui/app.c` | 界面入口改接到 `main_ui_create()`，保留原配置通知定时器 |
| `main/ui/harmonia_fonts/` | 四套 UI 点阵字体 + 字体描述符兜底封装 |
| `main/core/hardware/audio/harmonia_spectrum.c/.h` | 新增无锁 PCM 快照与 26 段 FFT |
| `main/core/hardware/audio/audio.c` | `audio_pcm_write()` 前置只读频谱采样点 |
| `main/core/hardware/audio/mp3_player.c` | 解码/播放任务提升到最高 FreeRTOS 优先级 |
| `main/CMakeLists.txt` | 加入频谱模块与中文字体源文件 |
| `main/ui/harmonia_settings.c/.h` | 新增 Harmonia 系统设置浮层、八个真实功能子页、主题/电源/蓝牙刷新与模态确认 |
| `main/core/player/player_controller.c/.h`、`shuffle_player.c/.h` | 开机固定暂停；随机播放增加会话盐式非确定性开关 |
| `main/core/storage/config_store.c/.h` | 持久化 `uitheme`、`shufdet`、`clkstyle` 三个全局键 |
| `main/ui/watchface.c/.h` | 待机表盘风格可查询/设置并跨重启保留，低电紧急态仍优先 |

旧 UI 源文件仍保留在工程和编译清单中以便回退；运行时只由 `main_ui_create()`
创建 Harmonia 界面，原 `notification_panel` 等静态对象不再创建。

## 5. 验证记录

### 5.1 编译产物

- debug：`build/verify/Harmonia_Player.bin`，3,686,592B（0x3840c0），最终版
  编译成功，app 分区余量 0x7bf40（12%）；日志 `build/verify/viz_build_final.log`。
- release：`build/release/Harmonia_Player.bin`，3,663,088B（0x37e4f0），最终版
  编译成功，app 分区余量 0x81b10（13%）；日志 `build/release/viz_build_release.log`。
- 两套产物均在波形步进与平滑修改完成后重新构建，构建日志中没有
  `warning:` / `error:`。

### 5.2 真机冒烟（临时定时驱动，已移除）

为覆盖路由而不依赖串口假数据，临时曾在 `main_ui_create()` 末尾挂 1200ms
定时器，依次直接调用：`control_open()` → `settings_open()` →
`vault_confirm_open()` → `overlay_close_to_main()+library_open()` →
`overlay_close_to_main()+lyrics_open()` → `overlay_close_to_main()+standby_open()`
→ `overlay_close_to_main()` → `loop_cycle_cb(NULL)/shuffle_toggle_cb(NULL)`
（记录并恢复旧 loop/shuffle 配置）。

- 第一次冒烟发现歌词页面死锁（详见 §3.3），修复后重跑全部步骤通过。
  `build/ui_smoke_serial.log` 可见 `UI_SMOKE control_rendered`、`settings_open`、
  `vault_confirm_rendered`、`library_open`、`lyrics_open`、`standby_open`、
  `UI_SMOKE_DONE` 连续出现，期间 fps 约 61–62、无 Guru/断言/看门狗。
- 临时定时器及所有 `TEMP_SMOKE` 标记已从源文件删除并重新构建最终固件。
- 最终 debug 固件已通过 COM3、460800 波特率完整烧录到真机（bootloader、分区表、
  app 均校验通过，日志 `build/verify/zh_flash_final.log`）。冷启动日志在
  `build/verify/boot_monitor.log`：`App started`，自动播放
  `/sdcard/music/a1/Bohemian Rhapsody - Queen.flac`，`audio_codec: FLAC opened`，
  I2S/CS43131 初始化正常，监测 fps=62，无 Guru/断言/WDT/panic；仅有一条原先即
  存在的 SPI Flash 通用驱动提示。

### 5.3 验证边界

- 冒烟通过函数级调用覆盖了真实创建、渲染、销毁、歌词刷新和播放开关回调；
  **未做实体屏幕的触控自动化**（三向滑动手势、按钮真实按下坐标、音量滑块拖动）
  以及声卡/耳机输出的人工听感测试。
- release 固件只做了编译检查，未单独烧录到设备。设备上现运行最终 debug 固件。
- 此机器上 `G:\隔离.txt` 现下已不可见，参考依据为任务早期读取的 18 行原文；
  其余功能依据 `G:\theme.txt` 与 Harmonia 现有模块 API 实现。

### 5.4 频谱/波形步进真机验证（临时探针已移除）

- 本阶段只修改 `main/ui/main_ui.c`：`VIZ_STEP_MS=220` 门控频谱/波形的采样、
  FFT、平滑与画布重绘；主定时器仍为 33ms。低通上升系数 0.35、回落 4 格/拍、
  峰值帽回落 2 格/拍；`s_wave_force` 使播放控制、寻址与返回主界面立即刷新。
- 临时探针日志 `build/verify/viz_probe_serial.log`：`viz_probe: first step`
  在 3873ms，后续 16 条 `dt=231 ms`（4103ms、4334ms、…、7568ms），约 4.33Hz；
  与 220ms 门槛在 33ms 主定时器下量化为 7 拍一致。探针及 `TEMP_VIZ` 标记已从
  源码移除，最终 debug 二进制不含 `viz_probe` 字符串。
- 最终 debug 固件已重新烧录 COM3（`build/verify/viz_flash_final.log`，写入
  bootloader、分区表、app 并校验哈希）。`build/verify/viz_boot_final.log`：
  `App started`、自动播放 `Bohemian Rhapsody - Queen.flac` 并成功打开 FLAC、
  周期监测 `fps=62`、无 Guru/panic/WDT；探针版本同期观测 `cpu0=2% cpu1=1%`。
- release 仅编译，未烧录；未进行实体触屏/人眼逐帧观感测试。音频路径未改，
  播放验证为串口自动播放与无异常，不是人工听感测试。

### 5.5 抽屉实时跟手/收回验证（2026-12-22，最终仅 release）

- `main/ui/main_ui.c` 的手势部分改为共享抽屉状态机：三个浮层分别从顶/左/底
  全屏平移跟手，33ms 主定时器读取实时触点；阈值、吸附动画、关闭动画与节流
  见 §2.2。控制中心右上角关闭对象已删除；根 `gesture_cb` 只接管方向匹配的
  PRESSED/PRESSING/RELEASED/PRESS_LOST，点按、滑条、曲库列表纵向滚动等原
  子对象 CLICKED/滚动逻辑保留。
- 真机 release 冒烟（临时编译期测试钩子，现已从源码删除）：在 COM3 设备上
  依次覆盖控制中心 80→460 展开吸附（180ms）→ 460→0 收回（220ms）、曲库
  从主屏拖到 150px 提交展开 → 反向跟手到 290px（拖离 170px）提交收回、
  歌词从主屏拖到 150px 提交展开 → 反向跟手到 310px（拖离 150px）提交收回。
  串口 `build/release/slide_smoke_serial.log` 记录各阶段 progress 与完成态，
  最终 `SLIDE_SMOKE_DONE page=0 overlay=0 progress=0 anim=0`；全程无
  Guru/assert/WDT/panic，音频自动播放（FLAC 打开、I2S/CS43131 就绪）未受影响。
- 删除全部 `TEMP_SLIDE_SMOKE`/`SLIDE_SMOKE` 测试代码后重新构建最终 release：
  `build/release/Harmonia_Player.bin` 3,665,008B（0x37ec70，app 余量 13%），
  无编译 warning/error。最终 bin 经 COM3 仅写 0x10000 factory 区，esptool
  回报 `Hash of data verified`（`build/release/slide_flash_final.log`）。
- 冷启动串口日志 `build/release/slide_boot_final.log`：`App started`、
  `audio_codec: FLAC opened`、I2S/CS43131 初始化正常，无故障文案，空闲时
  fps=62；最终二进制已核对不含 `SLIDE_SMOKE` 字符串，源文件不含临时标记。
- 验证边界：跟手状态机与吸附/收回动画在真机以真实 LVGL 定时器/动画路径
  自动驱动通过；**实体触屏的逐帧手感和真实手指连续输入未做自动化**（本机
  不具备机械触控条件），这一步仅能由人工在玻璃上滑动手势确认。构建、烧录
  的最终产物均为 release；debug 固件不再作为后续交付产物。

### 5.6 双向跟手与反向推回关闭（2026-12-22，最终仅 release）

- 参考 `G:\双向跟手拖拽.txt`，在共享状态机上补齐展开态的反向跟手与可逆回弹；
  同样适用任意位置反向拖动和 55px 热区 3px 起手，正向打开阈值与点按关闭入口
  不变。三抽屉的方向、跟手映射和状态共用一套代码，避免每页各写一套事件。
- 真机 release 冒烟（临时 `TEMP_BIDI_SMOKE` 第二个 pointer indev + 562 个脚本
  采样，测试代码已删除）：串口 `build/release/slide_smoke_serial.log` 记录到
  控制中心上推 80px（progress=380）再拉回 50px（progress=430）松手后回到 460；
  推回恰好 115px（progress=345）仍弹回 460；推回 116px（progress=344）后回到
  主界面（page=0、progress=0、overlay=0）。曲库左推 100px→回拉 50px 松手回
  460，热区 4px 捕获 progress=456，推回 116px 关闭；歌词下推 80px→回拉 30px
  松手回 460，顶边热区 4px 捕获 progress=456，推回 116px 关闭。正向上拉未达
  阈值（60px）仍回弹关闭。最终 `SMOKE_DONE page=0 progress=0 dragging=0
  anim=0 overlay=0`，全程无 Guru/panic/WDT/assert，自动播放与音频链路正常。
- 删除临时测试代码后重新构建并烧录最终 release（仅 COM3、仅 release）：
  `build/release/Harmonia_Player.bin` 3,665,136B（0x37ecf0，app 节余 13%），
  SHA256 `A15AFF667727B4341625B8735ACD0FFEE82C38BF48080C961B840BD3BDF72D73`；
  esptool 回报 `Hash of data verified`，冷启动串口日志
  `build/release/slide_final_serial.log` 正常到 `App started` 与 power_service
  就绪，无 `TEMP_BIDI` 字符串。验证边界：注入走真实 LVGL pointer/定时器/动画
  路径，但仍是合成触点；实体触屏逐帧手感需人工滑动确认。

### 5.7 频谱实时图形升级（2026-12-22，最终仅 release）

- 按 `G:\波形图.txt` 将原 220ms 浮点平滑/滞后峰值帽替换为 33ms Q4 定点
  实时频谱：26 根柱、7px 橙帽、Hann 512 点 FFT、独立重力帽、增量局部重绘，
  具体规则见 §3.3。`main/core/hardware/audio/harmonia_spectrum.c/.h` 的 FFT
  与音频采样点未改；本轮只修改 `main/ui/main_ui.c` 的消费/动画/画布层。
- 构建纠错：原先直接向已有 `build/release` 目录运行 `idf.py` 时，IDF 会优先
  读取根 `sdkconfig`，其中残留了 FreeRTOS runtime stats 等非 release 开关，
  导致该目录的产物不是纯 release 配置。本轮将旧的 `build/release` 备份为
  `build/release_prev_spectrum`，清空后用显式
  `-DSDKCONFIG=G:/work/Harmonia_Player/build/release/sdkconfig` 与
  `-DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.release"` 重新
  生成配置并全量构建；生成后的 `build/release/sdkconfig` 已确认
  `CONFIG_COMPILER_OPTIMIZATION_PERF=y`、
  `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=n`、`CONFIG_LV_USE_LOG=n`、
  `CONFIG_PERFORMANCE_MONITOR=n`；根目录生成的 `sdkconfig` 也已同步为该
  release 配置。本轮以后所有验证只使用 release。
- 临时真机探针（已从源码完全删除）：clean release 加 `TEMP_SPEC_TRACE`
  后经 COM3 仅写 factory 0x10000，串口日志
  `build/release/spectrum_trace_serial.log`。待机时 FFT 不执行、只画 4px 最低柱；
  播放开始后的两个 2s 统计窗口分别为：`ticks=61 fft=41 draw=37
  fft_avg_us=543 fft_max_us=1236 draw_avg_us=3139 draw_max_us=3590 raw_max=25
  bar_max=35 cap_max=35 cap_falls=154 cur_falls=149`，以及 `ticks=61 fft=60
  draw=52 fft_avg_us=535 fft_max_us=572 draw_avg_us=3330 draw_max_us=4036
  raw_max=54 bar_max=100 cap_max=104 cap_falls=778 cur_falls=740`。说明稳态
  UI 33ms 拍运行、FFT/绘制各约 30 次/秒；FFT 均耗约 0.54ms/次，局部画布重绘
  均耗约 3.1–3.3ms/次，帽高于柱顶 4px 且重力回落 778 次/2s，未出现
  Guru/panic/WDT/assert。探针已移除，最终 bin 不含 `SPEC_TRACE`/`TEMP_SPEC_TRACE`。
- 删除探针后再次增量构建 clean release：`build/release/Harmonia_Player.bin`
  3,636,544B（0x377d40，app 余量 0x882c0 / 13%），构建日志
  `build/release/spectrum_final_build.log` 无 warning/error；SHA256
  `B56B8862C46A531A47EB2418966246E277ACA6E5885438689D739A85A4F865C5`。
  仅用 COM3 写 0x10000 factory 区，esptool 回报 `Hash of data verified`
  （`build/release/spectrum_final_flash.log`）。冷启动串口日志
  `build/release/spectrum_final_serial.log`：`App started`、`audio_codec: FLAC opened`
  与 I2S/CS43131/power_service 就绪，无 Guru/panic/WDT/assert；最终二进制
  不含 `SPEC_TRACE`、`SLIDE_SMOKE`。验证边界：图形算法、耗时和真机稳定性已由
  上述 release 探针/冷启动验证；未做实体屏幕逐帧视觉录像或人工听感测试。

## 6. 中文界面与本地字库

- 文案口径参考 `G:\中文.txt`：顶部状态、元数据标签、控制中心、曲库、歌词、
  设置九宫格、音量确认、安全飞地、待机等界面文案均改为中文；`FLAC`、`MP3`、
  `USB`、`CS43131`、采样/波形单位等格式名、专有名词和单位保留。
- 四套字库来自用户提供的 `G:\font_grid_cjk_16.c`、`G:\font_grid_num_48.c`、
  `G:\font_grid_mono_14.c`、`G:\font_grid_micro_10.c`，按需复制到
  `main/ui/harmonia_fonts/` 并加入 CMake；没有引入外部字体转换工具或其它资源。
- `harmonia_fonts.c/.h` 复制字体描述符后挂载 fallback，不修改转换产物定义：
  CJK 16 用于中文正文，并以已 mmap 的系统 NPF 全字库作为动态曲名/歌词/目录的兜底；
  数字 48 字形用于大号时钟与数字，以 CJK 16 补「上午/下午」；等宽 14 与微型 10
  用于 ASCII 编号、小型读数与单位。字体对象仍由原有 LVGL/PSRAM 内存策略管理。
- 覆盖率检查：CJK 16 共 3,850 个字形；最终 `main_ui.c` 使用 211 个不同非 ASCII
  字符，全部可绘制，无缺字。逐项核对中文标签宽度并按 16px 中文字体重设宽度；
  如频谱脚注「40 赫兹 - 16 千赫」为 122/206px，设置标题「设置 / 系统功能九宫格」
  为 158/250px，控制中心标题、状态与确认框文案均在字段宽度内。
- 视觉冒烟是在中文化前用临时自动路由覆盖各浮层；中文化后重新编译、烧录并做了
  冷启动、自动播放、FPS 与稳定性验证，未保留任何临时测试代码。

### 5.8 曲库 / 歌词参考与主屏信息重排（2026-12-22，仅 release）

- 按用户指定的 `G:\曲库.txt`、`G:\歌词.txt` 做三块界面改版；只修改
  `main/ui/main_ui.c`，未改音频解码、I2S/DAC、播放器优先级、频谱采样或字体资源。
  主屏从旧「状态带 + 格式/标题/输出/盘面」改为三格：格式、曲名 + TRACK、电量盘面；
  去掉顶部状态带/工业网格标题/条形电量、输出组、目录行和 CS43131 采样文案。
  标题去扩展名并以 5.2s 循环横向滚动；电量盘面读取真实电量并区分充满/充电/放电/
  待机。频谱/波形/时间与底栏随之上移，控制图标放大为 32/38/32px，命中区同步放大；
  底栏不保留原循环/随机触控入口。
- 曲库改为两标签且默认「全部曲目」，移除路径标题、编号、第三页播放列表及其轮询；
  列表加宽上移。新增跟随真实数据的拼音首字母轨（`song_sort_pinyin_initial`，
  最多 18 个分组、`#` 末尾）与自绘滚动条（拖轨道跳转、拖滑块、滚动反向同步）。
  右侧露出的 `x>=404` 区域是唯一手动左滑收回起手区：删除 `lib_mask_cb` 点击关闭，
  抽屉内部的横滑在 `gesture_cb` 里直接忽略；抽屉内纵向滚动、点击行点歌保持可用。
  行号与行内路径列按参考图保留（用户要求删除的是页签前的 01/02/03 编号）。
- 歌词页头部改为动态「歌曲名 - 歌手」；歌曲名取当前标题/文件名并去扩展名，歌手仅取
  与目录名不同的真实元数据副标题，没有则使用「未知歌手」，标题已含分隔符时不重复
  拼接；无歌曲时只显示占位。底部返回标签/热区、右侧进度轨/滚动条全部移除。保留
  7 行窗口和 320ms `ease_out` 中心滚动，样式对齐参考稿：固定 26px 单行标签（防止
  放大后换行），当前行墨黑 1.28 倍，相邻层依次 1.0/0.94/0.88 倍并变浅，两侧橙准星。
  歌词视图锁仍只取当前快照，不在持锁时回调会重入的 API。
- 验证记录：改版后在 COM3 上完成过首轮 release 烧录/冷启动，`App started` 与电源
  服务启动正常。为核对画面曾临时加入仅用于验证的回读探针（`HARMONIA_UI_CAPTURE_TEST`、
  `CONFIG_LV_USE_SNAPSHOT=y`，不属于交付代码）：回读到的曲库上半部可见两标签、
  默认全部曲目、字母轨与自绘滚动条；主屏回读只恢复出上半部，信息三格的文字与
  排布正常。首轮回读的歌词图暴露出放大行在单行标签里被裁切/与下行间距不足的问题，
  已改为固定行高单行标签并重排缩放基准；另把歌词状态提示与无歌曲占位分开，并修正
  曲库字母轨跳转误用全库数量的问题（改为使用当前页真实的 start/count）。
- 最终清理：从 `main_ui.c` 删除全部临时回读任务、include 与入口；将
  `build/release/sdkconfig` 恢复为 `# CONFIG_LV_USE_SNAPSHOT is not set`；删除临时
  回读脚本、原始流、日志与截图。激活 ESP-IDF 6.1 后以 ninja 重建 release，日志
  `build/release/final_build.log`：成功生成 ESP32-S31 镜像，`main_ui.c` 无警告；
  其余 6 条均是既有未使用符号告警（触摸驱动、config_store、lyrics、usb_trace）。
  最终 `build/release/Harmonia_Player.bin` 为 **3,638,208 B（0x3783C0）**，app 分区
  余 13%，SHA256 `6566B1F5064AE456557F4DABBD3818D8D33DD5690AC43A5EF7CEC73821147108`；
  已确认 release 性能优化开启、FPS/性能监视/日志/Snapshot 等关闭，源码和构建配置中
  不再含临时回读标记。
- **验证边界（重要）**：回读固件运行后 COM3 转入无响应，再次写入返回
  `Failed to connect to ESP32-S31: No serial data received.`；用户表示当时无法操作
  设备复位，因此歌词修正后的临时固件以及最终干净 release 未能重新烧录/复测。
  已确认的是最终源码静态复核与 release 编译链接成功；最终固件的三页视觉、触控手势、
  连续滚动和长时间音频并发稳定性仍须在设备恢复后实机确认。复测时先复位/重新进入
  下载模式，只写 `0x10000` 的最终 `Harmonia_Player.bin`，并验证：主屏下半部无重叠、
  超长标题滚动、曲库右外缘左滑/内部横滑/滚动条/字母轨、歌词居中放大无裁切、
  歌词头部歌手回退与快速切歌不悬垂；测试后不要保留任何探针。

### 5.9 歌词换行去顶栏、主屏控制区再上移与移除开机引导（2026-12-22，仅 release）

- 按用户追加要求继续调整 `main/ui/main_ui.c`：删歌词顶部「歌曲名 - 歌手」标签与
  分隔线，把 x=16、y=56、424×340 的视口扩为 x=16、y=0、424×460。歌词不再固定
  单行 26px/34px 行距：先将 11 行文本填好，使用 `LV_LABEL_LONG_WRAP`、3px 行距、
  自动高度，调用 `lv_obj_update_layout()` 后读取各行实际高度，按块顺序累加
  `height + 16px` 间距，设 `transform_pivot_y = height/2`，再把当前块中心对到
  y=230；相邻单调仍走 320ms ease-out，跨窗口跳转直定位。为容纳超长双行拼接后的
  字符，`main_ui_create()` 增加 4100B PSRAM 文本缓冲 `s_lyr_text_buf`，分配失败
  时与画布一起回滚并保留错误日志。歌词头部元数据刷新已整体删除。
- 主播放页删除下一首右侧的滤波/增益标签及刷新、相关对象引用和已无调用的
  `output_gain_text()`；`filter_short()` 仍供设置页使用。波形区 Y=304、轴 Y=320，
  底栏分隔线由 y=368 提到 y=360，竖分隔线由 x=228 移到 x=344。按钮标签三项均右移
  铺开且维持上一版 32/38/32px 尺寸；三块热区扩大为 96/152/96px 宽，音量整体也随
  控制行上移 8px。音频、播放器和寻址回调未改。
- 删除首次开机「快速入门说明」整条链路：删除 `main/ui/boot_guide.c/.h` 及
  `main/CMakeLists.txt` 源文件项；`boot_flow.c/.h` 恢复单步直接进入正常 UI，去掉
  GUIDE 状态、等待回调与相关声明；`config_store.c/.h` 去掉 `guideoff` NVS 键、
  内存标志、初始化读取、日志字段与 getter/setter。旧设备 NVS 中若遗留 guideoff
  配置不会被读取，无需擦除 NVS；`main/` 下已无引导相关符号引用。
- 验证记录（本轮）：先增量构建 `build/release`，`BUILD_EXIT=0`，仅既有
  `config_store.c:659 slot_load_into_live defined but not used` 告警，`main_ui.c`
  无新增告警。新固件 **3,634,576 B（0x377590）**，app 分区余 13%；随后设备恢复
  响应，经 COM3 以 460800 波特写 `0x10000` 成功并校验写入哈希，硬复位冷启动日志
  `boot_flow: enter normal UI`（无引导步骤）→ `app_main: App started`，播放器、
  歌词/音频初始化、电源服务与主任务返回均正常，8s 采集窗口内无 panic/WDT。
  为遵守只交付 release 固件，本轮没有重新引入 Snapshot/回读探针；上节临时回读的
  视觉问题仍是历史记录，本轮改动的三页最终截图与连续手势/长歌词运行时表现尚待
  后续实机目视复核。构建/烧录/启动证据留在 `build/release/current_build.log`、
  `current_flash.log`、`current_serial.log`（构建目录不提交）。

### 5.10 信息三栏左上对齐、方框播放键、控制中心精简与字号调整（2026-12-22，仅 release）

- 按用户最后一轮要求只修改 `main/ui/main_ui.c`：主屏三格小标题（格式 / 标题 / 电量）
  统一贴各格左上角（x=10/106/390，y=8；列分隔竖线 x=96/384 从 y=8 起），
  格式主/副行、标题/TRACK、电量值分别在 y=32/55 起排并纵向对齐；电量值改用
  `battery_percent_text()` 只画真实百分比，删除充满/充电/放电等状态行及其对象引用。
  删除「40 赫兹 - 16 千赫」和旧「频谱 / 26 段」说明；频谱仍为原先 33ms Q4 动态柱。
- 进度带相对上一版整组再上移 12px（原 62px 带高约 20%）：分隔线 y=286，
  波形区 y=292..324（轴 y=308）、时间 y=328、底栏 y=360；波形寻址与 `WAVE_STEP_MS`
  的 220ms 节流不改。播放控制区横向扩展到 x=344 的竖分隔线，删除滤波/增益两行与
  `output_gain_text()`（`filter_short()` 仍供设置使用）。三个播放键改成透明底、
  1px 墨黑实线方框的 LVGL 按钮对象（x=17/130/257，边长 70/84/70px，同一水平中轴
  y=410），框内图标居中，方框本身接收点击，不再额外叠透明热区；中间方框面积比两侧
  精确大 20%，图标仍为 32/38/32px。原有播放/上一首/下一首回调直接绑定到方框对象；
  音量栏的 `59` 数字移到右栏左上（x=352,y=370，左对齐、无 `%`），「音量」保留在
  右下作标签。
- 控制中心删除「控制中心 / 01」、旧电量标题/状态与日期下的「和声 / 本地」；
  控制项整体上移 20px。顶部改为左侧大号时钟、其下 `YYYY年M月D日 星期X`
  （`clock_date_cn_text()`，由原 RTC 日期格式化为中文），右上为稍小字号的
  `battery_percent_text()` 百分比，不再显示第二份电池状态。亮度/音量滑块与
  功能区的数据/点击逻辑保留；控制中心/曲库/歌词的滑动手势状态机保持原行为。
- 曲库两页签「文件夹」「全部曲目」的字体改用 `transform_zoom=384`（256=1.0x），
  实际放大到 1.5 倍并在 46px 顶栏内居中；默认仍为「全部曲目」。文件夹页每个目录行
  的 `pathbuf` 清空、类型标签由「文件夹」改为橙色 `>`，不再出现行尾「文件夹」；
  歌曲行仍显示序号/标题/父目录/扩展名，原有字母轨、自绘滚动条和拖动逻辑不改。
- 歌词上一版整体字号再放大 50%：当前行 `transform_zoom=492`、相邻 384、次邻 360、
  行外 338（256=1.0x；原为 328/256/240/225），仍按各自缩放比例收窄排版宽度。
  每行用 `LV_LABEL_LONG_WRAP` 自动折行；先填 11 行并调用 `lv_obj_update_layout()`
  读取实际排版高度，再按缩放后的视觉高度（向上取整）累加 16px 块间距，设置各行
  `transform_pivot_y=row_h/2` 和位置，计当前块视觉中心对齐屏幕中心（y=230），
  最后写滚动容器总高度。320ms ease-out 只在窗口内相邻歌词推进时使用，其余跳转定位；
  无歌词/未找到等提示、两侧橙准星保留，顶部信息/底部返回/右侧进度轨保持删除。
- 验证：本轮为目视验收临时接入仅测试用的回读任务（`HARMONIA_UI_CAPTURE_TEST`、
  `CONFIG_LV_USE_SNAPSHOT=y`，不属于交付代码）。第一版 raw base64 回传因持续同步
  输出、没有让出 CPU 导致 Task WDT 日志穿插，改为 RGB565 RLE 压缩并按每 7 行
  `vTaskDelay(1)` 后，一次采集完 `main/control/library/lyrics` 四张，无 core dump。
  逐张检查：主屏三格标题均左上、原电量状态/频段文字/旧滤波增益消失，三个方框
  外框与图标中心对齐（方框宽 70/84/70，图标中心 x=51.5/172/291.5、同一 y=409.5），
  音量 59 在右栏左上且无 `%`；控制中心新布局无重叠；曲库页签明显放大、字母轨与
  滚动条正常；歌词无顶栏/返回/滚动条，长句折行且居中高亮。回读发现有价值的问题
  与边界（raw 输出饿死任务的教训、折行后需先跑布局再量高度）均已在实现/验证中处理。
- 收尾：删除 `main_ui.c` 中全部临时回读宏、include、函数和任务启动入口，恢复
  `build/release/sdkconfig` 的 `# CONFIG_LV_USE_SNAPSHOT is not set`，删除临时
  截图/脚本文档（构建目录亦不提交）。用 ESP-IDF 6.1 的 ninja 重新构建 release：
  `BUILD_EXIT=0`，`main_ui.c` 无警告（其余既有未使用符号告警不属本轮），
  `CONFIG_LV_USE_SNAPSHOT is not set`。最终 `build/release/Harmonia_Player.bin`
  **3,634,608 B（0x3775B0）**，app 分区余 13%，SHA256
  `4C830E37C3455C6A5993087F2A29CD576B360C3F44884795BAE22CD9E44D3EF5`。
  经 COM3 460800 波特写 0x10000 并校验 hash 成功；硬复位后的 10s 冷启动日志：
  `audio init done`、`Create Harmonia Grid UI` → `app_main: App started`、内嵌歌词
  与 `power_service ready` 正常，窗口内无 panic/WDT；启动日志存
  `build/release/ui_final_boot.log`，构建/烧录日志为同目录 `ui_final_build.log`、
  `ui_final_flash.log`（均为未入库的构建产物）。只烧写 app 分区，未改分区表/字体/NVS。
- **验证边界**：四页的真实渲染由临时快照回读确认，之后已删除全部探针并重建清洁
  release、烧录冷启动成功；本轮没有人工手指触控/持续滑动与长时间音频并发压测，
  实机触控手感（尤其新方框按钮）和连续歌词滚动的长时间表现仍建议现场复核。

### 5.11 中英分行、三栏信息二次细化与曲库标题加宽（2026-12-22，仅 release）

- 按用户给出的 `G:\歌词分行.txt` 在 `main_ui.c` 增加 UTF-8 感知的
  `lyrics_bilingual_split_pos()`：同一段先有拉丁字母、之后遇到汉字时只在首个汉字前
  插入换行；纯中文、纯英文不改，剥离英文尾部空格、`/`、`|`，同时不会再误判
  `0xE4..0xE9` 开头的非汉字字符。`lyrics_entry_text()` 清理控制字符后保留该换行，
  长句仍由 `LV_LABEL_LONG_WRAP` 按实际宽度折行，11 行窗口继续按实际排版高度和
  `transform` 后的视觉高度排序。同句 `text_line_space=2`，由参考稿把句间距从 16
  调到 18px（仅排版常量）。顶部信息栏、底部返回和右侧进度轨维持上一版删除状态。
- 曲库删除全部曲目每一行右侧的父目录路径列，标题列由 170px 加宽到 260px（x=36
  到 296），格式标记保留在右端；「文件夹 / 全部曲目」页签上一轮已覆盖抽屉整宽并
  放大到 1.5 倍，本轮保留该布局与动态字母轨/滚动条。
- 播放页三栏重排：列起点 x=10/144/390，分隔竖线 x=134/384，三个说明小标题仍在
  y=8；编码 `fmt_main` 与曲名用 `transform_zoom=384` 放大到 1.5 倍，曲名排版宽
  154px，继续 5.2s 横向循环滚动；`fmt_sub` 从一行样式改为 y=67 的
  `24bit/44.1kHz` 形式，单位严格小写、整千省略小数位；`TRACK` 同在 y=67 并加宽到
  232px，二者视觉高度一致、各自贴底且纵向对齐。进度时间用 `transform_zoom=333`
  放大 30%（约 13px 高），左右栏锚点固定；音量数字 y 由固定坐标改成依
  `f_num->line_height` 与下一首图标共用 y=410 中轴，x=352 左对齐，不带 `%`；三个
  墨黑实线方框点击区与图标尺寸保持不变。
- 验证：本轮仅临时启用 `HARMONIA_UI_CAPTURE_TEST` 与 release 的
  `CONFIG_LV_USE_SNAPSHOT`，把实际 460×460 帧快照以 RGB565 RLE 回传（可避免先前
  raw base64 占满输出导致任务看门狗），逐张看过主界面、曲库、歌词三张：三栏放大与
  底部对齐、时间放大、音量“59”中点与下一首图标同轴；曲库无路径且标题明显加宽；
  长歌词在首个汉字前分行并自动折成多行，当前行墨黑放大居中、无溢出画布。截图时句距
  为 16px，目视后按参考调到 18px；随后已删除全部测试宏/include/任务，恢复
  snapshot 关闭并清理测试文件。最终 release 增量构建成功（`main_ui.c` 无告警，仅 6
  条既有未使用符号告警），`Harmonia_Player.bin` **3,633,200 B（0x377030）**，
  SHA256 `36F8E445FA889B00C7239633053037A0DC1578B5CF72C404BD5F8231968AA747`；
   COM3 写 0x10000 成功并校验哈希，复位后 10s 日志出现 `audio init done`、
  `boot_flow: enter normal UI`、`App started`，无 panic/WDT。最终固件未再回读截图、
  未做人工连续触控与长时音频并发压力测试；验证边界同上节。

### 5.12 控制中心状态化快捷格、睡眠/输出/时钟入口与 EVA 待机表盘（2026-12-22，仅 release）

- 顶部改版：时间保留大号 48px 数字样式；日期放到时间下方并在
  `harmonia_font_cjk()` 16px 上 `transform_zoom=384`（视觉 24px，约为时间字号
  的一半），使用年月日与中文星期；右上电量百分比字号略小于时间，不再显示电量
  状态、旧编号或日期下方的「和声 / 本地」。不再生成独立的「控制中心 / 01」标题。
- 三个快捷格整格可点，标题/数值分主次两行，方块与文字同一视觉基线：
  - 蓝牙：方块橙色=开、灰色=关；关闭「已关闭」，开启未连接「已打开」，连接后
    显示 `bt_service_connected_name()`；点击 `toggle_bluetooth()` 并刷新状态。
  - 播放模式：灰色方块；显示顺序为随机播放 → 顺序播放 → 单曲播放。状态由
    `config_store_get_shuffle()` 优先、否则 `PLAYER_LOOP_SINGLE` 判定；切换时
    `player_controller_set_shuffle()` / `player_controller_set_loop_mode()` 同步
    播放器，并立即写配置镜像避免等异步命令完成导致的短暂旧文字。
  - 音效：灰色方块；原声 → 流行 → 古典，调用既有 `sound_preset_apply()` 并读回
    `config_store_get_sound_preset()`，其中流行使用项目原有的人声预设。失败弹出
    「音效切换失败」，成功弹出对应 toast。
- 底栏去掉 01–04 编号与说明小字；保留四等份命中区，第一行统一 y=326 对齐：
  - 设置：沿用 `settings_open()` 进入系统设置。
  - 睡眠：循环 `关 / 15m / 30m / 45m / 60m / 120m`，使用
    `sleep_timer_set()` 的绝对到期时刻；删除旧的清醒感知加时逻辑，
    `sleep_timer_note_activity()` 保留为空兼容入口，切歌/调音等操作不会延长时间，
    只有切换时长或关闭才重设计时。
  - 输出：只显示「耳机 / 线路」两态；`cycle_output_profile()` 从任何耳机档
    （profile 0..2）切到线路（3），从线路切回时用 `config_store_get_hp_gain()`
    恢复耳机档；继续使用原有的音频实际切换函数，不在这个入口显示直通档。
  - 时钟：先 `overlay_close_to_main()`，再 `watchface_request_lock()` 进入
    `main/ui/watchface.c` 的 EVA 待机表盘；表盘锁屏状态由原解锁流程退出并回到
    播放页，不再是主界面内部旧 `PAGE_STANDBY` 圆环小页（旧实现已删除）。
- 自动熄屏接入：`main/ui/app.c` 在 `main_ui_create()` 后调用
  `watchface_create()`，并通过 `power_service_set_auto_off_cb()` 把无操作自动
  熄屏回调设为 `watchface_request_lock`；真实熄屏计时与省电仍由
  `power_service` 执行，表盘只承担显示和锁屏入口。
- 交互验证（仅临时 `HARMONIA_UI_CAPTURE_TEST` + release
  `CONFIG_LV_USE_SNAPSHOT=y`，验证完已整段删除）：把测试动作经 `lv_async_call`
  投递到 LVGL 任务执行，不能从 PSRAM 栈探针直接调用蓝牙/NVS 写入。连续通过后
  依次检查：
  - 默认：蓝牙关（灰块，「已关闭」）、顺序播放、古典、睡眠关、耳机、电量 100%；
    点按后：蓝牙橙块「已打开」、单曲播放、原声、15m、线路，toast 正常。
  - 续点两次：单曲 → 随机（`shuffle=1, loop=0`，出现「播放模式 / 随机播放」）
    → 顺序（`shuffle=0, loop=0`），三次状态与界面文字一致；随后恢复原状态。
  - 睡眠：活动前剩余 887s，过 1s 并调用旧 `sleep_timer_note_activity()` 后
    为 886s 且 `sleep_timer_is_active()==1`，确认无加时。
  - 时钟入口后 `watchface_is_locked()==1`，确认已进入 EVA 锁屏表盘。
  - 快照实测看过主界面、控制中心默认/切换/随机态与恢复后的界面：日期、
    三快捷格、无编号底栏、方块与数值位置均正常。一次早期探针结果曾出现
    模式字段未更新，加诊断打印并重跑后连续多次及完整三态循环均正确，未复现；
    可能与早期探针时序有关，这一异常保留在验证记录中，不宣称已定位根因。
- 收尾：删除 `main_ui.c` 的临时宏/include/代码块/任务入口，恢复
  `build/release/sdkconfig` 的 `# CONFIG_LV_USE_SNAPSHOT is not set`，仅重建
  release：`BUILD_EXIT=0`，无本轮新增警告；最终 `Harmonia_Player.bin`
  **4,114,624 B（0x3EC8C0）**，SHA256
  `1024BE63CCF51E8C2558AACF26DA51DF832B73A3BC54A151B12BBB80FE755FEE`。
  COM3 写 0x10000 校验成功，硬复位 12s 冷启动日志出现 `audio init done`、
  `Create Harmonia Grid UI`、`app_main: App started`、
  `power_service: power service ready`，无 panic/WDT。最终日志位于构建目录
  `ui_round3_final_boot.log`；验证用脚本、截图和中间日志已清理且均未入库。
  验证仍缺真实手指长按/连续滑动和长时间蓝牙/音效并发压测；USB 直通不在此
  控制中心输出入口的两种显示状态中。

### 5.13 全新系统设置、开机暂停与主题/表盘持久化（2026-12-22，仅 release）

- 控制中心细改：日期下蓝牙/播放模式/音效三格的第二行信息同步放大到标题的
  220%，三列同一基线；底栏整行缩到 75%，音量/亮度两行利用释放的高度并保持
  大触控区；底栏四个入口放大到 200% 并各自居中、四列对齐；睡眠/输出第二行
  提高到满字号、加深色彩并居中。底栏“设置”改为打开 Harmonia 自己的新设置，
  不再进入旧九宫格菜单。
- 新设置根页固定 3×3 直角网格，去掉标题/版本角标与序号，图标放大到 200%
  居中，名称放第二行；第 7 格保留空白。八个入口为播放、音频输出、蓝牙、显示、
  电源管理、主题、飞地、关于。子页统一中文标题 + 英文副标题、右上方框返回键
  与横向分隔线；全部行可点并即时更新当前值。
  - 播放：循环模式三态、顺序/随机、随机再细分的“确定性随机”开关、睡眠定时
    六档。确定性开=沿用跨重启稳定的无限排列；关=随机序列叠加本次启动的
    硬件随机盐，本次启动内前后切换仍自洽，重启后同位置换排列。改变开关时
    只有随机模式才重定位当前曲；不中断正在播放的歌。睡眠定时沿用绝对到期
    时间，只有改档或关闭才重设。
  - 音频输出：输出模式、耳机增益、音效模式、过采样滤波、解除音量限制。
    从线路/耳机切到直通必须先确认，取消不改变当前音频；增益只在耳机档
    可调；音效/滤波真实调用 CS43131 与音效预设；“解除音量限制”默认关，
    手开先弹出明确风险提示，确认后在当前音量为零时仍暂时静音（保留此前
    音量值），交由下一步加音量防突然爆响；关闭限制恢复先前音量。
  - 蓝牙：真实启停服务并等待稳定状态，显示已配对设备数；点配对设备行弹
    可滚动的已配对列表，点设备直连；返回/重开时清理列表模态对象防止重影。
  - 显示：屏幕超时六档、歌词显示超时三档、旋转 0/90/180/270 度；旋转先
    调 `lvgl_port_set_display_rotation()` 成功后落盘。若旧配置值不在新列表
    中则先如实显示原值，点击后进入列表第一档。
  - 电源管理：充电状态、电池电压实时读取电池驱动，定时刷新；电池健康保护
    开关实际调用 `battery_set_health_protection()` 并落盘，说明仅打开时
    显示（该开关后续已统一成橙/黑滑块，见 5.14）。
  - 主题与待机时钟：可切换全局“暖纸/夜墨”两套 Harmonia 配色（纸底、次底、
    墨色、弱文字、中间灰、信号橙全部通过主题表取色，主界面画布、控件和
    新设置共用）；切换后保存并延时重启重建，确保静态画布与控件配色一致。
    待机表盘风格支持“标准作战/初号机觉醒”，选择即写回 `watchface.c`，
    睡眠锁屏不再强制重置，低电紧急态仍优先。主题/表盘用独立全局 NVS 键，
    不进配置槽位。
  - 飞地与关于：飞地进入前弹确认，确认后保存播放进度/关音频→切世界；
    失败有音频恢复路径；说明文案明确互斥与停止工作。关于显示固件版本、
    设备名、DAC、SD 总容量与已用百分比。
- 开机默认暂停：`player_controller_init()` 恢复原曲、进度和输出配置后固定
  保持 `MP3_STATE_PAUSED`，不再因上次关机前在播放就自动出声；用户点播放
  才启动解码。飞地/蓝牙独立输出链不受这条启动逻辑影响。
- 真机 release 验证（临时 `HARMONIA_SETTINGS_PROBE` + snapshot 串口探针，
  完成后已全部移除）：`build/hs_probe_serial5.log` 中 49 项 PASS / 0 FAIL。
  覆盖循环三循环回原、随机/确定性配置与运行态即时翻转并恢复、睡眠六档、
  直通确认取消不改、耳机增益三档并恢复线路、音效三循环、滤波四循环、音量
  限制取消/确认/关闭恢复、蓝牙开停稳定与设备列表模态、显示三组选项循环、
  电池健康开/关回原、表盘风格翻/还原、所有改动前音量/输出/音效/显示均恢复。
  同一轮启动实读 `state=2 has_song=1 pos=0`，证明开机暂停且已恢复歌曲现场。
  主题切换后两次重启读回 `theme=1` 的夜墨根页，再恢复暖纸并读回 `theme=0`；
  解码查看了暖纸所有子页/模态与夜墨根页，文字、边界、选中样式均正常。
- 收尾：删除主程序和设置模块全部临时宏/测试代码及头文件声明，恢复
  `build/release/sdkconfig` 的 `# CONFIG_LV_USE_SNAPSHOT is not set`，重新
  release 编译成功且无本轮新增警告；最终 `Harmonia_Player.bin` **4,124,272 B
  （0x3EEE70）**，SHA256
  `D3E037338604AB8EBBB043AD1B31A42904180FDE021D5212A0DFFDB6A912114A`。
  COM3 写 0x10000 校验成功；重启后 14s 冷启动日志出现 `audio init done`、
  `Create Harmonia Grid UI`、`App started`、`power service ready`，无
  panic/WDT/断言，也无任何临时 `@@HS_` 探针输出。验证边界：未做真实手指
  连续点按、未实际执行飞地切换（避免中断当前音频验证）、未插拔耳机验证
  增益物理响度；这些真实硬件动作仍建议后续用耳朵/手持回归。

### 5.14 全界面统一橙黑滑块与完整固件交付（2026-12-22，仅 release）

- 开关视觉按参考图统一：新增 `main/ui/harmonia_toggle.h/.c`，并加入
  `main/CMakeLists.txt` 的 `MAIN_SRCS_PLAYER`。控件是 35×17 方角轨道，
  内部 10×10 方角滑块，不使用图片、圆角或阴影。开 = 信号橙实心轨道 +
  靠右白块；关 = 透明底 + 1px 墨色空心轨道 + 靠左墨块。颜色取
  `harmonia_theme_color()`，暖纸与夜墨主题都清晰；轨道与滑块为平级子对象，
  避免 1px 描边改变坐标原点。
- `harmonia_settings.c` 中四个二态操作全部换成 `harmonia_toggle_create()`：
  播放页“确定性随机”、音频输出页“解除音量限制”、蓝牙页“蓝牙开关”、
  电源管理页“电池健康保护”。整行点击热区及真实业务/确认弹窗不变；删掉旧的
  “开/关”“已开启/已关闭”重复文字和方块。播放/音效/滤波/显示等三档以上选择
  仍用橙字表示当前值，不伪装成二态开关。
- `main_ui.c` 控制中心右上蓝牙指示也换成同款滑块，并随 33ms 状态刷新在
  `harmonia_toggle_set_state()` 更新；蓝牙格仍整格可点。播放模式、音效是多选
  状态，不是开/关，删除了原来容易被误认作复选框的 10×10 灰色装饰方块，
  三格标题统一左移到各自 `px+10`。清理了旧的 `s_cc_state_dot[]` 引用。
- 顺带修正电源管理开启后的说明字：“充电阈值”的“阈”在内置 CJK 点阵子集里
  字形破损，改为等宽的“充电上限”，仍写清限制充电由电池管理硬件执行。
- 验证用临时 `HARMONIA_TOGGLE_PROBE`（真实控件事件回放 + LVGL 快照串口回传，
  全部只用于验证，完成即移除）：第二轮 `build/hs_toggle_probe2.log` 中，
  确定性随机 0→1→0、解除音量限制 0→确认弹窗→1→0、电池保护 0→1→0、
  蓝牙 0→1（稳定）→0，以及控制中心蓝牙同轮开/关/复原；`vol=15` 全程未变。
  动态状态 `@@TP_STATE` 和 16 张 460×460 解码截图（`build/hs_toggle_shots2/`）
  相互印证：开态橙底白块、关态墨线黑块，位置/间隙与参考一致。此前首轮探针
  一度用错电源动作号且串口长传输触发自动息屏，修正为动作 44 并在探针中调用
  `power_service_note_activity()` 后全量通过；测试边界仍是回放控件事件，
  不是真实手指触摸。
- 探针清理：把 `main_ui.c` 临时宏/include/整个探针块/定时器入口全部去掉，
  恢复 `build/release/sdkconfig` 的 `# CONFIG_LV_USE_SNAPSHOT is not set`。
  release 增量构建成功，最终 `Harmonia_Player.bin` **4,124,400 B（0x3EEEF0）**，
  SHA256 `1527C93F2E6BDFD4B093207A355F315656FC07C939728403A87D08BF7DB9FFFA`。
  app 分区用例余 2%，仅剩余既有未用符号告警。COM3 写 0x10000 并校验成功；
  复位后出现 `audio init done`、`Create Harmonia Grid UI`、`App started`、
  `power_service ready`，无 panic/WDT，也无任何临时探针输出。
- **完整固件交付**（用户从本轮起要求以后每次改完都输出）：新增
  `tools/make_full_firmware.py`，默认读取 release 的 `flasher_args.json`、
  `partitions.csv` 与 `spiffs/system.npf`，输出 16 MiB
  `dist/Harmonia_Player_release_full.bin` 和 `.sha256`。镜像在
  0x2000 bootloader、0x8000 分区表、0x10000 Harmonia_Player.bin、
  0x600000 NPF1 全字库；自动检查 magic、段边界/重叠/超界、源文件逐字节一致、
  NVS 清空与 cdrom/coredump 空置、其余全部 0xFF。当前产物 16,777,216 B，
  SHA256 `CD765C854373129B9FAA43F4A01737C19974F7DDC400AD5783D1934955F87FE3`。
  已实际用 esptool 从 0x0 整片烧录该镜像（16,777,216 B，hash verified），
  复位冷启动日志正常出现字体/UI/音频/电源就绪，无 panic/WDT；以后修改后
  必须重新生成并交付同名完整镜像（整片会清 NVS，SD 卡播放列表不受影响）。

### 5.15 设置二次排版、日期时间、飞地主题重写与全屏封面（2026-12-22，仅 release）

- 设置与提示统一：顶部标题和返回按钮保持原尺寸，其余设置项按 1.5 倍放大，
  右侧当前值改为墨黑色；循环/二选一项目改为点击弹出列表，与飞地界面同为
  纸底墨线大字风格。`ui/toast.c` 改为全局黑底白字、8px 小圆角、无倒计时环，
  固定 2 秒后 220ms 透明度渐隐；兼容保留的 `ui_toast_show_ms()` 也忽略旧
  时长参数。`main_ui.c` 的私有 Toast 已删除，统一走全局 `ui_toast_show()`。
- 九宫格第 7 格改为「日期时间 / DATE / TIME」：可设置本地日期、时间、时区，
  时间格式可在 24/12 小时制间切换；日期、时间、时区面板复用 `time_date_popup`，
  时区修改按绝对时刻不变换算 RTC 墙钟。原空白格不再保留。
- 安全飞地界面整体重写为与播放设置一致的暖纸/夜墨主题（两个界面共用
  `harmonia_theme_color()`）：默认页「安全飞地 / ENCLAVE」、右上「回到交互域」，
  两行 USB声卡/USB存储带图标与说明；模式占用时两行降低透明度且仍提示需重启。
  UAC 状态页改为浅底黑字的「USB声卡 / USB AUDIO CLASS 2」，保留连接状态轮询、
  CS43131 音频信息与 USB 主机控制。原有 UAC/MSC 后端完整保留；MSC 页改为
  「USB存储 / USB MASS STORAGE」纸底页面，保留容量、连接状态、安全弹出提示。
- 离开飞地改为自绘确认弹窗（取消/返回交互域）与全屏「系统切换 / 正在回到
  交互域」过渡：保存进度并关闭飞地后延时 150ms 真正 `esp_restart()`。修复了
  设置页「进入飞地」只提示不重启的问题：确认后保存播放现场、停音频、写入
  世界请求位，显示「正在进入安全飞地」过渡并延时 400ms 主动 `esp_restart()`。
- 新增右侧中上部左滑全屏封面：`main_ui.c` 扩展 `PAGE_COVER/SHEET_COVER`，
  手势起手限制在 x≥300、y=40..286 的右侧空白/频谱区，避开顶栏、左缘曲库、
  底部歌词、波形进度和播放控制。全屏层为纯黑底，封面经 `cover_jpeg_decode_fit()`
  等比完整居中显示（不裁切、不拉伸），当前无封面回退默认封面。
- 封面加载为独立低优先级 Core1 任务 `cover_view`（8KB PSRAM 栈、优先级 1，
  低于音频播放任务）：优先 `.npd` 内嵌图，缺失时由 `cover_art_find()` 回退
  音频内嵌/同目录图，后台解码完成后持 LVGL 锁换上。带请求代号、曲目编号与
  路径三重校验，切歌/关闭/重开时丢弃过期结果；最多保留一张约 423KB 缓存，
  预览层可点按或右滑跟手关闭。复用抽屉 33ms 主定时器请求/刷新。
- 验证与边界：飞地主题重写的四个页面已在真机 release 快照确认（默认页双行
  不重叠且完整展示、UAC 页、返回确认弹窗、USB存储页；日志/截图位于构建目录
  的探针产物，均已从源码移除）。全屏封面的临时探针版本曾成功编译，但烧录时
  开发板已因息屏暂停 10 分钟自动关机、COM3 不存在，未取得真机截图或实际
  手势验证；设置日期时间/排版改版亦未完成新的逐页真机回归。探针源码、header
  声明、启动入口与临时 snapshot/BOOT_TO_INNER 配置均清理并恢复。
- 清洁 release 构建成功：当前源码在无 `HARMONIA_SETTINGS_PROBE`、
  `IW_VERIFY_PROBE`、`COVER_VERIFY_PROBE` 且关闭 LVGL snapshot 后重新配置
  编译；app 大小 **3,966,944 B（0x3C87E0）**，分区余量 `0x37820`（5%），
  仅剩既有未调用符号告警。`Harmonia_Player.bin` SHA256
  `DB8D736BD259CF52A8F4E5C3E6EF3279FBD7B746686D06D03ABBB6E59ABF2A71`。
  **清洁版尚未烧录到板卡**（构建后 COM3 不存在），真机最终回归待设备重新连接。
- 完整固件已按新 release bin 重打：`dist/Harmonia_Player_release_full.bin`
  （16,777,216 B），SHA256
  `B65F96C616DD83F4EAB46A97CA11A1A90779FA63B94D59D1B4B0CF697A5F5076`；
  `.sha256` 同步更新。打包器已校验 bootloader/分区表/app/字体 magic、app 与
  当前 release bin 逐字节一致、NVS 清空、空分区为 0xFF。由于设备未在线未能
  再次整片烧录；在设备恢复后应先烧录该完整镜像并补做封面/进入飞地真机验证。

### 5.16 设置九宫格居中与交互细节收尾（2026-12-22，最终仅 release）

- 根九宫格顶部居中增加「系统设置」，标题沿用 16px 点阵 130% 缩放的顶栏字号；
  仍保留右上角方形描边返回按钮与下方墨线。九格保持固定 3×3，不再保留空白格。
- 九格图标与中文标签作为一组在格内垂直居中：普通图标放在 y=27，标签放到
  y=83，并统一以 16px 点阵 150% 缩放到 24px（水平、垂直轴都取标签自身中心），
  图标中心在各列内对齐，标签在各列内对齐；四字项目「音频输出 / 电源管理 /
  日期时间」均可完整显示不裁切。实测首行像素范围为 y=84..161，组中心 122.5，
  格中心 123；其余两行同样对齐。
- 第 7 格「日期时间」不再用铃铛：改为自绘 34×34 的实心圆形表盘（随暖纸/夜墨
  主题反相取墨色/纸色）与两根圆头粗指针（12 点方向长针、3 点方向短针），
  尺寸与相邻图标相称，格内位置与其余八格图标对齐。
- 所有点击切换选项的弹窗列表（循环/播放模式/自动随机/睡眠/输出/增益/音效/
  滤波/屏幕超时/歌词超时/旋转/时间格式）删除“当前 / ”前缀，只保留当前选项
  的橙色文字；选中项颜色与深色未选项形成明确区分，点击其余选项照常切换。
- 设置 → 播放：仅该子页把中文标题从 y=7 下移到 y=13，英文副标题从 y=45
  下移到 y=47。新版快照像素实测中文墨迹 y=14..37、英文 y=50..59，两行
  中间留 12px 空档；较旧的 y=7/45 基线，行距收紧且整组中心向下移动；
  其余子页顶栏不变。标题仍为 130% 字号，行位置避让下方列表。
- 音频输出 → 耳机增益：非耳机输出（线路/直通）点击时不弹选项列表，改为在
  屏幕底部居中显示全局黑色圆角 Toast「需要输出为耳机」；耳机输出时仍正常
  打开 0.5V/1.0V/1.73V 列表。线索来自 `config_store_get_output_profile()`。
- 真机验证（临时 `HARMONIA_GRID_PROBE` + LVGL snapshot RLE 串口回传，验证后
  已全部移除）：`build/hs_round7_probe2.log` 解出 5 张 460×460 实测快照
  （`build/hs_round7_shots2/`）。根页标题、九格图标/标签居中（像素框测量见上）、
  新圆形表盘、150% 字、无空格；播放页紧凑标题；循环模式弹窗仅有橙色选中项，
  列表完整；点耳机增益不弹列表且出现在底部的「需要输出为耳机」。音频输出页
  整页 24px 行文与说明未溢出。探针还曾误发错动作号导致截图重复，修正后重跑，
  两次日志都仅留在 build，未进源码。
- 探针清理与最终构建：恢复 `main_ui.c` 至提交版（无任何探针符号），删除
  `build/release/sdkconfig` 的 `CONFIG_LV_USE_SNAPSHOT=y` 并由 Kconfig 重新
  生成 `# CONFIG_LV_USE_SNAPSHOT is not set`；重新编译 release 成功，app 大小
  **3,967,344 B（0x3C8970）**，分区余量 0x37690（5%），仅有既有未使用符号
  告警。`build/release/Harmonia_Player.bin` SHA256
  `4E6813963AF21C07FC83BE22B89AB2E15AFB4C8315325120C81024D9207A0FF8`。
  最终二进制经 COM3 烧录（`build/hs_final2_flash.log`，Wrote/Hash of data
  verified 齐全），冷启动 `build/hs_final2_boot.log` 到 `App started`，启动
  状态为第一首暂停（`new firmware startup: play first song #0 then pause`），
  `audio init done` / FLAC 打开 / CS43131 等正常，无 panic/WDT/断言或探针输出。
  这覆盖了 5.15 中“清洁版尚未烧录”的临时状态。
- **完整固件**：已由最终 release 重新打包
  `dist/Harmonia_Player_release_full.bin`（16,777,216 B），SHA256
  `8760D5F606D8B72AA7421AC73A8902F570E3410F88B64E327C3C66CCA31AE7BB`；
  `.sha256` 同步更新，打包器 9 项校验全部 `[OK]`。该镜像是 5.16 最终版的
  单文件整片烧录产物（0x0 起，包含 bootloader/分区表/app/NPF1 字库，NVS 擦除），
  后续每次改动均按用户要求继续输出同名完整文件而不是只交 app bin。

### 5.17 蓝牙搜索配对与子页顶栏统一（2026-12-22，最终仅 release）

- 设置 → 蓝牙：蓝牙开关开启后新增第三行「搜索设备」（`ACT_BT_SEARCH`），
  关闭时只保留开关、已配对设备两行和“开启蓝牙后可搜索附近的新设备”的说明。
  进入搜索时会等待蓝牙协议栈就绪，并留 700ms 异步启动过渡，避免把旧扫描
  结果或启动中状态误报为“未发现设备”。
- 搜索弹窗（380×418）标题「搜索设备」：状态行依次显示“正在启动蓝牙…”
  “正在搜索…（已发现 N 个）”“未发现设备，请让耳机进入配对模式”或
  “搜索完成，共 N 个设备”；结果列表可纵向滚动，最多预建 16 行，显示设备名
  与 RSSI（未知 RSSI 留空，空设备名兜底「未知设备」）。底部提供「关闭」与
  「重新搜索」。`harmonia_settings_tick` 每 200ms 原地更新文字/显隐，不重建
  弹窗对象；`hs_bt_scan_refs_clear` 在关闭时清空全部行指针，防止悬空访问。
- 点击结果：先复制当前扫描条目，若设备表已满 5 台且是新设备则提示
  「最多保存 5 个设备，请先删除一个」并拒绝；否则调用
  `bt_service_scan_connect(idx)`、关闭弹窗、返回蓝牙页并显示
  「正在配对 / <设备名>」的全局黑底白字 Toast。配对入表后，蓝牙页的
  “配对设备 N 台设备”数量由 `harmonia_settings_tick` 动态同步，不必重进页面。
- 未改动 `bt_service.c` / `bt_store.c` 的扫描和配对实现：复用其 16 条结果、
  约 12.8s 经典扫描、3 分钟无连接自动关闭以及设备表上限 5 台。蓝牙页的
  `ACT_BT_TOGGLE` 仍走真实 `bt_service_set_enabled()` / `bt_service_is_enabled()`，
  并继续用橙底白块 / 墨线墨块的自绘开关。
- 设置子页左上标题统一：`hs_header()` 改为和播放页相同的
  `hs_header_at(cn, en, 13, 47)`。播放页原本就是 13/47，其余 8 个设置子页
  一并采用同一坐标与 130% 中文标题，不再保留旧 y=7/45 样式。
- 真机验证：临时 `HARMONIA_BTSCAN_PROBE` + 串口 LVGL snapshot RLE 回传
  （`build/hs_bt_scan_probe2.log`，已从源码全部删除）。真机蓝牙栈从关闭
  开启后 `power_state=2`；点击搜索的真实扫描从 `active=1, count=0` 到
  13.043s 后 `active=0, count=0`，对应弹窗显示搜索中与无设备提示。为验证
  有结果的排版和点击配对，探针临时注入 5 条可识别扫描结果（含长中文名称），
  截图显示「搜索完成，共 5 个设备」、五行设备名/信号强度和底部两个按钮；
  点击第一行后 Toast 为「正在配对 / AirPods Pro 2」、弹窗关闭、已配对设备
  数从 0 变 1。随后清理注入条目并关闭蓝牙，最终 `store=0, enabled=0, power=0`。
  截图位于 `build/hs_bt_scan_shots2/`（`r8_bluetooth_off/on`、`r8_scan_searching`、
  `r8_scan_done`、`r8_scan_results`、`r8_pair_toast`、`r8_after_pair`）。
- 探针清理后重新构建最终 release：`main_ui.c`、`bt_service.c` 已恢复提交版，
  临时 `CONFIG_LV_USE_SNAPSHOT` 关闭且源码无探针标记；仅
  `main/ui/harmonia_settings.c` 保留本轮功能。`build/release/Harmonia_Player.bin`
  3,970,448 B（0x3C9590，app 余量 0x36A70 / 5%），SHA256
  `A5691F9D4B3BC672EA5248D2D9C3A7ED1670447C0896E6299B91A650AD2327D4`；
  `idf.py -B build/release -p COM3 flash` 回报 Wrote/Hash of data verified，
  冷启动 `build/hs_bt_scan_final_boot.log` 到 `App started`，第一首暂停、FLAC
  打开与 CS43131 初始化正常，无 Guru/panic/WDT/assert。
- **完整固件**：`dist/Harmonia_Player_release_full.bin`（16,777,216 B），SHA256
  `c0e165940054d08acdaf216f2a053239132a19ed34bc74197255cf61487f7c8b`；
  打包器 9 项校验全部 `[OK]`，`.sha256` 同步更新。

### 5.18 确认弹窗、蓝牙设备删除与插拔线电量连续性（2026-12-23，最终仅 release）

- **电量显示**：`main/core/hardware/battery.c` 的放电/待机路径不再将连续
  E-Gauge 读数与静置 OCV 做 60/40 混合，也不再用 `|gauge - OCV| > 8%`
  硬切换。带载时电池电压会比静置开路电压低 30~80mV；原逻辑在拔掉充电线后
  从 4.2V 掉到约 4.05~4.10V，会瞬间落入约 85% 的电压估算，导致 98%→85%
  的跳变。现在有效 E-Gauge 直接作为正常显示值，插线充至 99% 后拔线可连续
  保持约 99~100%。保留的电压兜底只用于：gauge 越界/无效；gauge=0 但电压
  仍高于 3600mV（异常空读数）；OCV 估算已跌到 5% 以下（低电安全阈值，
  持续 60s 的保护逻辑保持不变）。`battery.h` 的规则和注意事项同步更新。
- **确认/取消弹窗**：Harmonia 设置的共享确认框 `hs_confirm_modal()`（解除
  音量限制、切换直通输出、重启进入飞地）统一为 400×232 纸底/墨线面板；
  标题、正文、按钮统一以 16px 字体 `transform_zoom=295`（+15%）。两个按钮
  等宽 172×42、间隔 16px，总宽 360px，左右各 20px 严格居中，文字在按钮
  几何中心缩放，两键文字纵向对齐。飞地内 `inner_world_ui.c` 的「回到交互域？」
  确认层同步为同尺寸、同字号、同左右坐标和同 y 的按钮。仍由日期/时间入口
  呼出的 `time_date_popup.c` 四类带「取消/保存」弹窗（日期、时间、时区、
  小时段）也把标题、标签、滚轮、操作按钮文字统一缩放 295，原有暗色布局和
  等宽居中操作行保留。
- **蓝牙已配对设备**：已配对列表改由 `harmonia_settings.c` 的
  `hs_show_bt_list()` 绘制（400px 宽，行高 56px）；标题、设备名、关闭按钮
  统一以 `transform_zoom=384` 放大 50%。每行右侧新增独立「删除」按钮，点击
  弹同版确认框「删除已配对设备？」，确认后调用 `bt_service_forget(idx)`
  （断开连接 → 移除蓝牙绑定 → 删除存储记录）。删除动作与左侧回连热区分开，
  避免误触；超过显示宽度的设备名改为固定单行、省略号截断，不换行压行。
  配对设备数量继续由 tick 轮询 `bt_store_count()` 实时更新。
- **验证**：临时串口 LVGL snapshot/模拟点击探针（最终已全部移除，源码无
  `HS_DIALOG_PROBE`/`@@DP_` 标记，`main_ui.c` 无改动）在真机确认：三类
  确认框排版对齐且字号放大；已配对列表用原记录 `MEIZU EP51` 加 3 个测试
  设备显示 4 行，长名称省略号不压行；点击第 4 行删除并确认后，异步 count
  从 4→3；清掉其余测试条目后剩原记录 1 台。中间一次自动删除误触了唯一
  原始记录，已立即按意外发生前导出的 NVS 原始记录中的 BDA
  `B8:69:C2:EF:25:95`、名称 `MEIZU EP51`、音量 15 完整恢复；最终清版冷启动
  日志 `bt_store: loaded 1 device(s), bt_enabled=0`。电量逻辑因用户未实际
  拔线，只做插线态采样与代码路径验证（不将无实测写成已实测）。
- **最终产物**：探针关闭、`CONFIG_LV_USE_SNAPSHOT` 恢复关闭后，release
  `build/release/Harmonia_Player.bin` 3,971,280 B（0x3C98D0，app 分区余
  0x36730 / 5%），SHA256
  `8DB1C87BB3CACC1ED1EF7C1CC5DCF91BB18517E832859244E1ECE8DE499E230C`。
  `idf.py -B build/release -p COM3 flash` 回报 Hash of data verified，冷启动
  正常到 `App started`，第一首暂停、蓝牙驱动加载 1 台已配对设备，无
  Guru/panic/WDT/assert。完整固件 `dist/Harmonia_Player_release_full.bin`
  （16,777,216 B）SHA256
  `f2f32ef40a2ee84d3efa755ba081d1c8232c232d004d6b90bb39e4c4160ea205`，
  打包器 9 项校验全部 `[OK]`，`.sha256` 同步更新。

### 5.19 过采样滤波五档重构：统一语义、CS43131 切换与迁移（2026-12-23，最终仅 release）

- **统一 API**：`audio.h` 不再暴露原始寄存器值，新增
  `audio_dac_filter_t`：`AUDIO_FILTER_FAST_MIN`（陡峭 / 最小相位，默认）、
  `AUDIO_FILTER_FAST_LIN`（陡峭 / 线性相位）、`AUDIO_FILTER_SLOW_MIN`
  （缓慢 / 最小相位）、`AUDIO_FILTER_SLOW_LIN`（缓慢 / 线性相位）、
  `AUDIO_FILTER_NOS`（无过采样 NOS）。`audio_set_dac_filter()` 是唯一设置
  入口（成功才持久化，I2C 失败不写 NVS，未上电时由驱动暂存）、
  `audio_get_dac_filter()` 返回当前生效档位、`audio_get_dac_filter_name()`
  返回统一界面名称。`cs43131.h` 的旧 raw 枚举/接口同步改为该枚举，并补
  `cs43131_get_pcm_filter()`。
- **寄存器含义**：0x090000 Bit7 `SLOW/FAST`、Bit6 `线性相位/最小相位`、Bit5 NOS；
  五档分别对应 `00/01/10/11/100`。驱动按此生成 bit 位并保留寄存器
  Bit[0] DEEMP、Bit1 HIGH_PASS 等低 5 位原值；初始化时仍显式使能高通
  （raw 0x02/0x42/0x82/0xC2/0x22）。不再用旧 `CS43131_FILTER_*` 名称混淆
  「最小相位 = 低延迟」「线性相位 = phase-comp」。
- **切换时序**：运行时先在 0x090003 保留原静音位并置 PCM 软斜坡、双声道静音，
  等待 150ms；随后**读-改-写** 0x090000，仅替换 Bit[7:5] 后再写回；只有
  I2C 成功才更新驱动缓存，最后恢复原静音位并恢复软斜坡。继续使用
  `s_filter_switching` 防重入，避免旧设置页/切换操作并发写寄存器爆音。
  `audio_init()` 在 `cs43131_init()` 前调用 `audio_restore_dac_filter()` 暂存
  配置，上电初始化时写入上次选择；`audio_shutdown()/recover()` 复走同一
  init 路径，因此掉电/飞地返回后也保持原档。
- **NVS 与迁移**：仍由 `config_store.c` 独占 NVS 写入；新键
  `config/dacfilter2` 保存**逻辑档位 0~4**（`CONFIG_STORE_DAC_FILTER_COUNT=5`
  默认0）。旧键 `config/dacfilter` 只读兼容：新键有效时完全优先；没有有效
  新键才读取旧 raw，并将 `0x02→0、0x42→1、0x82→2、0xC2→3、0x22→4`
  迁移写入新键，避免旧 raw 0x02 被误当成逻辑2。其他 raw 值安全回默认0；
  不修改旧键内容。设置器只接受 `AUDIO_FILTER_MAX` 内逻辑值。
- **界面**：`harmonia_settings.c` 的音频输出页值、选择弹窗（5项）、所有旧
  `main_ui.c` 与旧 `settings/settings_page_audio.c` 引用统一改走
  `audio_dac_filter_t`；选项顺序即上表，选中项橙字。说明区改为直通/1.73V
  安全提示 + 五档真实特性（陡峭最小：20kHz内衰减最少、抑制最强；陡峭线性：
  群延迟一致但有预振铃；缓慢最小：高频略降、阻带抑制较浅；缓慢线性：
  群延迟一致、同样有预振铃；NOS：关闭插值，有高频滚降和镜像）。
- **验证**：临时 `HARMONIA_FILTER_PROBE`（已从源码/构建中彻底清理）在真机
  LVGL snapshot + RLE 回传并模拟点击：初始 `cfg=audio=hw=0` 名称
  「陡峭 / 最小相位」；弹窗五档完整、文字未溢出；选 NOS 时三处状态=4，
  驱动日志 `pcm filter -> nos (idx=4, mute_bits=3)`，重启后
  `dac filter restore prepare: 无过采样 (NOS) (4)` 且截图一致；切回最小相位
  后恢复0。再人为写旧 raw `0xC2` 并擦新键重启：
  `config_store: migrated dacfilter raw 0xc2 -> filter 3`，
  `cfg=audio=hw=3` 显示「缓慢 / 线性相位」，随后恢复原档0并落新键；全部
  `PASS`。截图见 `build/hs_filter_probe_shots/`，日志
  `build/hs_filter_legacy2.log`。测试结束已还原电平/配置并删除探针。
- **最终产物**：关闭临时探针和 `CONFIG_LV_USE_SNAPSHOT` 后重新 release：
  `build/release/Harmonia_Player.bin` 3,972,176 B（0x3C9C50，app分区余
  0x363B0 / 5%），SHA256
  `13D3B94FAEB2F540998FCEAE54FD0E19DF22306443E486BE4390345BA53E68C3`。
  `idf.py -B build/release -p COM3 flash` 成功（Hash of data verified），
  冷启动 `build/hs_filter_final_boot.log` 正常到 `App started`，第一首暂停，
  日志 `dac filter restore prepare: 陡峭 / 最小相位 (0)`，无 panic/WDT/assert。
  完整固件 `dist/Harmonia_Player_release_full.bin`（16,777,216 B）SHA256
  `F671EDF4E9F62DF8B942656789F40535B93560A17F380A1F50314349AC62854B`，
  打包器9项校验全部 `[OK]`，`.sha256` 同步更新。

### 5.20 曲库与歌词统一全字库，曲库主字号放大 80%（2026-12-23，最终仅 release）

- **根因**：曲库标题和歌词原先使用 `harmonia_font_cjk()`（内嵌 16px 常用字 +
  NPF 24px fallback）。同一个字符串里，常用字命中内嵌 16px，稍生僻的字命中
  24px 全字库，造成字号忽大忽小、基线不齐和疑似方框。固定 UI 文案用这条
  16px 链没有问题，动态歌名/歌词正文必须整段使用同一全字库。
- **新增字体入口**：`harmonia_fonts.c/.h` 增加 `harmonia_font_content()`，
  直接返回 `system_font_get()`（24px NPF，缺失时回退旧 CJK 字体）。曲库标题、
  文件夹名和全屏歌词全部改走该入口，不再允许 16/24px fallback 混排。
- **曲库标题放大**：`LIB_TITLE_FONT_ZOOM=307` 使 24px NPF 的视觉字号约为
  28.8px（原主字号 16px 的 180%，即放大 80%）。`transform_zoom` 不参与 LVGL
  排版，因此把逻辑宽度反算为 `260×256/307=216px`，缩放后视觉宽度仍为约
  259px；左锚点、`y=7`，可见区域不再碰到行底或右侧类型列。编号与右侧类型
  标签保持原来的次级信息层级。
- **截断与滚动**：未选中的曲库标题用 `LV_LABEL_LONG_DOT`。LVGL 的 dots 模式
  只有在固定高度且内容确实纵向溢出时才会生成 `...`；最初保留自动高度时
  省略号会被换到不可见下一行。因此标题显式设置
  `lv_obj_set_height(..., lv_font_get_line_height(f_title))`。选中的当前歌曲
  切到 `LV_LABEL_LONG_SCROLL_CIRCULAR`，并按 5200ms 周期横向循环显示完整
  长标题；只在模式变化时调用 `lv_label_set_long_mode`，不因纵向滚动刷新
  反复重置动画。目录行没有选中态，长目录名同样单行省略。
- **歌词**：11 行歌词与空状态提示之外的正文改用 NPF 24px。为了保持视觉字号
  层级，把原 16px 字体的 zoom 492/384/360/338 换算成 NPF 24px 的
  328/256/240/225，仍约为 30.75/24/22.5/21.1px；逻辑排版宽度统一按
  `416×256/zoom` 反算，使各档视觉宽度一致、换行位置稳定。320ms 居中滚动
  与当前/相邻/其它行的颜色层级保持不变。
- **真机验证**：临时 `HARMONIA_LIB_PROBE`（已彻底清理）通过 LVGL snapshot
  RLE 与模拟触摸自动打开曲库并切文件夹/歌词截图，日志
  `build/hs_lib_after2.log`，截图 `build/hs_lib_after2_shots/`。对照基线
  `build/hs_lib_before2_shots/`：修复后「蔡诗芸」「嗵嗵」「嚣张」等不再
  出现同词大小字混排；未选中长标题正确以 `...` 截断（全部曲目如
  `Boy Blu – Sign ...`、`DizzyDizzo(蔡诗...`；文件夹如
  `勃兰登堡协奏曲（...`）；当前选中第一行在截图中已横向位移显示
  「hemian Rhapsody」，证明循环滚动启动；全屏歌词各档字体统一，无大小
  不一或方框，行宽和居中正常。
- **最终产物**：关闭探针并恢复 `CONFIG_LV_USE_SNAPSHOT` 后重新 release：
  `build/release/Harmonia_Player.bin` 3,972,432 B（0x3C9D50，app 分区余
  0x362B0 / 5%），SHA256
  `7241EE1794F079209FDF3C4B55B2C05B2B088966CC293C686ECCBC32F1134EA3`。
  通过 COM3 烧录并冷启动验证到 `App started`，首曲仍暂停，无
  panic/WDT/assert。完整固件 `dist/Harmonia_Player_release_full.bin`
  （16,777,216 B）SHA256
  `06D85C56B426F54893DE09A6A12EE9D981C497608D52B10F13D093D3FCB3E81E`，
  打包器 9 项校验全部 `[OK]`，`.sha256` 已同步。

### 5.21 控制中心/曲库细调、手势歌词回顾与日期时间弹窗统一（2026-12-23）

- **控制中心**：蓝牙/播放模式/音效三格的状态值由 563 缩放改为 478
  （约 29.9px，较小 15%）；底栏睡眠与输出状态由 512 改为 307
  （约 19.2px，较小 40%）并下移到 y=402，不再压住上方标题。底栏四项
  标题继续统一用相同的宽度、中心锚点与 512 缩放，保证“设置/睡眠/输出/时钟”
  同一条水平中心线。
- **曲库**：标题字号缩放从 `307` 改为 `215`（24px 全字库约 20.2px，
  缩小 30%），长标题仍单行省略、当前项仍循环滚动。修复文件夹过滤：
  打开文件夹时记住 `s_lib_folder_active/song_start/song_count`，
  `lib_view_bounds()` 只返回该目录区间，点击“全部曲目”后清空过滤；
  行号仍显示全局序号。真机日志验证 `a1` 目录 342 首与
  “勃兰登堡协奏曲（分轨版）”目录 8 首（编号 343~350）各自正确显示，
  切换“全部曲目”恢复 350 首。左缘右滑打开曲库的跟手采样从 33ms
  主定时器拆为 8ms `s_sheet_drag_timer`，主定时器只做文本/频谱刷新；
  松开时仍保留 gesture 回调的最后一点补帧。
- **歌词手势**：沿用 11 行轻量窗口，新增手动追踪状态。歌词页顶部窄条
  向下仍是收回抽屉；顶部窄条向上，或从任意歌词区开始上下拖动，会进入
  手动浏览。每跨 50px 重排窗口，残余位移叠加到滚动容器，支持从首行到
  末行；到达边界只留 30px 回弹。暂停时手动浏览保持在用户停留处，不启动
  自动归位；播放中松手 1.5s 后自动回到当前播放行，暂停后再恢复播放也会
  重新跟随。换歌/歌词状态变化/重新打开歌词时清空手动状态。
- **日期时间弹窗**：`time_date_popup.c/.h` 由旧暗色黄按钮主题统一为
  Harmonia 暖纸/夜墨：纸底、墨线和墨字、信号橙当前项/保存、
  纸底墨线的取消。设置入口改名“日期设置”，三个弹窗标题为
  “日期设置/时间设置/时区设置”；时间统一按 `time_date_format_time()`
  与 24/12 小时制显示（12 小时制显示上午/下午）。分隔线贴齐 32px
  标题区下沿；时区弹窗增加“时区”列标题，使用与日期、时间相同的
  `roller_column_create()`、面板高度与滚轮样式。
- **验证**：临时 `roundtime` 探针已移除，`CONFIG_LV_USE_SNAPSHOT`
  已恢复关闭。真机日志确认：播放中手动上滑后
  `manual=1 center=4`，1.5s 后 `manual=0 center=9`；
  暂停后手动滚动仍 `state=2 manual=1`，恢复播放后自动回当前行。
  LVGL snapshots 见 `build/hs_rt_shots4/`、`build/hs_shots_r3/`、
  `build/hs_shots_r4/`、`build/hs_shots_r5/`（测试串口偶有丢字节，
  只采用解码完整的截图）。控制中心、曲库新字号及目录过滤截图人工核过；
  8ms 拖动改善为代码路径验证，仍需以真机触摸手感为准。
- **最终产物**：关闭探针后重新 release：
  `build/release/Harmonia_Player.bin` 3,974,752 B（0x3CA660，app 分区余
  0x359A0 / 5%），SHA256
  `E5218825A393E38A06A2AB09E3D9A9BD09127CFCE9AA58CC32E2CFD67EAA44DD`。
  已通过 COM3 烧录并冷启动到 `App started`，无 panic/WDT/assert。
  完整固件 `dist/Harmonia_Player_release_full.bin`（16,777,216 B）SHA256
  `DC2707E9C9A310B7BA36F8C1A40F692A4A540A2783CCFA8068213D45E5D30317`，
  打包器 9 项校验全部 `[OK]`，`.sha256` 已同步。

### 5.22 UI 细节收口：曲库、控制中心、说明字号与滤波文案（2026-12-23）

- **控制中心**：底栏四列改为在 114px 高的区域内真正居中：标题由
  `y=351` 调到 `y=388`，睡眠/输出状态由 `y=402` 调到 `y=430`，保持
  缩小 40% 的 `zoom=307`（约 19.2px）。按像素实测对四列各做 0～2px
  水平微调（`k_tile_nudge_x`），字墨中心与各自列中心差不超过 0.5px；
  状态位于标题下方 13px，不再遮住标题。顶部蓝牙/播放模式/音效三格
  维持上一轮缩小 15% 的 `zoom=478`（约 29.9px）。
- **曲库**：歌名/目录名字号由 `zoom=215` 提至 `237`，即 24px 全字库
  的约 22.2px（较上一轮放大 10%）。文件夹视图标题仍以单行 `DOTS`
  省略并保留最右 `>`；全部曲目视图不再绘制文件格式列，标题区域从
  `260px` 扩到 `304px`，按字号反算逻辑宽度，长歌名仍正常显示省略号，
  当前选中项继续循环横向滚动。目录点击后的过滤状态延续上一轮实现，
  截图验证“勃兰登堡协奏曲（分轨版）”为全局 343～350 号共 8 首。
- **主界面**：删除播放主界面左右/上下滑动提示的弱灰 `<`、`^` 两个
  非必要箭头及唯一使用它们的 `f_icon12`，保留播放控制、进度/波形、
  栏位分隔等有功能或主题结构作用的线条；清理后不再新增未使用变量警告。
- **设置页**：
  - 播放页删除底部操作说明；蓝牙（开关两种状态）删除底部配对说明；
    显示、主题、日期时间页也删除底部说明块。
  - 新增 `hs_note80()`：使用 `harmonia_font_content()`（NPF 24px）以
    `zoom=205`（约 19.2px，即设置项“输出模式”24px 的 80%）缩放；因
    LVGL 的 transform 不参与排版，逻辑宽度按 `visible_w×256/205`
    反算后再绘制，确保换行、行尾和右边界稳定。说明颜色改用 `s_pal.ink`
    （暖纸主题即近黑，夜墨主题自动适配高对比前景色）。
  - 飞地页保留一段橙色 16px 互斥警告，仅底部说明改为 `hs_note80`、
    `y=270`；关于页底部两行说明同规格、`y=333`。排版截图确认无重叠。
  - 音频输出页说明改为 `hs_note80(16,305,438)`：保留一行直通增益安全
    提示，并把参考文档五档说明压缩为每档一行（保留听感关键词与主要
    曲风），六行全部完整显示至 y≈455。因原文每档换行后需约 10 行、
    超出设置页下半区，故采用每档一行的精简版，而非原样全文。
  - 为消除说明文字与界面选项的用词不一致，把 `audio.c` 的面板显示名
    和旧设置页选项表由“缓慢 / …相位”统一为参考文档的
    “缓降 / …相位”；枚举值与寄存器映射不变。
- **真机验证**：临时 `hs_task3*`、`hs_t3lib_probe` 探针和
  `CONFIG_LV_USE_SNAPSHOT=y` 已全部移除/恢复；最终 COM3 flash 后启动到
  `App started`。LVGL snapshot 逐页核过：控制中心底栏黑墨标题中心
  x=57.5/172.5/287.0/403.0、y=403，状态字墨 y=431..447；音频页六行
  说明全部无截断且单位/选项名一致；曲库全部/文件夹/过滤三张截图见
  `build/hs_t3lib_shots/`，选中长标题循环滚动、非选中长标题单行省略，
  目录项保留箭头，过滤只显示 8 首目录歌曲。截图解析偶发串口丢字节时
  重新采集，只引用完整解码结果。
- **最终产物**：`build/release/Harmonia_Player.bin` 3,960,944 B
  （0x3C7070，app 分区余 0x38F90 / 6%），SHA256
  `181F9BA8384ECA6D61C0ABD0A9442F9CA10E35353277140692AB2D1C0295319D`；
  16MiB 完整固件 `dist/Harmonia_Player_release_full.bin` SHA256
  `3D3A89064C7C9E8F59F94E72903D9FEE40B88CC9D6DADF6B56858D7C0B89237D`，
  打包器 9 项检查全部 `[OK]`，`.sha256` 已同步。

### 5.23 设置说明放大到输出模式的 90%，音频说明完整可滚动（2026-12-23）

- **统一字号**：设置项“输出模式”的值以 24px 全字库显示；底部说明
  改用 `HS_NOTE90_ZOOM=230`，即 24×230/256≈21.6px，为它的 90%。
  说明仍用 `harmonia_font_content()` 与 `s_pal.ink`：暖纸主题即近黑，
  夜墨主题相应变为高对比浅色，不在深底上硬写纯黑。`hs_note80` 重构成
  可按父对象放置的 `hs_note90_label`，飞地、关于的底部说明保留原坐标，
  飞地上方的橙色安全警告保持原字号和颜色。
- **音频输出**：说明区从 y=305 下移到 y=315，距“解除音量限制”行的
  底部分隔线（y=304）由 1px 增加到 11px。新建 438×140 的只读纵向
  滚动视口（外层换算为 488×156 逻辑尺寸并设 `zoom=230`），右侧显示
  4px 信号橙滚动条；正文宽度再扣 12 逻辑像素，不压滚动条。
- **完整文案**：保留直通增益安全提示，其后按 `G:\说明.txt` 原样写入
  五档滤波的完整听感与适配曲风（不删词、不改写）。仅在最后一条的
  “黑胶转制音源、”后手工换行，避免“音。”孤字独占一行；整段文字
  在 LVGL 自动折行下超过视口高度，可上下滑动查看全部。
- **真机验证**：临时探针注入真实 LVGL pointer indev，在音频说明区从
  (210,420) 按住向上拖到 (210,340)，`@@NOTE90 audio_top ... top=0
  bottom=228`，`@@VT press/release` 后 `audio_after_swipe ... top=87
  bottom=141`，程序滚到底为 `top=228 bottom=0`；三张 snapshot
  `build/hs_note90_touch_shots/n90_audio_top|swipe|bottom.png`
  全部完整解码（211600/211600 像素）。顶部确认安全提示+第一、二档，
  中段确认三、四档，底部确认最后两行及“复古老录音。”不再孤字。
- **收尾**：所有探针引用、调试访问器及 `CONFIG_LV_USE_SNAPSHOT`
  已移除并恢复关闭；生产 release 重新编译、COM3 烧录并启动到
  `App started`，无 panic/WDT/assert。最终 `Harmonia_Player.bin`
  3,961,408 B（0x3C7240，app 分区余 0x38DC0 / 6%），SHA256
  `E7CD7FFC9E79890388C8C5B3FAE2EA6EA3168421733C665A7FD561D701DC927C`；
  16MiB 完整固件 SHA256
  `1F2DEBDA18038F0B6473E70D60E00C04DFBA716311F28297427C34583501D6C7`，
  打包器 9 项检查全部 `[OK]`，`.sha256` 已同步。

### 5.24 3.1_release 正式版：清理死代码、全量重建与发布（2026-12-23）

- **清理范围**：删除 `main_ui.c` 中已被 Harmonia 设置替代的旧九宫格回调、
  旧确认层与旧缓存字段；删除 `config_store.c` 未调用的槽位辅助函数、
  触摸驱动的未使用 ID/手势变量、`usb_trace.c` 未启用的 TAG，以及
  `lyrics.c` 仅在串口歌词调试编译时才用到的 `fmt_time`。所有在用功能、
  常量和接线保持不变；`git diff --check` 通过。
- **版本与重建**：工程版本改为 `3.1_release`。按 README 的 release
  配置链从空 `build/release` 重建，构建日志无 warning/error；缓存配置里的
  版本字符串同步更新。随后重新生成 16MiB 完整固件并通过全部 9 项检查，
  再经 COM3 实机烧录验证启动至 `App started`，无 panic/WDT/assert。
- **最终产物**：`Harmonia_Player.bin` 3,961,408 B（0x3C7240），SHA256
  `01C424EAE57E4B14525C96C68A408A7AD5B73C8C6A9345D1142A47BE41ACB0A4`；
  `Harmonia_Player_release_full.bin` 16MiB，SHA256
  `72655677F9E1E6C68CE19AB2A295E980A40AE5BF35313A91840296EE0583032F`。
  两文件作为 GitHub Release `3.1_release` 的发布附件（应用附件名
  `Harmonia_Player_3.1_release.bin`，本地构建产物仍为
  `build/release/Harmonia_Player.bin`），说明见仓库根目录
  `RELEASE_NOTES_3.1_release.md`。

### 5.25 修复顶部歌名字体大小不一、歌词全区域手动滚动与全曲库位置记忆（2026-12-23）

- **顶部歌名混用字号**：播放页顶部 `s_lbl_title` 原来使用 16px 固定点阵字体，
  再叠加 384/256 的缩放显示约 24px；常用字直接取 16px 字形，生僻或异体字
  （如“芸、桦、琪、筱、奕”）会落到 NPF24 兜底字形，再被同一缩放放大到
  约 36px，造成大小跳变。改用 `harmonia_font_content()` 的原生 24px 全字库，
  移除标题的 transform 放大并同步调整标题标签宽度，不再经过“小字缩放＋
  大字兜底”的混排路径。临时截图中将“芸桦琪筱奕”单独显示，五个字
  的高度、笔画粗细与基线一致；恢复到真实第 3 首时“蔡诗芸”也与相邻字一致。
- **歌词手动滚动的起手范围与方向**：原手势把顶部约 55px 划为窄条，且
  从顶部开始向上推会被改成手动滚动。本轮把可手动滚动范围明确为
  `LYR_MANUAL_TOP_EXCLUDE = HH * 20 / 100`（460px 屏高时 92px）以下的
  整屏其余区域：顶部 20% 只负责向下滑关闭歌词；其余区域按下即归属歌词
  手动滚动，不再先进入抽屉手势再中途转换，也不会因从顶部起手上推而误开
  手动模式。方向修正为 `steps = -delta / 50`：手指上滑（delta 为负）让
  歌词向下滚动，查看后面的歌词；手指下滑（delta 为正）让歌词向上滚动，
  回看前面的歌词。边界仍保留最多 30 个逻辑像素的拖动余量，松手后按原有
  规则处理。
- **播放/暂停恢复策略保持并回归**：播放中手动滚动停手后约 1.5 秒回到
  当时正在播放的歌词行；暂停中手动滚动停在查看位置不自动回行，重新
  播放后再恢复自动跟随。用真实 LVGL 虚拟指针事件回归：暂停态从 (210,360)
  上滑到 (210,80) 后，当前行索引由 4→9、歌词容器 `y=-250`、manual=1；
  继续暂停等待 20 秒后仍保持该位置。再下滑至 (210,380) 后当前行索引
  9→4，方向确为反向；调用恢复播放约 2.7 秒后自动跟随当前实际行索引 5，
  manual 清 0。另从顶部 y=40 向下滑 225px 能正常关闭歌词回主界面，证明
  顶部 20% 的收起手势未被破坏。
- **曲库-全部曲目记住浏览位置**：增加 `s_lib_all_scroll_y` 作为仅属于
  “全部曲目（未筛选）”的滚动位置。`lib_refresh_rows(reset=true)` 在全库
  视图先恢复该位置（夹在 0..最大滚动范围）并同步 `s_lib_first`；
  非重置刷新和滚动时保存当前位置。`library_open()` 不再把 `s_lib_first`
  强制重置为 `UINT32_MAX`；从文件夹筛选返回全库时也恢复上次保存位置，
  而目录筛选视图不写入这个变量，避免污染全库记忆。实机把全库滚动到
  `sy=10865`（`s_lib_first=205`，首行显示序号 206“唐汉霄 - 烂泥”），关闭
  曲库再进入后读数仍为 10865/205，截图与关闭前最后浏览行一致；该记忆是
  本次开机期间的运行状态，不写入 NVS。
- **真机验证方式**：临时探针只存在于构建期，以 LVGL `indev` 注入真实按下/
  滑动/抬起事件，通过 snapshot 抓取帧；所有临时探针引用与
  `CONFIG_LV_USE_SNAPSHOT=y` 已在正式构建前移除/恢复。最终正式 release
  重新构建（无 warning/error），并烧录 COM3；最终启动日志到
  `App started`，无 Guru/panic/WDT/assert。说明文档
  `使用说明和注意事项.md` 的手势总览、歌词方向与范围、全曲库位置记忆、
  Q&A 已同步更新。
- **最终产物**：`build/release/Harmonia_Player.bin` 3,961,408 B
  （0x3C7240，app 分区余 0x38DC0 / 6%），SHA256
  `6C405FEA61357F9034193186D75B77019A17AF27E80879EDE23EDCCAD2E6E086`；
  16MiB 完整固件 `dist/Harmonia_Player_release_full.bin` SHA256
  `D6849B7A4EA0E736AD5E940F40848473C276EC12B8C70A71C32BB568C9EF6CF1`，
  打包器 9 项检查全部 `[OK]`，`.sha256` 已同步。

## 曲库纵向滚动热路径优化（2026-12-23）

针对“曲库上下滚动不够顺滑”，本轮不改变任何视觉和手势，只削减 `LV_EVENT_SCROLL` 热路径里的重复工作（第 4 项“滚动时暂停标题跑马灯”和第 3 阶段“预创建/预热”未实施）：

- **稳定行池**：原实现每个滚动事件都把 9 个固定行槽重新对应到 `first + slot`，跨一行会使所有槽的标题、序号、全局索引和长文本模式一起刷新。现在每个槽用 `s_lib_row_local[]` 记住自己绑定的视图内索引，只在索引离开视口时回收该槽，再绑定刚进入视口的新项；同一 `first` 范围内的滚动只更新滚动位置/缩略条，不重写 9 行文本。跨 1 行只绑定新进入的 1 项，快速跳转才按离屏数量逐槽绑定。`s_lib_row_idx[] / kind[]` 仍是全局索引，`lib_row_cb()` 点歌/点目录逻辑不变。
- **去掉滚动回调里的整棵布局遍历**：`lv_obj_update_layout(s_lib_list)` 只在 `reset_scroll`（开抽屉、切页签/筛选）或列表内容高度变化时执行；普通滚动不再每次重算整棵子树布局。
- **重复样式与属性写入去重**：每行缓存上次的选中态，仅状态变化时写背景/文字颜色；标题长文本模式只在变化时设置。字母轨缓存上次高亮项，仅在首字母切换时重设 18 个字母的 zoom/颜色；滚动条缩略条只在高度/位置变化时设置。行位置/尺寸、spacer 高度也只在变化时写入。
- **实测（临时 LVGL 快照探针，验收后已全部移除，sdkconfig 已恢复 `CONFIG_LV_USE_SNAPSHOT` 关闭，正式 release 重新构建并烧录）**：从全库顶部开始，`sy=20`（未跨行）单个滚动事件为 `refresh=1 / bind=0`；`sy=60`、`sy=120` 各只绑定 1 行；`sy=10865`（first=205）一次绑 9 行；从 `sy=10865` 回退到 `sy=10700`（first=201，与旧窗口 5 行重叠）只重新绑定 4 行，且行槽顺序已是 `205,206,207,208,209,201,202,203,204`。点击该重排后 slot 5（local 201）能正确播放第 202 首（global 201）并关闭曲库；重新进入时 `sy=10700`、first=201、行绑定恢复为 `201..209` 且首屏渲染正确。目录筛选测试：切到“文件夹”只绑定 2 个目录行；点击第 2 个目录后 `tab=1, folder_active=1, start=342, count=8, max=10`，行槽为 `0..7`，再点“全部曲目”恢复全库 `max=18136`。
- **真实触摸回归**：通过 LVGL 指针 indev 从 (180,340) 上滑到 (180,100)，日志显示 `sy=255, first=4, refresh=13, bind=4`，槽位重排后仍正常渲染；调用返回关闭曲库后重新进入，`sy=255, first=4, saved=255`，等待 500ms 后位置不变。正式 release 启动到 `App started`，无 Guru/panic/WDT/assert。
- **本轮产物**：`build/release/Harmonia_Player.bin` 3,962,048 B（0x3C74C0，app 分区余 0x38B40 / 6%），SHA256 `223CD817B466601D46CFF48FFABFBBC6C2DB82C7B17E4AF55AA1CA17507DF141`；16 MiB 完整固件 `dist/Harmonia_Player_release_full.bin` 的 SHA256 为 `7DFE1B5071A1143549E91107FF392D2896EDE0177A9174667E469E538E7D685E`（打包器 9 项校验全部 OK）。

## 待机表盘“黑胶唱机”风格（2026-12-23 初版，已被下节二次改版替代）

按用户提供的参考图新增第三套待机表盘，放在“设置 → 主题·时钟 → 待机时钟风格”列表第一位；旧三套 EVA 绘制路径不重排，只为新风格单独创建覆盖层和动态标签。

> 本节保留初版交付记录。随后用户提出二轮改版（固定不轮换、黑盘放大、秒/分/时动态指示、精简文字、日期放大），当前行为与产物以下一节为准。

- **列表顺序与持久化**：新增 `watchface_style_t`（0=黑胶唱机、1=标准作战、2=初号机觉醒）；`watchface_get_style()` / `watchface_set_style()` 作为统一接口，设置列表和锁屏点击共用。设置页列表 `k_clock_names[]` 顺序为 `黑胶唱机 / 标准作战 / 初号机觉醒`，选中写 `clkstyle2`。为不改变老用户升级后的表盘，`config_store_init()` 优先读 `clkstyle2`，没有时把旧 `clkstyle` 的 0→1、1→2，并写回新键；全新设备没有旧键时默认 0（黑胶唱机）。旧 `watchface_get_awake_style()`、`watchface_set_awake_style()` 与旧 config API 保留，两态语义映射到 1/2。
- **锁屏点击**：`wf_screen_click_cb()` 按 0→1→2→0 循环并写回配置，低电量紧急态仍不参与切换；`wf_update_mode()` 在非紧急时按用户选择进入黑胶/标准/觉醒，电量恢复后回到用户选择。`wf_do_lock()` 与每秒状态刷新同步刷新新表盘，锁屏后无操作计时/双键解锁/上键长按关机路径不变。
- **画面实现**：`main/ui/watchface_standby_bg.c/.h` 是由参考图去除动态字改绘的 460×460 无字 JPEG 底图（暖纸底、黑色唱盘、环形刻度、9 点方向橙色点、底部 `SWIPE DOWN / TAP TO EXIT` 提示）；`main/core/fonts/standby_fonts/` 是 Montserrat 位图字体（Bold 48px 时间、Medium 12px 小字，C 数组，已加入 `MAIN_SRCS_SHARED`）。新层 `s_stb_root` 含时间、日期、VOL、GAIN、BAT、KHZ 七个动态标签：时间随原 50ms tick 更新，其余随原每秒状态刷新更新；RTC 无效时显示占位符。低电紧急态仍隐藏新层并显示既有紧急表盘。
- **验证**：仅 release，临时无头 LVGL 探针注入触摸并读 `lv_snapshot`（交付前已移除，`CONFIG_LV_USE_SNAPSHOT` 已恢复关闭）。实测设置根进入主题页 → 点“待机时钟风格”弹窗，截图顺序为 `黑胶唱机`（第一项）/`标准作战`（橙色当前）/`初号机觉醒`；当时原选择为1，点第一项后 `watchface_get_style()=0`、主题页显示“黑胶唱机”。调用原锁屏入口后 `locked=1 style=0`，截图显示纸色黑盘、中央 `20:39` / `2026 - 12 - 23`、左下 `VOL 52` / `GAIN 0.5V`、右下 `BAT 100%` / `44.1KHZ`。连续轻点表盘三次日志依次 style=1/awake=0 → style=2/awake=1 → style=0/awake=0，循环符合列表顺序；随后恢复原设备选择 style=1。正式固件重新构建并烧录后启动到 `App started`，无 Guru/panic/WDT/assert。`使用说明和注意事项.md` 的待机时钟章节、快捷入口、锁屏说明与 Q&A 已同步更新，并补充风格选择列表及黑胶唱机表盘截图。
- **产物**：`build/release/Harmonia_Player.bin` 3,997,440 B（0x3CFF00，app 分区余 0x30100 / 5%），SHA256 `E723A01B6BAC7D3AE806F0D799E19BF812B7E0D8CE0A88625752F4815D4F979A`；16 MiB 完整固件 `dist/Harmonia_Player_release_full.bin`，SHA256 `2AB6D96EBB091C35E8ABFBB9122317E7F1837437E1D969EDC0A0C7114C993DA2`，打包器 9 项检查全部 `[OK]`。

## 待机表盘“黑胶唱机”二次改版（2026-12-23 晚）

用户 m16694 对初版截图提出五项修改，均已实施并在真机快照探针下验收：

- **不参与轮换**：`wf_screen_click_cb()` 在 `WATCHFACE_STYLE_STANDBY` 时直接返回，不改样式也不写配置；另两套仍点击互切（1↔2）。设置页列表顺序与 `clkstyle2` 持久化不变，显式选择仍可进入/离开黑胶唱机；低电量紧急表盘优先级不变。
- **放大黑盘与时间**：`tools/make_standby_watchface_bg.py` 重新生成 460×460 无字底图，圆心(230,230)，黑盘半径 99→124（对齐初版第一细环位置）；时间字体重新生成 `font_standby_time.c` 为 Montserrat Bold 60px（初版 48px，1.25 倍等比例），居中 y=195；日期字体 `font_standby_small.c` Medium 12px（初版 10px，+20%），居中 y=248。两字体保留工程需要的 `#include "lvgl.h"`。
- **同心仪表**：纸面/微颗粒暖纸底保持原风格；盘外保留两圈细环，内环半径 151px=秒，小橙点直径 8px；外环半径 177px=分，橙点直径 11px，位置按“分+秒/60”平滑前进。最外为 12 枚动态小时大刻度（半径 190–214px、线宽 4px），由 `watchface.c` 叠在底图的 48 枚浅灰分钟细纹上；仅当前小时（24 小时制取 `%12`，12 点为 0 位）的大刻度为橙色 `#EB4C1E`，其余为墨黑 `#171614`。RTC 尚未读到时隐藏两个橙点、全部大刻度黑色，不显示假位置。刷新入口为秒级 `wf_refresh_time_labels()` → `wf_stb_refresh_dial()`。
- **文字精简**：删除中央黑盘上方固定 `STANDBY · 01`、底部左侧 `VOL/GAIN`、中间提示及右侧 `BAT/采样率`，不再创建/刷新四个底部标签和旧 `wf_refresh_standby_status()`；中央只保留时间与日期。底图重新生成，不再烘焙旧圈、橙点和大刻度。
- **验证（临时 LVGL 快照+虚拟触摸探针，验收后源码钩子已移除，`CONFIG_LV_USE_SNAPSHOT` 已恢复关闭）**：锁定黑胶机后两张相隔约23秒的截图 `22:11`、`2026 - 12 - 23`；秒点 `(318,352)→(82,198)` 对应约24秒→47秒沿内环顺时针走，大分点 `(395,165)→(397,171)` 随秒平滑转动，外圈分点直径实测 11px（97 个橙色像素）、内圈秒点 8px（45 个橙色像素）；22 点对应左上 10 点方向大刻度橙色且其余 11 枚为黑。截图确认无顶部/底部文案、时间和日期分别放大到 60px/12px。点击黑胶机后 `style=0 locked=1` 不变；切到标准后点击变 `style=2`，再点击回 `style=1`，均锁定并保持；最后恢复原选择 0 并解锁，探针日志 `@@BF_DONE`。正式 release 移除探针重编、烧录 COM3，串口启动到 `App started`，无 Guru/panic/WDT/assert。
- **产物**：`build/release/Harmonia_Player.bin` 4,009,936 B（app 分区余约 4%），SHA256 `4C438685580C24EC6BE7B42C7AC46A0D564AF7225D4C1AA64CF5A2B31F87A67F`；16 MiB 完整固件 `dist/Harmonia_Player_release_full.bin`，SHA256 `ba9c477f058a5819c07930d96098d3dfffcbe3436cd1c3db9fed9f65fe546d34`，打包器 9 项检查全部 `[OK]`。`使用说明和注意事项.md` 的待机时钟、锁屏、常见问题和表盘截图已同步更新。

## 飞地录音机（2026-12-23 夜）

用户 m17141 要求在安全飞地的 USB 存储下方增加「录音机」：风格一致、点击进入独立界面；录音保存在 SD 根目录 `record/`（不存在时先创建）；保存成功或失败在底部弹 Toast（与交互域切换设置项的 Toast 一致）。界面按参考效果图和 `G:\录音机.txt` 的暖纸色黑框、橙色强调语言实现。

### 结构与取舍

- **入口与隔离**：`ui/inner_world_ui.c` 的单元格枚举新增 `IW_CELL_RECORDER`（位于 USB 存储下、返回交互域之前），物理行仍为 84px；下方原有三行说明移到 y=378，入口行文案为「录音机 / 录制语音备忘，支持暂停、回放与管理列表」。进入只在该飞地页面内生效，不写 RTC、不重启、不切换世界；`iw_cell_click_cb()` 调到 `harmonia_recorder_ui_open()`。原三行说明仍保留。
- **存储后端**：`core/hardware/audio/harmonia_recorder.c/.h` 独立管理录音/回放状态与后台任务，不依赖交互域播放器。`record/` 不存在时用 `mkdir` 创建；扫描只接受此固件生成的 `REC_YYYYMMDD_HHMMSS[_n].wav` 且 WAV 头为 16 kHz / 单声道 / 4-bit IMA-ADPCM，最多 64 条，按文件名倒序。文件名取 RTC 本地时间，重名自动加序号。用户已有录音不会被扫描/删除干扰。
- **采音硬件**：板载 MIC1 是 MSM261D4030HCPM PDM 麦克风，接 GPIO2 DATA / GPIO6 CLK，原理图页确认；与屏/CS43131 的 I2S1 独立。后端用 I2S0 PDM RX：8 个 DMA 描述符、每笔 240 frames，读取右槽（PDM 数据落在 16-bit 槽高 8 位）；软件 14 位样本转 16-bit 后右移 1 做基础增益。此前的诊断增益全为 1，不改变正常录音路径；安静室内样本较小是正常灵敏度表现，不伪造电平。
- **录音文件与任务**：固定 IMA-ADPCM 单声道 16 kHz，256 B 块/505 样本、每块 4 B 头，WAV 头 60 B；约 480 KB/min。`rec_record_task` 由 `task_create_psram_stack()` 建在 PSRAM 栈（16 KB，优先级 5），使用非递归互斥量保护状态；每次凑块写卡。暂停时实际 `i2s_channel_disable()` 并丢弃残余 PCM，续录前清空 DMA 再启用，避免把暂停期间的话筒数据写入。停止落盘回填 RIFF/data 长度并检查样本数，起始即停止不留下空壳文件；保存事件由 UI 在 LVGL tick 中轮询，成功/失败均 Toast。录音期间通过现有 `power_service_hold_awake()` 防自动息屏；按住返回会先停止、等待任务落盘后再关闭 UI。
- **回放**：不占用交互域播放器状态。先 `audio_init()`/设置 DAC 音量，再用 `audio_pcm_start(AUDIO_FS_48000)` 打开 CS43131 输出；后台把 ADPCM 解码为 16-bit 单声道，线性插值 3 倍到 48 kHz，再按 `audio_pcm_write()` 的立体声 float 接口送左右声道。读取块与快速拖动由同步边界控制；文件播完在任务里自动收尾（`audio_pcm_stop`、模式回空闲、刷新最新状态），暂停/继续、进度拖动、停止回放均通过同一后端状态机。回到其他模式或退出页面会停止回放并释放资源。
- **UI**：`ui/harmonia_recorder_ui.c/.h` 在 `lv_layer_top` 自建全屏暖纸页，不修改 `harmonia_settings.c` 的页面状态机。三层块：顶部「录音机 / ENCLAVE RECORDER」+ 返回；主体格式/容量状态条 + 超时与波形/进度；底部左「回放最新/暂停/继续」、中橙色「开始录音/停止保存/停止回放」、右「录音列表」。所有分隔与卡片用暖纸色 `harmonia_color()`、墨色 `harmonia_font_content()` 与 1px 直角边框；大字时长用 Montserrat 风格等宽数字，和参考图一致。列表是覆盖在主界面上的内嵌弹层（最多5行、上/下翻页、每行文件名/时长/大小/删除/点播），录音或回放中删除只提示不动作。按钮、状态条、波形柱、进度条、Toast 均由 LVGL 自绘，无新增位图资源。
- **字体与缺字符号**：Harmonia 的 Montserrat 数字/拉丁字体不含 `·`、`▶` 等符号，正常状态条用 ASCII ` / ` 作分隔；播放标记用内建 `LV_SYMBOL_PLAY`，避免在有限字体上出现豆腐块。录音图标用主题橙色，与 USB 存储一致；标题与正文沿用全字库，避免中文粗细不一致。

### 验证与交付

- 临时探针只用于 release 调试：`CONFIG_LV_USE_SNAPSHOT=y` + 内嵌 `build/recorder_probe.inc`（无头 LVGL 定序点击 + 帧缓冲 RLE 回传）。交付前全部移除/关闭，`main/idfc_quickconfig.h` 恢复全 0（直接 `idf.py` 构建需要该被 gitignore 的默认头，不能删除）。
- 真机覆盖：飞地入口在 USB 存储下且三行说明不重叠；首次录音自动建 `record/`，约 17～20 秒录音文件头/大小正常且含非零采集样本；暂停不增加文件大小、续录继续增长；停止回显 `录音已保存`；录中返回自动保存后回飞地并刷新列表；重启后列表与回放仍可用；回放位置前进、暂停保持、继续、拖到 3 秒后位置回跳并继续到自然结束，自动停止后 UI/后端同步回空闲；列表点播、删除成功 Toast、录音中禁止删除 Toast 均验证。另验证了 `record` 不存在时自动创建，以及已有非本固件文件名不会被误删。
- **最终产物**：`build/release/Harmonia_Player.bin` 4,039,440 B（0x3DA310，app 分区余 154,864 B / 4%），SHA256 `2F85819A6F59BBFDAAE253E1E5E1A8DE19BF85DDE82F18551D39E4D5175070FC`；16 MiB 完整固件 `dist/Harmonia_Player_release_full.bin`，SHA256 `2eb461444cc3fd62ba0688f8d014a9c327d9b87aeb0144a8ccb6cddc3b07ddfb`，打包器 9 项检查全部 `[OK]`。最终 release 无临时快照/探针，烧录 COM3 启动到 `App started`，无 Guru/panic/WDT/assert；交付前已清理 SD 卡 `record/` 中本轮的全部测试录音。

## 录音机入口图标更新与 3.1.1（2026-12-24）

- 用户最终选定的参考图是透明底黑色圆角录音机线稿（512×512 RGBA；有效 alpha 外接框 416×374，两个并排圆环在底部连成一体），不再采用上一版重绘的麦克风。原图保存在 `tools/recorder_icon_reference.png`；`tools/make_recorder_icon.py` 取参考 alpha、裁去透明留白并缩放到 38×34，染成强调橙 `#F74D19`，生成 `ui/recorder_icon.c/.h`（LVGL ARGB8888 直通 alpha，直通 4 字节像素序 B,G,R,A）。
- `inner_world_ui.c` 的录音机行仍由 `iw_home_row_add()` 创建，但图标改用 `lv_image`（`recorder_icon`，38×34），位置 `(16,23)`，与三行工作模式文字整体居中；其它两行继续用 Montserrat 字体符号。图标是编译进固件的静态位图，不依赖系统符号字体，也不增加运行时文件读取。
- 以临时 LVGL 快照（`recorder_icon_probe.inc`、`CONFIG_LV_USE_SNAPSHOT=y`、`QCONF_BOOT_TO_INNER=1` 直接进安全飞地）在 COM3 实机验证入口显示：`build/recorder_icon2_shots/recorder_icon.png` 可见暖纸安全飞地三行入口及新橙色图标，无文字遮挡、无缺字。旧版麦克风截图已被覆盖；验收后移除探针钩子，关闭快照并恢复 quickconfig 全 0。
- **3.1.1 发版**：`main/Kconfig.projbuild` 的 `FIRMWARE_VERSION_STRING`、根 `CMakeLists.txt` 的 `PROJECT_VER`、根 `sdkconfig` 的版本与 README/使用说明均更新为 `3.1.1`；旧版 `RELEASE_NOTES_3.1_release.md` 保留为历史发布记录，新建 `RELEASE_NOTES_3.1.1.md`。`docs/manual/images/enclave_home.png` 已替换为新版入口图；使用说明对应录音机条目已注明橙色圆角线稿图标。
- **最终验证与产物**：release 重新配置并构建，应用体积 0x3DB7E0（4,044,768 B，app 分区余 4%，只有 app 接近满容量的常规提示）；`Harmonia_Player.bin` SHA256 `50BC4CA85D43EA48995809F51D366A5E41E58504FCBC976A6698C53632E4CA6F`。应用经 COM3 实机烧录，串口启动日志显示 `App version: 3.1.1` 并到达 `App started`，无 panic/WDT/assert。`tools/make_full_firmware.py` 全量打包通过 9 项 `[OK]` 校验；`dist/Harmonia_Player_release_full.bin` 16,777,216 B，SHA256 `FA5ACC83B1886223944B532EE2207F75CF31C3923BFB92BE04E2C0DF8D404339`。

## 品牌统一与唯一正式版 v3.1.2（2026-12-26）

- **品牌清理**：提交 `4232ca6` 将应用代码中遗留的旧品牌字样统一为 Harmonia 品牌，保留升级兼容迁移；构建、刷机并验证后推送 `origin/main`。其余文档中的历史引用已一并清除。
- **版本号**：`CMakeLists.txt` 的 `PROJECT_VER`、`main/Kconfig.projbuild` 的 `FIRMWARE_VERSION_STRING` 以及根 `sdkconfig` 同步改为 `Harmonia Player v3.1.2`。实际“关于”页由 `harmonia_settings.c` 的 `hs_build_about()` 读取 `esp_app_get_description()->version`，因此显示同一版本字符串。
- **发布说明合并**：新增 `RELEASE_NOTES_3.1.2.md`，把原 `3.1_release` 与 `3.1.1` 两版说明合并为一份完整、累计的 v3.1.2 发布说明，并删除两个旧说明文件；README 与使用说明同步改为 v3.1.2。
- **构建与实机验证**：ESP-IDF 6.1 的 release 应用体积 0x3DB7E0（4,044,768 B，app 分区余 4%），仅有一条 app 分区接近满容量的常规链接警告，无编译错误。COM3 烧录成功并硬复位，串口启动显示 `Project name: Harmonia_Player`、`App version: Harmonia Player v3.1.2` 与 `App started`，未出现 panic、WDT 或 assert。`tools/make_full_firmware.py` 打包的 16 MiB 全量镜像通过 9 项 `[OK]` 校验。
- **本轮产物与 SHA256**：`build/release/Harmonia_Player.bin` 与 `dist/Harmonia_Player_3.1.2.bin` 均为 4,044,768 B，SHA256 `04F03A8CDD151C31F260B102D5A933BD05543FED9AAB66941EABE2B978525AA1`；`dist/Harmonia_Player_release_full.bin` 为 16,777,216 B，SHA256 `3831219063052481E850A74E8BE9ED43CEF19C103CB61BE672100FB7823C2B73`，同目录 `.sha256` 记录该值。
- **GitHub 唯一发布**：清理旧 Release 与旧标签，只保留 `3.1.2` 标签及 `Harmonia Player v3.1.2` 发布；附件为 `Harmonia_Player_3.1.2.bin`、`Harmonia_Player_release_full.bin`、`Harmonia_Player_release_full.bin.sha256`。

## USB 声卡显示名与连接状态修复（2026-12-26）

- **Windows 显示名**：USB 产品名、UAC 控制接口名和扬声器接口名统一为 `Harmonia Player External`（空格分隔，不再是下划线形式）；厂商名改为 `Harmonia Player`。Windows 会按旧的 VID/PID/序列号缓存设备及音频端点名称，因此同时将 UAC 的 `idProduct` 从 `0x8003` 改为 `0x8004`、序列号从 `FPNANOPRO0002` 改为 `HARMONIA_EXT_0001`，强制建立新设备实例。
- **电脑连接状态**：USB 声卡页只保留两种连接状态：未枚举挂载显示「未连接」，已枚举挂载显示「已连接」。主机是否正在打开 UAC 音频流不再把状态文字替换为「48000 24bit」（采样率格式仍在下方独立信息行中展示）。
- **验证**：临时 `QCONF_BOOT_TO_INNER` 自动进入 UAC 探针刷机后，Windows PnP 实测设备实例为 `USB\VID_303A&PID_8004\HARMONIA_EXT_0001`；`Win32_PnPEntity` 的 MEDIA 设备名为 `Harmonia Player External`，复合设备的 `DEVPKEY_Device_BusReportedDeviceDesc` 也为 `Harmonia Player External`。探针自动重启恢复串口后已全部移除，重新构建并刷回正常固件。

## 安全飞地 WiFi 传歌与 v3.1.3（2026-12-28）

用户要求按 `G:\wifi.txt` 在安全飞地增加「Wi‑Fi 传歌」功能：与 USB 存储一致的入口与页面风格，允许手机扫码连接并打开网页上传歌曲到 SD 卡。实现不依赖电脑或互联网，服务只在飞地页面存活。

### 结构

- **入口与图标**：`main/ui/inner_world_ui.c` 在录音机下方增加第四行 `WiFi 传歌`（说明「手机扫码连接，通过网页向存储卡传输歌曲」），使用 38×34 橙色 ARGB8888 Wi-Fi 线稿 `main/ui/wifi_icon.c/.h`。图以参考图 `tools/wifi_icon_reference.png` 亮度生成 alpha，`tools/make_wifi_icon.py` 可复现。四行各自保留 70px 行高，底部提示移到 y≈394，确保最后一行与三行说明不重叠。点击由共享 `inner_world_return_button_create` 的顶部按钮之外的新入口回调进入 `harmonia_wifi_transfer_ui_open()`。
- **Wi-Fi 服务组件**：`components/harmonia_wifi_transfer/` 纳入根工程 `COMPONENTS` 白名单。后端 `harmonia_wifi_transfer_start(mount_point, ssid, password)` / `stop()` 管理 SoftAP（SSID `Harmonia-HiFi`，默认密码 `12345678`，网关 `192.168.4.1`）、DHCP 与 `esp_http_server`；`harmonia_wifi_transfer_get_upload_events()` 以成功/失败单调计数供 UI 轮询，`client_count()` 提供连接数，另有上传实时 `received/total`。不使用/擦除 NVS，关闭页面时先停止 HTTP 再关闭射频。
- **HTTP/Web**：`harmonia_wifi_transfer_web.h` 内嵌网页（不依赖外部网站）；实际路由为 `/`、`/list`、`/upload`、`/delete` 和 `/favicon.ico`。上传用单 HTTP 任务、8KB 小缓冲边收边写，不缓存整首歌；目标文件名限 SD 根目录普通文件，扩展名白名单 FLAC/MP3/WAV/AAC/OGG/M4A/LRC，拒绝路径、隐藏文件、FAT 保留字符、空文件，单文件最大 1GiB。先写 `.harmonia_upload.part`，完整校验后才 `rename` 到正式名字；同名返回409、非法名400，删除支持并给状态；失败、断开、服务关闭都会清理半成品，不覆盖已有歌曲。
- **二维码页**：`main/ui/wifi_transfer_ui.c/.h` 自绘暖纸/墨黑/信号橙页面，标题「WiFi 传歌 / WI-FI TRANSFER」以及右侧「回到交互域」沿用现有 header。QR 由启用的 LVGL QRCode 组件（sdkconfig.defaults 增加 `CONFIG_LV_USE_QRCODE=y`）实时绘制：默认选中橙色 `1. 连热点码`，字符串为 `WIFI:T:WPA;S:Harmonia-HiFi;P:12345678;;`；切到右侧 `2. 传歌网址码` 后为 `http://192.168.4.1`。下方显示对应步骤、热点名/密码或浏览器地址，以及热点就绪/手机连接状态。页面轮询上传进度，显示橙色百分比和进度条；完成/失败以底部 Toast 通知，不阻挡界面。页面右上返回按钮与 USB 存储的共享确认弹窗一致。Wi-Fi 启动/停止在后台任务中串行进行，避免阻塞 LVGL。
- **分区调整**：Wi-Fi 库让 app 超过旧 factory 容量，故 `partitions.csv` 将 factory 从 `0x3E0000` 扩到 `0x5F0000`（起点仍 `0x10000`）；NVS `0x9000` 与字体 `0x600000` 不动，coredump 移至 `0xC00000`，cdrom `0xD00000`。因此跨 v3.1.2→v3.1.3 必须带新分区表：完整镜像整片0x0，或先 partition-table@0x8000 + app@0x10000；旧表下只刷 app 不可用。README、使用说明、RELEASE_NOTES_3.1.3.md 均已说明此事。版本字符串为 `Harmonia Player v3.1.3`。

### 验证与产物

- 用临时 LVGL 快照/自动触摸探针在 COM3 实机验证（探针与二维码调试辅助均已移除，最终 `CONFIG_LV_USE_SNAPSHOT` 关闭、quickconfig 全0）。入口页显示四行且无重叠；点击后依次看到「正在启动无线热点…」→「热点已开启，等待手机连接」与热点二维码；切换步骤2二维码内容改变；进度2%（4/192 KB）、上传成功 Toast、返回确认弹窗、取消留下、确认返回网格均正常。
- 设备 HTTP 实测：`GET /`200、`GET /list`200；本地上传测试文件成功并出现在列表；同名409、坏扩展名/非法名400；删除200/再次删除404；196,608 B 慢速上传期间进度可见并最终保存/列表可见，清理成功。所有测试文件清理，SD 根目录未留下临时文件。实际浏览器界面以用户手机连接为准；本轮真机验证了二维码内容与设备端上传状态/接口，不是对某个手机型号的兼容性认证。
- **正式 release 产物**（关掉全部探针后重建，仅保留常规尺寸提示，无编译错误）：app `build/release/Harmonia_Player.bin` 与 `dist/Harmonia_Player_3.1.3.bin` 均 4,767,088 B (0x48BD70)，SHA256 `E7D604EC6CAB55EDF9C285CBACEE5D1566CDBFEFBA2EFB056C05A83BCC56B2FE`。`dist/Harmonia_Player_release_full.bin` 16,777,216 B，SHA256 `A9BA899DA439C47D166C796217032E83054F844088CA858EC8D86AF149B91123`，全量打包器九项 `[OK]`。`dist/Harmonia_Player_3.1.3_partition-table.bin` 3,072 B，SHA256 `303718507BB83E401FD3D96A1A50C60013C20A43019EE7034B47306C097FCF60`。开发中 COM3 在刷写最终无探针 release 时出现 Windows error31（设备未响应；端口存在但打开失败），最终无探针构建/打包已完成；不要把带探针验证构建当作最终发布固件。

## 蓝牙搜索后播放断续修复（2026-12-29）

- **现象与定位**：用户反馈蓝牙播放出现周期性断续。临时诊断钩子记录到 QCY-T1_R 稳定播放 214 秒时编码器 `drop/err/under` 全为 0；J2 在搜索界面点选并连接后的首段播放却在连接约 6 秒后连续出现 200 次 `audio tx queue overflow`，`pkt sent=416 drop=4/130/236 under=91` 并 supervision timeout。并行日志显示 `discovery finished` 晚于连接近 11 秒，根因是**点选搜索结果后经典蓝牙 inquiry 没有停止，仍在后台占空口收发时隙**，导致 A2DP 发送队列积压。正常重连（无 inquiry）同样稳定。
- **修复**：`bt_service.c` 新增 `bt_cancel_discovery_for_audio()`：若 `s_scanning` 为真，调用 `esp_bt_gap_cancel_discovery()` 并最多等待 1 秒让协议栈回调确认 STOPPED。该函数在 `CMD_PAIR` 前、`bt_link_up()`（自动回连/链路建立兜底）以及 `CMD_STREAM_START` 前调用；不再让 inquiry 与音频发送并行。
- **复测**：自动探针从搜索列表点选 QCY-T1_R，日志同一毫秒出现 `discovery finished (1 device(s))` 与 `discovery stopped before pair`，随后 `connect request ... ESP_OK`；连接后首包到 `pkt sent=1663` 的连续统计均为 `drop=0 err=0 under=0`，整个复测 0 次 `tx queue overflow`。末尾的 `ESP_ERR_INVALID_SIZE/STATE` 只发生在曲目自然结束触发 suspend、切歌后约 1 秒的启动过渡，不伴随队列溢出、丢包或 underrun。临时诊断钩子与 quickconfig 自动进入设置均只用于验证，交付前已恢复。
- **清理后的构建与刷机**：恢复 `main/main.c`、quickconfig 与 `CONFIG_LV_USE_SNAPSHOT` 后重新构建，`build/release/Harmonia_Player.bin` 为 4,767,552 B (0x48BF40)，SHA256 `0ECE1A9AFA627E208F39968D46D905181C37C0D3A300720C08B635A76D4B1866`。COM3 烧录校验通过，启动日志显示 `App version: Harmonia Player v3.1.3`、`App started`，无 panic/WDT/assert；本轮未改动既有 GitHub Release 资产，bugfix 作为后续源码提交。

## v3.1.4 正式发布（2026-12-29）

- **版本同步**：`CMakeLists.txt` 的 `PROJECT_VER`、`main/Kconfig.projbuild` 的 `FIRMWARE_VERSION_STRING` 默认值、根 `sdkconfig` 与 `build/release/sdkconfig` 均改为 `Harmonia Player v3.1.4`；新增累计说明 `RELEASE_NOTES_3.1.4.md`，README、使用说明同步到 v3.1.4。分区布局沿用 v3.1.3（factory `0x5F0000`、NVS `0x9000`、字体 `0x600000`、coredump `0xC00000`、cdrom `0xD00000`），因此已刷 v3.1.3 分区表的设备只需更新应用到 `0x10000`。
- **重新构建 release**：关闭所有诊断探针后执行 ESP-IDF 6.1 全量编译，仅保留 app 分区余量提示（约 23%）；应用产物 `build/release/Harmonia_Player.bin` 与 `dist/Harmonia_Player_3.1.4.bin` 均为 4,767,552 B (0x48BF40)，SHA256 `759378F0BEC03A395293AB72135A5C02EC97A63612BD8F8F34EDF12F8E975247`，二进制包含 `Harmonia Player v3.1.4`，旧 v3.1.3 字符串不再出现。完整镜像 `dist/Harmonia_Player_release_full.bin` 为 16,777,216 B，SHA256 `FBA4FBDA6DCA30321559E2157C3494A359DE8D1237C5A5C952D0B1186B52CA2B`，`tools/make_full_firmware.py` 九项全部 `[OK]`；分区表重新发布为 `dist/Harmonia_Player_3.1.4_partition-table.bin`，SHA256 仍为 `303718507BB83E401FD3D96A1A50C60013C20A43019EE7034B47306C097FCF60`。
- **刷机与启动**：通过 `idf.py -B build/release -p COM3 flash` 写入并校验；硬件复位后 `build/release_314_boot.log` 显示 `Project name: Harmonia_Player`、`App version: Harmonia Player v3.1.4`、`App started`，无 panic、assert 或 WDT。以后每次修改后均重新构建固件，并同步 GitHub 源码、标签及 Release。

## v3.1.5 蓝牙开关生命周期与卡顿修复（2026-12-29）

- **现象**：用户反馈蓝牙连接已配对设备播放正常，但搜索并配对新设备后播放卡顿，蓝牙开关也失效；重启后重连旧设备又正常。这是一组相互独立但会在同一次搜索/配对中叠加的问题。
- **根因一：A2DP 异步反初始化尚未完成即关闭 Bluedroid**。`build/btmem16b_live.log` 等连接中关蓝牙的日志显示，`esp_a2d_source_deinit()` 只是向 BTC 任务投递请求，旧代码固定延时 300 ms 后关闭 host；BTC 要等 AV 状态机回 IDLE 才清 `g_a2dp_source_ongoing_deinit` 并报告 deinit 成功。残留状态使重开依次报 `a2d register callback failed: ESP_ERR_INVALID_STATE`、`a2d source init failed`、SBC/AAC SEP 注册失败，而蓝牙开关仍显示已开。IDF `esp_a2dp_api.c` 与 `btc_av.c` 的异步状态确认了时序。
- **修复一**：`bt_stack_hooks_t.register_callbacks` 改返回 `esp_err_t`，`bt_source_register_callbacks()` 检查 AVRCP/A2DP 回调注册结果；`bt_stack_start()` 在启动失败时逐级反初始化 AVRCP、Bluedroid 和控制器并返回错误，`bt_service.c` 的 `CMD_START` 失败时把开关状态与持久化值回滚为关。`bt_stack_stop()` 在 AVRCP CT 和 A2DP Source deinit 后，轮询 `esp_a2d_get_profile_status()` 的 `a2d_src_inited`，最多等 3 秒，确认 A2DP 真正释放后才关闭 Bluedroid。
- **根因二：搜索/配对后内部 DMA 余量耗尽**。v3.1.4 的 LVGL `/10` 双缓冲约占 83 KB 内部 DMA；蓝牙开启并做经典扫描/配对后日志出现 `sdmmc_cmd: allocate_dma_buf: not enough mem, err=0x101`，紧接着读卡失败并造成播放卡顿。已连接的稳态测试未能暴露这一内存碎片化路径。
- **修复二**：`main/core/ui/lvgl_port.c` 将 `EXAMPLE_LVGL_BUF_HEIGHT` 固定为屏高 `/16`（约 25 KB/块，双缓冲实测约 51 KB），回退档 `{20,24}`。真机遥测关蓝牙 DMA 约 92 KB，开蓝牙后约 39 KB；牺牲部分界面刷新率，优先保证蓝牙与音频播放。
- **真机复测**：`build/bt_fixcycle_live3.log`：重启后自动回连 MEIZU EP51（slot1），SBC 44.1 kHz、16 bit、8 subbands、53 blocks；5 秒发送统计 `pkt sent=202 drop=0 err=0 under=0 ring=99%`，期间状态 `streaming=1`、蓝牙 DMA 32915 B；播放中关闭蓝牙成功，重开后回调与 SBC/AAC SEP 均注册成功；连续 3 轮关/开全部通过并正常关闭。关闭瞬间的少量 `audio send failed: ESP_ERR_INVALID_STATE` 随停止流程结束，无队列溢出或欠载。
- **正式构建**：临时 `bt_mem_diag` 探针从 `main.c` 撤回后，清掉旧 Kconfig 缓存重新构建。`build/release/Harmonia_Player.bin` 与 `dist/Harmonia_Player_3.1.5.bin` 均为 4,764,528 B（0x48B370），SHA256 `CE2DE0C37806C1A3660DCC76EF812DB3FBD925A6301F27B499D8FEF2D7909CCD`；二进制含 `Harmonia Player v3.1.5`，旧版本串与 `BTMEM` 诊断均为 0 次。完整镜像 16,777,216 B，SHA256 `A29BD048E3AF6258085D84D7F84714C9A0242D12DCDA903955E2FBB0DFE9C31D`，九项打包校验通过。
- **刷机与启动**：COM3 写入校验成功，`build/release_315_boot.log` 显示 `Project name: Harmonia_Player`、`App version: Harmonia Player v3.1.5`、`App started`，无 panic/assert/WDT。分区布局沿用 v3.1.4，已有 v3.1.3/v3.1.4 设备可直接更新应用。
