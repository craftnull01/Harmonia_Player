# ============================================================================
# 源码集合：单固件双域（交互域 / 飞地）
# ----------------------------------------------------------------------------
# 2026-11-24 起本工程**只产出一份固件**：播放器（交互域）与 USB传歌/USB声卡
# （飞地）编进同一个 app，运行时由 CONFIG 无关的 RTC 字节决定进哪个分支
# （见 ideas_and_exps/MERGED_FIRMWARE.md）。所以下面三个分组**全部参与编译**：
#   · MAIN_SRCS_SHARED ：两个分支都要的（启动入口、屏幕/触摸/PMU/RTC/SD、
#                        LVGL 移植层、字体、配置存储、电源基础设施）
#   · MAIN_SRCS_PLAYER ：只有交互域分支会调用（播放引擎/蓝牙/列表/各 UI 页面）
#   · MAIN_SRCS_SYNC   ：只有飞地分支会调用（飞地界面 + USB MSC/UAC）
#
# 分组只用于**可读性与依赖梳理**，不再裁剪编译集合；"分支互斥"由运行时判断
# `fw_world_is_inner()` 保证（交互域绝不调 tinyusb_driver_install，
# 飞地绝不调 audio_init/bt_service_init）。
#
# ⚠ 分组别删：它记录了"哪些源码属于哪个运行域"，改分支隔离逻辑时要照着看。
# ⚠ 飞地漏了某个源文件时表现为链接期 undefined reference（不会静默变坏）。
# ⚠ 二合一会让镜像变大（约 3.2MB，factory 4MB 仍放得下）；`--gc-sections` 丢不掉
#   分支专属的代码，因为两个分支都还可达。
# ============================================================================

# ---- 两个运行域都要的：启动入口、屏幕/触摸/PMU/RTC/SD 驱动、LVGL 移植层、
#      字体、配置存储、运行域切换与启动判定，
#      以及**电源基础设施**（飞地也要"空闲自动息屏 + 超时关机"：
#      deep_worker 大栈执行器、power_service 电源服务、fake_shutdown 关机链、
#      button_service 按键服务 —— 这几个模块内部用 `fw_world_is_inner()`
#      在运行时跳过播放器专属步骤：保存播放位置/停解码/关 DAC） ----
set(MAIN_SRCS_SHARED
    "main.c"
    "core/system/fw_switch.c"      # RTC 启动位域切换（交互域 ↔ 飞地，不碰 flash）
    "core/hardware/display.c"
    "core/hardware/touch.c"
    "core/hardware/axp2101.c"
    "core/hardware/rtc.c"
    "core/hardware/battery.c"
    "core/hardware/sd_card.c"
    "core/hardware/button_service.c"   # 上/下键事件（飞地只用"任意键亮屏/长按关机"）
    "core/hardware/imu.c"              # QMI8658 加速度计（时钟表盘晃动波形）
    # 蓝牙协议栈底座：控制器/Bluedroid/GAP/配对 + AVRCP 绝对音量映射，
    # 只服务交互域的 bt_service（A2DP Source）。
    "core/hardware/bt/bt_stack.c"
    "core/storage/config_store.c"
    "core/utils/deep_worker.c"         # 息屏/亮屏/关机的内部 RAM 大栈执行器
    "core/utils/power_service.c"       # 自动息屏 + 息屏未播放超时关机 + 低电关机
    "core/utils/fake_shutdown.c"       # 关机链（或插电时"重启进充电界面"）

    "core/ui/lvgl_port.c"
    "core/ui/lvgl_mem.c"
    "core/ui/lvgl_ppa_accel.c"
    "core/ui/lvgl_ppa_rotate.c"
    "core/ui/touch_test.c"         # lvgl_port 的"触摸区域测试"（运行时开关）
    "core/utils/task_psram.c"      # touch_init 等用 PSRAM 栈建任务
    "core/utils/boot_trace.c"      # 开机时间线探针（quickconfig BOOT_TRACE，默认空实现）
    "core/fonts/system_smaller_font.c"
    "core/fonts/system_global_font_lite.c"
    "core/fonts/font_npf.c"
    "core/fonts/system_font.c"
    "core/fonts/np_icon_play_font.c"   # 播放页图标字体：播放/暂停 58px
    "core/fonts/np_icon_skip_font.c"   # 播放页图标字体：上一曲/下一曲 40px
    "core/fonts/font_dseg7_bold_104.c"   # 时钟表盘：标准作战态 时:分 数码管字体
    "core/fonts/font_dseg7_bold_100.c"   # 时钟表盘：紧急事态 时:分 数码管字体
    "core/fonts/font_dseg7_bold_92.c"    # 时钟表盘：觉醒态 时:分 加宽数码管字体
    "core/fonts/font_dseg7_bold_44.c"    # 时钟表盘：秒框数码管字体
    "core/fonts/font_oswald_bold_18.c"   # 时钟表盘：同步率百分比
    "core/fonts/font_oswald_bold_13.c"   # 时钟表盘：顶部电量/电压
    "core/fonts/standby_fonts/font_standby_time.c"    # 黑胶唱机表盘：Montserrat Bold 60px 时间数字
    "core/fonts/standby_fonts/font_standby_small.c"   # 黑胶唱机表盘：Montserrat Medium 12px 日期
    "ui/toast.c"
    "ui/confirm_dialog.c"          # 通用确认弹窗 + 全屏加载层（两个运行域共用）
    "ui/status_bar.c"              # 顶部状态栏（播放器 与 安全飞地页共用）
    "ui/grid_common.c"             # 3×3 九宫格构件（播放设置页 与 安全飞地页共用）
    # 日期/时间滚轮弹窗（设置菜单与开机流程使用）
    "ui/time_date_popup.c")

