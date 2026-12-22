# Harmonia Player

基于 ESP32-S31 / FakePodNano Pro 的 Harmonia Grid 4.0
界面与音频优化工程。硬件、分区、字体包和原始播放器模块沿用上游，界面层重写为
460×460 暖纸底 / 墨黑 / 信号橙的风格，并使用中文界面与四套本地点阵字库。
播放页中央频谱随 33ms 主定时器实时刷新：Q4 定点平滑、独立重力峰值帽与局部
像素重绘；底部波形保持 220ms 门槛步进（实际约 231ms / 4.3Hz）。主 UI 定时器
保持 33ms，音频解码与播放路径独立运行。

播放页手势：
上缘下滑拉出控制中心，控制中心内任意位置上滑收回；
左缘右滑拉出曲库抽屉，仅从右侧露出的抽屉外区域左滑收回；
下缘上滑拉出歌词，歌词内任意位置下滑收回。
三个抽屉均双向实时跟手：正向拉开超过 130px 松手展开；已展开后反向推回超过115px 松手收回，未超过阈值（含拖到一半再反向拉回）则弹回完全展开。
控制中心与歌词的55px反向边缘热区只需3px即可起手；曲库内部横滑与点击露出区不再返回。

主界面当前为「格式 / 歌曲 + TRACK / 电量盘面」三格信息。底部播放控制区占据整个
左中区域，放大后的上一首 / 播放 / 下一首保持 32 / 38 / 32px，控制行较上一版再上移
8px；滤波/增益状态不再占据播放页。曲库抽屉默认显示全部曲目，含动态拼音字母索引
与自绘滚动条；歌词页删除顶部歌曲信息，整屏居中放大滚动，过长歌词按视口宽度换行，
不再提供底部返回或右侧滚动条。首次开机的「快速入门说明」及其持久化开关已移除，
用户直接进入主界面。

## 文档

- [交互界面、频谱通路与验证记录](ideas_and_exps/HARMONIA_UI_AUDIO.md)

## 构建

本机通过 `G:\work\esp\activate-idf.ps1` 激活 ESP-IDF 6.1 工具链，在本目录执行：

```powershell
. 'G:\work\esp\activate-idf.ps1'
$env:PYTHONUTF8 = '1'

# release（显式把 SDKCONFIG 放到目标目录，并每次指定 release defaults，
# 避免根目录已有 sdkconfig 的开关覆盖 release 配置）
python "$env:IDF_PATH\tools\idf.py" -B build/release `
  -DSDKCONFIG=G:/work/Harmonia_Player/build/release/sdkconfig `
  -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.release" build
```

本项目只构建并输出 release 固件，不输出 debug 固件。产物为
`build/release/Harmonia_Player.bin`。真机写入时保留引导、分区表与字体分区，
只更新 factory 区（本机端口按实际连接修改）：

```powershell
python -m esptool --chip esp32s31 -b 460800 -p COM3 `
  write-flash 0x10000 build/release/Harmonia_Player.bin
```

首次给全新设备刷机时，还须按上游文档写 bootloader、分区表与
`spiffs/system.npf`；只更新本工程固件时不需要重刷字体或 NVS。

## 关键源文件

- `main/ui/main_ui.c`：Harmonia Grid 4.0 界面、手势、浮层与数据接线。
- `main/ui/app.c`：UI 启动入口。
- `main/ui/harmonia_fonts/`：中文 16px、数字 48px、等宽 14px、微型 10px 字库及 NPF 全字库兜底。
- `main/core/hardware/audio/harmonia_spectrum.c/.h`：PCM 只读采样与 26 段 FFT。
- `main/core/hardware/audio/audio.c`：音频写入前挂接采样点。
- `main/core/hardware/audio/mp3_player.c`：解码/播放任务优先级。