# ---- 只有交互域的播放分支会调用：播放引擎、蓝牙音频、列表/UI、
#      播放器专属电源策略与资源（诊断用内存快照 / 封面也在这里） ----
set(MAIN_SRCS_PLAYER
    "core/hardware/boot_reason.c"
    "core/hardware/pldata.c"
    "core/hardware/audio/audio.c"
    "core/hardware/audio/harmonia_spectrum.c"  # 无锁 PCM 观测 + UI 侧 26 段频谱分析
    "core/hardware/audio/resampler.c"
    "core/hardware/audio/bt_audio.c"
    "core/hardware/audio/bt_a2dp_encoder.c"  # A2DP Source 应用层 SBC/AAC 编码（external codec）
    "core/hardware/bt/bt_service.c"
    "core/storage/bt_store.c"
    "core/storage/playlist_store.c"
    "core/storage/playlist_builder.c"
    "core/storage/song_sort.c"       # 曲库条目排序（数字/字母/中文拼音首字母），见 song_sort.h
    "core/storage/playlist.c"
    "core/hardware/audio/cs43131.c"
    "core/hardware/audio/mp3_player.c"
    # 解码统一门面 + 静态注册表（mp3/flac/ogg/wav/aac 的操作表都在这里）
    "core/audio_decoders/audio_codec_registry.c"
    "core/audio_decoders/wav_decoder.c"    # WAV 是本工程自己实现的解析器（非第三方库）
    "core/audio_decoders/minimp3_impl.c"
    "core/audio_decoders/dr_flac_impl.c"
    "core/hardware/audio/eq.c"
    "core/hardware/audio/sound_preset.c"   # 内置音效方案（QYOS 移植：3 个 10 段 EQ 预设）
    "core/player/player_controller.c"
    "core/player/shuffle_player.c"
    "core/ui/virtual_list.c"
    "core/ui/click_wheel.c"
    "core/ui/global_style.c"
    "core/utils/sleep_timer.c"
    "core/utils/quiet_mode.c"
    "core/utils/monkey_test.c"     # quickconfig MONKEY_TEST：开机自动虚拟滑动/下拉压测
    "core/image/default_cover.c"
    "core/image/boot_splash_img.c"     # 开机画面：读 TF 卡 /sdcard/pic/*.jpg（cover_jpeg → RGB565）
    "core/image/default_cover_rgb.c"   # 默认封面：2bit 索引色运行时展开为 RGB565（已启用）
    "ui/watchface_bg.c"                # 时钟表盘三张 460×460 背景（JPEG 压缩，运行时解码）
    "ui/watchface_standby_bg.c"        # 新增黑胶唱机表盘参考底图（JPEG，运行时解码）
    "core/image/cover_jpeg.c"
    "core/music/song_meta.c"
    "core/music/cover_art.c"
    "ui/app.c"
    "ui/battery_indicator.c"
    "ui/bt_settings.c"
    "ui/bt_quick_panel.c"
    "ui/boot_flow.c"
    "ui/clock_display.c"
    "ui/clock_text.c"
    "ui/dir_list.c"
    "ui/key_handler.c"
    "ui/list_common.c"
    # Harmonia 中文界面的小字号字库：CJK 16 / 数字 48 / 等宽 14 / 微型 10。
    # 字库只占 Flash，不占内部 RAM；显示时由 LVGL 从映射地址取位图。
    "ui/harmonia_fonts/font_grid_cjk_16.c"
    "ui/harmonia_fonts/font_grid_num_48.c"
    "ui/harmonia_fonts/font_grid_mono_14.c"
    "ui/harmonia_fonts/font_grid_micro_10.c"
    "ui/harmonia_fonts/harmonia_fonts.c"
    "ui/harmonia_settings.c"
    "ui/harmonia_toggle.c"          # 全界面统一的开/关滑块（橙底白块 / 墨线黑块）
    "ui/main_ui.c"
    "ui/now_playing.c"
    "ui/now_playing_lyrics.c"      # 正在播放页歌词层（渐变/滚动/显隐判断）
    "ui/notification_panel.c"
    "ui/player_ticker.c"
    "ui/playlist_page.c"
    # 设置菜单：主文件用 #include 把 ui/settings/ 下的页面片段拼成同一个
    # 编译单元（unity build），**只列主文件**；settings_nav.c 与
    # settings_page_*.c 是片段，不能加进来（会重复定义）。
    "ui/settings/settings_main.c"
    "ui/settings_page.c"
    "ui/sound_preset_popup.c"   # 「音效方案」弹窗（QYOS 移植：3 个内置预设）
    "ui/watchface.c")           # EVA 风格时钟表盘（锁屏；IMU 晃动波形）

# AAC-LC（m4a/aac）：由 CONFIG_AUDIO_ENABLE_AAC 一键裁剪；关闭时这三个源文件
# 完全不进构建，audio_codec_registry.c / cover_art.c 里的对应分支也被同一宏挡住。
if(CONFIG_AUDIO_ENABLE_AAC)
    list(APPEND MAIN_SRCS_PLAYER
        "core/audio_decoders/aac_decoder.c"
        "core/audio_decoders/mp4_demux.c"
        "core/audio_decoders/adts_parser.c")
endif()

# 歌词解析（内置标签 + .lrc）：默认编进交互域分支。CONFIG_LYRICS 关闭时整个模块
# 不编译，player_controller.c 的调用点由同一宏挡住；按播放进度实时串口打印另由
# CONFIG_LYRICS_SERIAL_LIVE 控制（release overlay 关闭，避免占用控制器时间）。
if(CONFIG_LYRICS)
    list(APPEND MAIN_SRCS_PLAYER
        "core/music/lyrics.c"
        "core/music/embedded_lyrics.c"   # 内置歌词提取（USLT/SYLT/Vorbis/©lyr）
    )
endif()

# ---- 只有飞地分支会调用：主界面 + USB传歌（usb_msc）+ USB声卡（uac）
#      + 它的最小启动流程 ----
set(MAIN_SRCS_SYNC
    "core/system/inner_world_app.c"   # 飞地启动流程（最小初始化 → 主界面）
    "core/system/usb_device.c"        # USB 设备栈管理器（MSC / UAC 共用，只安装一次）
    "core/system/usb_msc.c"           # USB 传歌：SD 卡 → USB MSC（TinyUSB）
    "core/system/usb_uac.c"           # USB 声卡：UAC2 48k/24bit 立体声 → DAC
    "core/system/usb_trace.c"         # USB 事件轨迹（RTC 内存，quickconfig USB_TRACE）
    "core/hardware/audio/harmonia_recorder.c"  # 飞地录音机：PDM 采集、ADPCM WAV 与本地回放
    "ui/inner_world_ui.c"             # 两页骨架：状态栏 + 九宫格 + 模式管理
    "ui/recorder_icon.c"              # 录音机入口的橙色圆角线稿（38×34 ARGB8888）
    "ui/harmonia_recorder_ui.c"       # 录音机全屏界面：录音/回放/列表
    "ui/wifi_icon.c"                  # Wi-Fi 传歌入口的橙色弧点线稿（38×30 ARGB8888）
    "ui/wifi_local_ui.c"              # Wi-Fi 传歌二级选择页：连接本地WiFi / 热点传歌
    "ui/wifi_transfer_ui.c"           # Wi-Fi 传歌全屏界面：双二维码与手机上传反馈
    "ui/inner_world_play.c")          # 第 2 页：DAC 模式的播放界面

# 三个分组合并：二合一后**全部**编进同一份固件（顺序与拆分时代保持一致，
# 便于对照历史构建产物的符号/体积变化）。
set(MAIN_SRCS ${MAIN_SRCS_SHARED} ${MAIN_SRCS_PLAYER} ${MAIN_SRCS_SYNC})

# 性能监视（内存 + 双核 CPU 使用率，串口每 2s 输出）仅当 CONFIG_PERFORMANCE_MONITOR
# 开启时编译；关闭可减小固件并省掉监视任务的内存开销（依赖
# CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS，见 sdkconfig.defaults）。
# ⚠ 两个运行域共用同一份（飞地分支也调 startPerformanceMonitor）：
#   只由 debug / release 变体决定开关。
if(CONFIG_PERFORMANCE_MONITOR)
    list(APPEND MAIN_SRCS "core/utils/performance_monitor.c")
endif()

# 内存快照诊断（CONFIG_MEM_TRACE，release 关闭）：启动各阶段与封面加载打印
# 内部 RAM / DMA / PSRAM 占用，用于定位内存消耗者（见 IRAM_DMA_AUDIT.md）。
# 关闭时不编译本文件，且 mem_trace.h 会把所有调用点退化为空语句。
# ⚠ 只有交互域分支调用它（飞地的启动流程没插桩），但文件本身与分支无关。
if(CONFIG_MEM_TRACE)
    list(APPEND MAIN_SRCS "core/utils/mem_trace.c")
endif()

# 默认封面：Flash 里只有 2bit 索引色素材（default_cover.c，约 52KB）。
# 原 423KB 的 RGB565 素材（default_cover_flash.c）已删除；运行时展开成
# RGB565（default_cover_rgb.c）当前启用（main.c 在 system_font_init 之前预生成）。
# 见 ideas_and_exps/XIP_FROM_PSRAM.md §4.3。

# 系统字体：NPF1 全字库在 font 分区里（运行时 mmap，见 core/fonts/font_npf.c），
# 固件内只编译精简字库做兜底（system_global_font_lite）——两者都常驻 MAIN_SRCS。
# 20px 小字体（system_smaller_font）也常驻，供状态栏时间/两行文字图标使用。
# ⚠ 不再有 FreeType / TTF：字体是预烘焙的位图（bpp2），由 core/fonts/system_font.c
#   在 NPF 与内嵌精简字库之间二选一，详见 ideas_and_exps/NPF_FONT.md。
# 开机画面：读取 TF 卡 /sdcard/pic 下的 JPG（boot_splash_img.c，cover_jpeg 解码）；
# 卡上没有/解码失败时保持黑屏正常开机（固件内不再包含开机图片）。

idf_component_register(
    SRCS ${MAIN_SRCS}
    INCLUDE_DIRS "." "core" "ui")

# ============================================================================
# tusb_config.h overlay：把本项目的 USB（UAC2）配置注入 TinyUSB 组件
# ----------------------------------------------------------------------------
# 背景：esp_tinyusb 的 Kconfig **没有 AUDIO 类**（只有 CDC/MSC/MTP/HID/MIDI/
#   VENDOR/DFU/BTH/NET），而 CFG_TUD_AUDIO* 是一大组编译期参数（通道/位深/EP
#   大小/FIFO 深度/反馈法），做不成 Kconfig。官方做法就是"由上层提供
#   tusb_config.h 并注入 tinyusb 组件的 include 路径"——esp_tinyusb 自己就这么干
#   （`target_include_directories(${tusb_lib} PRIVATE "include")`），Espressif 的
#   usb_device_uac、oto-clock 也是同一招。
#
# 我们放 main/usb_tusb_config/tusb_config.h：`#include_next` 先吃进 esp_tinyusb
# 自带的那份（MSC/PHY/任务/描述符等既有配置），再追加 UAC2 段。这里以 BEFORE
# 注入到三个目标的最前面，保证三者看到**同一份**配置：
#   · espressif__tinyusb      —— 编译 audio 类本体（决定 tud_audio_* 是否存在、
#                                以及 CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ 多大）
#   · espressif__esp_tinyusb  —— 它的编译单元也 include "tusb.h" → tusb_config.h
#   · main（${COMPONENT_LIB}） —— usb_uac.c 直接用 CFG_TUD_AUDIO_FUNC_1_* 宏
# ⚠ 三者必须一致，否则 CFG_TUD_* 会出现两套定义（结构体/缓冲尺寸对不上）。
# ⚠ 2026-11-24 之前这里是 `patches/esp_tinyusb_uac/`（整份文件回写的补丁），
#   升级 esp_tinyusb 会被组件管理器覆盖、还要 `--reconfigure` 才回写；改成本
#   overlay 后不再动 managed_components/。
# ============================================================================
set(_tusb_cfg_dir "${CMAKE_CURRENT_LIST_DIR}/usb_tusb_config")
target_include_directories(${COMPONENT_LIB} BEFORE PRIVATE "${_tusb_cfg_dir}")
idf_build_get_property(_build_components BUILD_COMPONENTS)
# ⚠ 托管组件的注册名可能是 "espressif__tinyusb" 也可能是短名，两种都试；
#   用 BUILD_COMPONENTS 判存在，避免对不存在的组件调 idf_component_get_property。
foreach(_tusb_comp espressif__tinyusb tinyusb espressif__esp_tinyusb esp_tinyusb)
    if(_tusb_comp IN_LIST _build_components)
        idf_component_get_property(_tusb_lib ${_tusb_comp} COMPONENT_LIB)
        if(_tusb_lib)
            target_include_directories(${_tusb_lib} BEFORE PRIVATE "${_tusb_cfg_dir}")
            message(STATUS "tusb_config overlay -> ${_tusb_comp}")
        endif()
    endif()
endforeach()
unset(_tusb_cfg_dir)
unset(_build_components)
unset(_tusb_comp)
unset(_tusb_lib)

# 第三方单文件解码库（minimp3/dr_flac）含有未使用变量等警告，
# 关闭这些文件的警告，避免被 IDF 的 -Werror 拦下。OGG 的 Tremor/libogg
# 是独立组件，已在各自 CMakeLists 内固定 -O2 并屏蔽第三方告警。
set_source_files_properties(
    "core/audio_decoders/minimp3_impl.c"
    "core/audio_decoders/dr_flac_impl.c"
    PROPERTIES COMPILE_OPTIONS "-w")

# ============================================================================
# 构建期补丁：回写 patches/ 下针对**托管组件**的修改
# ----------------------------------------------------------------------------
# ⚠ 为什么需要"构建期"应用：托管组件位于 managed_components/，由
#   idf-component-manager 拉取；本机 3.1.2 **不支持**原生的 patches/ 机制
#   （已实测搜索，包内无任何 patch 相关代码），直接改那里的源文件会在下次
#   组件管理器更新时被覆盖。
#   做法：把**改好的整份文件**放在 patches/<补丁集>/ 下，目录结构与组件内
#   一致；每次 CMake 配置阶段逐文件比对内容，**不一致才回写**（幂等，不会
#   造成无谓重编）。日后上游合入了对应修复，比对结果相同 → 自动变成空操作，
#   届时可把对应条目删掉。
# ============================================================================

# ---- 补丁集 1：LVGL 的 IRAM_ATTR 段号冲突（IDF 6.1 + GCC 15） --------------
# 现象（2026-11 迁移到 IDF 6.1 时的第一个构建失败点）：
#   lvgl/src/misc/lv_color.c:317:1: error: ignoring attribute 'section (".iram1.4")'
#   because it conflicts with previous 'section (".iram1.1")' [-Werror=attributes]
#   （lv_color_op.c / lv_math.c 同样报，均为 "头文件里声明 + .c 里定义"）
#
# 根因（两处变更叠加，都不是 LVGL 的设计问题，而是**漏改**）：
#   · IDF 6.1 把 IRAM_ATTR 改成带 __COUNTER__ 的唯一子段
#     （esp_common/include/esp_attr.h）：
#         #define IRAM_ATTR _SECTION_ATTR_IMPL(".iram1", __COUNTER__)
#     于是同一个函数在**声明**处展开成 .iram1.1、在**定义**处展开成 .iram1.4，
#     两处段名不同。
#   · IDF 6.1 起 CONFIG_COMPILER_DISABLE_DEFAULT_ERRORS 默认 n，GCC 15 的
#     -Wattributes 从警告升级为错误。
#
# 上游修法（本补丁就是它）：lvgl/lvgl PR #10737
#   "fix(attributes): remove LV_ATTRIBUTE_FAST_MEM from declarations"
#   —— 按 lvgl#4391 早已定下的约定（属性只留在**定义**和头文件里的
#   static inline 定义上，**不留在声明上**），把 3 处声明上的属性注释掉。
#   ⚠ 关键：**不动任何定义**，所以函数照样被放进 IRAM（实测 map/objdump：
#     lv_color_16_16_mix 落在 .iram1.1 → 最终 .iram0.text，地址 0x403793e4，
#     与补丁前逐字节一致），**零性能损失**，比"关掉 FAST_MEM"或"降级警告"干净。
#   证据：同一文件里 lv_math.h:53 的 lv_trigo_sin 本来就是注释形式
#     （int32_t /* LV_ATTRIBUTE_FAST_MEM */ lv_trigo_sin(...)），只有
#     lv_trigo_cos 漏了——印证这是漏改而非设计。
#   ⚠ 上游 9.6 仍未合入该 PR（2026-11 查证），故暂时无法靠升级解决。

# ---- 补丁集 2：esp_lcd_touch 的组件依赖 ------------------------------------
# IDF 6.0 起旧 `driver` 组件不再**公共依赖** esp_driver_gpio 等 18 个子组件，
# 而 esp_lcd_touch 一边 include "driver/gpio.h"（连公开头文件里都用 gpio_num_t）、
# 一边大量调用 gpio_install_isr_service / gpio_intr_enable / gpio_isr_handler_add /
# gpio_isr_handler_remove / gpio_intr_disable，CMakeLists 里却只写
# `REQUIRES "driver" "esp_lcd"`。当前能编过纯粹是 esp_lcd 转发依赖的结果，
# 上游 esp_lcd 一旦收窄依赖即编译失败。补成显式 PRIV_REQUIRES esp_driver_gpio。
# （本项目本地那 3 个触摸驱动 + esp_lcd_qspi_amoled 有同样的隐患，已经直接改在
#   仓库内它们的 CMakeLists 上——那些组件本身就在版本控制里，无需补丁。）

# ⚠ 内层文件清单用**逗号**分隔，不能用分号：CMake 的 list 语义里分号就是分隔符，
#   无论怎么转义，外层 foreach 展开时都会被拆开（这里踩过一次：文件清单被拆成
#   独立元素，list(GET ... 2) 取不到东西）。故此处用 "|" 分层、"," 分文件。
#
# ⚠ 局限：本机制只对**源文件**可靠（配置阶段回写、编译阶段读取，先后无所谓）。
#   **不能**用来自动改某个托管组件自己的 CMakeLists.txt——组件的 CMakeLists 是在
#   它被配置时读的，而 main 的 CMake 在它之后才执行（实测：esp-dsp 想在 CMakeLists
#   里做 SRCS 过滤，回写成功但当次/后续构建都不会重新配置，规则始终是旧的）。
#   需要改托管组件的构建脚本时，只能改它在 idf_component.yml 里的版本，或改用
#   本项目自己的组件（参见 ideas_and_exps/BLUETOOTH_AUDIO.md 里 esp-dsp 的说明）。
set(_patch_sets
    "lvgl_fast_mem_decl|managed_components/lvgl__lvgl|src/misc/lv_color.h,src/misc/lv_color_op.h,src/misc/lv_math.h"
    "esp_lcd_touch_deps|managed_components/espressif__esp_lcd_touch|CMakeLists.txt"
    "esp_tinyusb_audio_psram|managed_components/espressif__tinyusb|src/class/audio/audio_device.c")

foreach(_set ${_patch_sets})
    string(REPLACE "|" ";" _set_parts "${_set}")
    list(GET _set_parts 0 _set_name)
    list(GET _set_parts 1 _set_component)
    list(GET _set_parts 2 _set_files)
    string(REPLACE "," ";" _set_files "${_set_files}")
    set(_root "${CMAKE_CURRENT_SOURCE_DIR}/../patches/${_set_name}")
    set(_patched 0)
    foreach(_rel ${_set_files})
        set(_src "${_root}/${_rel}")
        set(_dst "${CMAKE_CURRENT_SOURCE_DIR}/../${_set_component}/${_rel}")
        if(NOT EXISTS "${_src}")
            message(WARNING "补丁源文件缺失，跳过：${_src}")
        elseif(NOT EXISTS "${_dst}")
            message(WARNING "补丁目标不存在，跳过（组件版本可能已变）：${_dst}")
        else()
            # ⚠ 换行符归一化后再比较：本仓库 core.autocrlf=true，patches/ 下的
            #   补丁源（受 git 管理）与 managed_components/ 下的目标（gitignore、
            #   由组件管理器按 LF 解包）**换行符可能不一致**。CMake 的 file(READ)
            #   当前会归一化换行，所以裸比较也不会误判；但那样就依赖了未文档化的
            #   行为与各人的 git 配置——一旦某台机器上不归一化，就会**每次配置都
            #   回写**（表现为 lvgl 每次全量重编）。故显式去掉 \r 再比、也写归一化
            #   内容，让"是否相同"只取决于代码本身。
            file(READ "${_src}" _src_content)
            file(READ "${_dst}" _dst_content)
            string(REPLACE "\r" "" _src_norm "${_src_content}")
            string(REPLACE "\r" "" _dst_norm "${_dst_content}")
            if(NOT _src_norm STREQUAL _dst_norm)
                file(WRITE "${_dst}" "${_src_norm}")
                math(EXPR _patched "${_patched} + 1")
            endif()
        endif()
    endforeach()
    if(_patched GREATER 0)
        message(STATUS "构建期补丁：已回写 ${_patched} 个文件（${_set_name}）")
    else()
        message(STATUS "构建期补丁：已是最新，无需回写（${_set_name}）")
    endif()
endforeach()
unset(_patch_sets)
unset(_set_parts)
unset(_set_name)
unset(_set_component)
unset(_set_files)
unset(_root)
unset(_src)
unset(_dst)
unset(_src_content)
unset(_dst_content)
unset(_src_norm)
unset(_dst_norm)
unset(_patched)
unset(_rel)

# ============================================================================
# 不再有 IDF 本体补丁（2026-11-24 起）
# ----------------------------------------------------------------------------
# A2DP 改用 **external codec** 后，btc_av_reg_sep / SEP 能力表在 IDF 6.1 原版
# 里就是正常编译路径（那段代码本来就包在 `#if (BTC_AV_EXT_CODEC == TRUE)` 里，
# 而我们现在把这个开关打开了），不需要再改 IDF 源码。
# 历史补丁 patches/bt_a2dp_sink_sep/ 已删除；IDF 里的 btc_av.c / bta_av_co.c
# 应保持 pristine —— 若曾被回写过，执行一次：
#   git -C <IDF_PATH> checkout -- components/bt/host/bluedroid/btc/profile/std/a2dp
# 背景与证据链见 ideas_and_exps/A2DP_SINK_CRACKLE.md §8。

# ============================================================================
# LVGL 9 自定义分配器（core/ui/lvgl_mem.c）的链接顺序修正
# ----------------------------------------------------------------------------
# Kconfig 选中 CONFIG_LV_USE_CUSTOM_MALLOC 后，LVGL 的 src/stdlib/lv_mem.c 会
# 引用外部符号 lv_malloc_core / lv_free_core / lv_realloc_core / lv_mem_init，
# 这些由本组件（main）的 core/ui/lvgl_mem.c 提供。
#
# 但项目的最终链接顺序是 `liblvgl__lvgl.a → libmain.a → liblvgl__lvgl.a`
# （IDF 的依赖排序：main 依赖 lvgl，于是把 lvgl 再重复一次）：
#   · 第一遍扫 liblvgl 时，没有任何"当前未定义"的符号需要它，所以一个 .o
#     都不会被拉进来；
#   · 接着扫 libmain.a：此时未定义集合来自 main 自己的目标文件（lv_init 等），
#     **不含 lv_malloc_core**（main 不直接调它），因此提供这些符号的 lvgl_mem.o
#     不会被拉进来；
#   · 第二遍扫 liblvgl 时才拉入 lv_mem.o，它这才产生 lv_malloc_core 等未定义
#     符号 —— 而 libmain.a 已经扫过，不会再回看，于是报 undefined reference。
# 实测报错：`undefined reference to 'lv_malloc_core' / 'lv_free_core' /
# 'lv_realloc_core' / 'lv_mem_init'`。
#
# 用 `-u`（--undefined）在链接开始前就把 lv_malloc_core 标为未定义，强制
# 链接器在扫 libmain.a 时就拉入 lvgl_mem.o（一个 .o 里的其它符号随之全进来）。
# 该选项在改回 CLIB/BUILTIN 分配器时也无害：那时符号由 lvgl 自己的
# stdlib/*/lv_mem_core_*.c 提供，同样能正常解析。
# ============================================================================
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,-u,lv_malloc_core")

# ============================================================================
# 系统字体（NPF1 位图全字库）——**不需要任何组件接线**
# ----------------------------------------------------------------------------
# 2026-11 从 TTF/FreeType 改回位图字体：字形位图与 glyph_dsc 都是离线预烘焙的
# 二进制（spiffs/system.npf → font 分区），运行时只做 esp_partition_mmap + 填
# lv_font_fmt_txt_dsc_t（见 core/fonts/font_npf.c）。因此这里**没有** FreeType
# 链接、没有 FT_CONFIG_OPTIONS_H、也没有 lv_ftsystem.c 的链接顺序问题——那一整段
# 历史接线（以及 ftoption_lvgl.h）已随 TTF 一起删除。
# ============================================================================

# ============================================================================
# PPA（ESP32-S31 的 2D 像素加速器）接线 —— LVGL 9.4 自带 PPA 绘制单元
# ----------------------------------------------------------------------------
# `CONFIG_LV_USE_PPA=y` 时 LVGL 的 src/draw/espressif/ppa/* 会：
#   1) #include "driver/ppa.h" / "esp_cache.h" / "hal/color_hal.h"；
#   2) 在 lv_draw_ppa_private.h 里做编译期对齐检查：
#        CONFIG_LV_ATTRIBUTE_MEM_ALIGN_SIZE == CONFIG_CACHE_L1_CACHE_LINE_SIZE
#   3) 在 lv_init() 里调用 lv_draw_ppa_init()（无需应用侧再初始化）。
#
# 但托管组件 lvgl 的 env_support/cmake/esp.cmake 虽然写了
#   PRIV_REQUIRES esp_driver_ppa esp_mm ...
# 在本工程（IDF 6.1 + 组件管理器）实测**没有把 include 目录传进 lvgl 的编译**
# （表现为 fatal error: driver/ppa.h: No such file or directory）。
# 所以这里像 FreeType 一样，手动把 PPA 组件链接给 lvgl 目标。
#
# ⚠ 第二个坑：LVGL 头里写的是 `CONFIG_CACHE_L1_CACHE_LINE_SIZE`（ESP32-P4 的
#   符号名），而 ESP32-S31 的 Kconfig 里叫 `CONFIG_CACHE_L1_DCACHE_LINE_SIZE`
#   （=64）。不补这个宏就会命中 #error "For using PPA buffers need to be
#   aligned to 64-byte boundary!"，即使两个 LVGL 对齐配置都已经设成 64。
# ============================================================================
if(CONFIG_LV_USE_PPA)
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
    idf_component_get_property(ppa_lib esp_driver_ppa COMPONENT_LIB)
    idf_component_get_property(mm_lib esp_mm COMPONENT_LIB)
    if(TARGET ${ppa_lib} AND TARGET ${mm_lib})
        target_link_libraries(${lvgl_lib} PRIVATE ${ppa_lib} ${mm_lib})
    else()
        message(WARNING "PPA 组件目标缺失：LV_USE_PPA 可能编译失败")
    endif()
    target_compile_definitions(${lvgl_lib} PRIVATE
        "CONFIG_CACHE_L1_CACHE_LINE_SIZE=${CONFIG_CACHE_L1_DCACHE_LINE_SIZE}")
endif()

# ============================================================================
# font 分区（partitions.csv 的 font @ 0x600000，6MiB）：字体**不由构建系统烧录**
# ----------------------------------------------------------------------------
# 2026-10-25 改版：这里原本用
#     esptool_py_flash_target(font-flash ...) + esptool_py_flash_to_partition(...)
# 注册一条 `idfc idfpy font-flash` 目标（"平时 idfc flash / 换字体才 font-flash"），
# 现已**整段移除**。原因两条：
#   · 字体是"装一次就不动"的数据，为它单独维护一条 ninja 目标太重；
#   · 那条目标还自带一串坑：`-p COMx` 传不进去 —— esptool 的端口是**烧录那一刻**
#     才读环境变量 `ESPPORT`（components/esptool_py/get_port_args.cmake 刻意不在配置期
#     展开），而 ninja 是 idfc 服务器拉起的，客户端设的 ESPPORT 同样传不过去，于是
#     esptool 只能逐个串口试（实测记录见 FONT_FLASH.md §7）。
# 现在：**分区表只保留位置**，字体由装机/换字体的人用手边的 esptool 手动刷一条命令
# （装固件的人本来就有 esptool，构建系统这边不再需要任何自定义目标）：
#     esptool.exe --chip esp32s31 --port COMx write_flash 0x600000 spiffs/system.npf
# 完整说明（何时必须刷、怎么校验刷成功、分区 6MiB 上限、IDF 环境下的等价命令、
# 历史坑）见 **ideas_and_exps/FONT_FLASH.md**。
# 运行期不受影响：font 分区仍是裸二进制、无文件系统，由 core/fonts/font_npf.c
# 做一次 esp_partition_mmap 后直接按指针读（不再有 lv_fs 驱动）。
# ⚠ 2026-11 分区重排：font 从 4MiB@0x800000 改成 6MiB@0x600000（装 4.44MiB 的
#   NPF1 全字库），factory 相应缩小；**起始偏移变了 → 必须重刷字体**。后续重排
#   （factory 缩到 4MB、删 otadata、新增 cdrom）见 partitions.csv 头部记录。
# ⚠ font 分区的内容不由构建系统烧录，本段只做提示。
# ============================================================================
# 只提示一次：字体不在固件里，"重刷分区表 / 换新机器 / 换字体"都要手动刷字体分区，
# 否则界面会静默回退内嵌位图字体（能开机，但生僻字、日文会缺字变方框）。
message(STATUS "提示：font 分区（0x600000）的内容需手动刷入 —— esptool write_flash 0x600000 spiffs/system.npf（见 ideas_and_exps/FONT_FLASH.md）")

set_source_files_properties(
    ${LV_DEMOS_SOURCES}
    PROPERTIES COMPILE_OPTIONS
    -DLV_LVGL_H_INCLUDE_SIMPLE)
