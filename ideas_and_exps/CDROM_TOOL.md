# 电脑版工具（cdrom 分区 → SD 卡）

> 2026-11 新增。把 Windows 端配套工具 `NightPlayerNanoInfoScanner.exe`
> 打进 **cdrom 分区**，用户可以在设备上**设置 → 电脑版工具**里一键把它
> 导出到 SD 卡根目录，插卡到电脑上直接双击运行。
>
> ⚠ **2026-12-12 按用户要求删除设置里的「电脑版工具」入口**
> （`settings_page_desktop_tool.c` 已删）：设备上不再有导出按钮，但
> **cdrom 分区、`core/storage/cdrom_tool.c` 与 `tools/pack_cdrom.py` 保留**，
> 老设备/安装器/工具链仍按本文档工作；需要重新提供入口时，按 §5/§7 的
> 代码位置恢复设置页即可。

---

## 1. 背景

固件能播歌、能显示内嵌封面，但**批量**为曲库生成 `.npd` 元数据（标题 /
副标题 / 回放增益 / 460×460 封面）需要电脑端工具
**NightPlayerNanoInfoScanner**（源码在 `related_project/MP3InfoScanner2`，
C# / .NET Framework 4.8 WPF，纯自研标签解析，支持 MP3 / WAV / OGG / FLAC /
M4A / AAC）。

> ⚠ **历史版本（BASS）**：2026-11-25 之前的 v1 工具是 WinForms 实现，内嵌
> BASS / BASS.NET / BASS Tags（Un4seen Developments，闭源）。BASS **免费仅限
> 非商业用途**，商业分发需向 un4seen 购买授权；**仍包含 v1 exe 的旧 cdrom
> 镜像 / 旧全量固件**继续受该限制约束。v2 已改用纯 C# 实现、不含 BASS，
> 新镜像无此问题。v1 源码与许可原文见 git 历史（`related_project/MP3InfoScanner`
> 已在 2026-11 移除）。

它不属于固件，但"用户手边没有这个 exe"是实际痛点。cdrom 分区
（0x410000，1.9375MiB，2026-11-17 第七次分区重排时新增）正好用来放它：
固件不需要**读**这份数据做业务，只在用户点击时导出到 SD 卡。

命名沿用"CD-ROM"的托管形式，但**不绑定任何文件系统**——里面是一段带头的
裸二进制。查找一律按 label：

```c
esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                         ESP_PARTITION_SUBTYPE_ANY, "cdrom");
```

---

## 2. 镜像格式

小端、无对齐填充（`tools/pack_cdrom.py` 生成，`main/core/storage/cdrom_tool.c` 逐字节对应）：

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | magic | `"NPCD"`（NightPlayer CD-ROM） |
| 4 | 4 | crc32 | payload 的 CRC32（标准 zlib；**与 `esp_rom_crc32_le()` 同一个多项式/初值**） |
| 8 | 4 | file_len | payload 字节数 |
| 12 | N | payload | `NightPlayerNanoInfoScanner.exe` 原始字节（不压缩、不加密） |

头 12 字节。当前 exe 251,392 B → 镜像 251,404 B，分区还剩约 1.70MiB。

> CRC32 一致性：`zlib.crc32()` 与 ESP-IDF `esp_rom_crc32_le()` 都是
> IEEE 802.3 CRC-32（反射、多项式 0xEDB88320、初值/终值异或 0xFFFFFFFF）。
> `pack_cdrom.py` 里用标准测试向量 `crc32(b"123456789") == 0xCBF43926`
> 做了自检；真机日志会打印内置镜像的 crc32，可与脚本输出对照
> （2026-11-25 实测：`0x641CA06F`，两侧一致）。

---

## 3. 打包（改了 exe 才需要做）

```powershell
# 1) 编译 related_project/MP3InfoScanner2（Release）得到
#    NightPlayerNanoInfoScanner/bin/Release/net48/NightPlayerNanoInfoScanner.exe，
#    复制到 spiffs/
#    ⚠ exe 与 cdrom.bin 都**不入库**（根 .gitignore 的 *.exe / *.bin），需要时本地生成
# 2) 生成镜像（读 spiffs/NightPlayerNanoInfoScanner.exe → spiffs/cdrom.bin）
python tools/pack_cdrom.py

# 只校验现有镜像（格式 / 长度 / CRC / 是否超过分区）
python tools/pack_cdrom.py --verify
```

脚本会打印 payload 大小、CRC32、镜像大小，以及直接可用的刷写命令。
**换了 exe 就要重新生成 `spiffs/cdrom.bin` 并重刷 cdrom 分区**，否则固件里
内置的还是旧工具（SD 卡上的旧文件也会因为 CRC 不一致被判为「需要更新」）。

---

## 4. 刷写

`idfc flash` **只烧 app（factory）**，不包含 cdrom。两种方式：

```powershell
# A. 只刷 cdrom（换了 exe 后最常用）
& 'C:\Espressif\tools\python\v6.1\venv\Scripts\esptool.exe' --chip esp32s31 -p COM3 `
    --before default-reset --after hard-reset write-flash 0x410000 spiffs\cdrom.bin

# B. 整片全量固件（tools/make_full_firmware.py 会把 cdrom.bin 合并进 0x410000）
python tools/make_full_firmware.py -t release
esptool --chip esp32s31 -p COMx write-flash 0x0 dist\<项目名>_release_full.bin
```

> 分区表本身没变（cdrom 在 2026-11-17 第七次重排时就已存在），所以只换
> cdrom 内容时**不需要**重刷分区表，也不会影响 nvs / 字体 / `ota_0`（该区已不使用）。
> 📅 2026-11-24 表里世界二合一后，`ota_0` 里不再有里世界固件，整片区保持 0xFF。

---

## 5. 固件行为（设置 → 电脑版工具）

入口：设置根页面 **「关于」上方**（`settings_page_root.c`，
`settings_page_desktop_tool.c` 实现页面，`core/storage/cdrom_tool.c` 实现数据层）。

1. **点进页面 → 先检查**（每次进入都检查一次）：
   - 读 cdrom 头，校验 magic / 长度；
   - 检查 SD 卡根目录 `NightPlayerNanoInfoScanner.exe`：
     不存在 → `MISSING`；长度或 CRC32 不同 → `STALE`（旧版本/损坏）；
     一致 → `OK`；
   - 无卡 → `NO_SD`；cdrom 没烧/头非法 → `NO_DATA`。
2. **不存在 / 不一致** → 说明卡展示
   > SD 卡上还没有电脑版工具。可以将电脑版软件下载到 SD 卡上，以方便使用。

   并出现「下载软件」按钮。
3. **点下载** → 后台任务把 cdrom 里的镜像写到
   `/sdcard/NightPlayerNanoInfoScanner.exe.tmp`：
   - 边读边写边算 CRC32；
   - 写完比对长度 + CRC，再 `fsync`；
   - 删除旧文件 → `rename` 成正式文件名；
   - **读回再算一遍 CRC**（确认真正落盘的内容正确）；失败则删除该文件
     （避免下次误判为"已就绪"）。
   - 页面显示进度条（KB / KB + 百分比），完成后 Toast「已写入 SD 卡并完成校验」。

状态文案：`已是最新 / 未下载 / 需要更新 / 未插卡 / 固件未内置 / 失败`。

---

## 6. 内存与线程约束（改代码前必读）

- **读 cdrom 用 `esp_partition_read()`，不用 `esp_partition_mmap()`**：
  项目踩过 mmap 的坑（`DEFAULT_COVER_RGB565_INVESTIGATION.md` §7：只要存在
  flash mmap，之后每次 flash 操作都要关外部 cache，干扰 XIP-from-PSRAM 的
  `.text/.rodata`；font 分区已改成"拷进 PSRAM 后立刻 munmap"）。这里只是
  顺序读一遍 512KB，直读完全够用，也不留下任何 mmap 状态。
- **flash 读必须在内部栈**：`esp_partition_read()` 会短暂冻结外部 cache，
  此时 PSRAM 不可访问（IDF 有 `s_task_stack_is_sane_when_cache_frozen` 断言）。
  所以：
  - 检查/下载任务本身用 `task_create_psram_stack()`（PSRAM 栈，Core1，
    6KB，只做 SD 卡文件 I/O 与状态维护）；
  - 真正碰 flash 的那一步通过 `deep_worker_call()` 投递到 deep_worker
    （常驻内部 RAM 栈，12KB）执行；
  - 中转缓冲 4KB 用 `heap_caps_malloc(MALLOC_CAP_INTERNAL)`（不常驻），
    因为 cache 冻结期间只有内部 RAM 可访问。
- **PSRAM 任务里不能出现任何"关缓存"调用**（flash 擦写 / mmap / munmap）：
  本模块没有 flash 写操作。
- 页面用 200ms `lv_timer` 轮询模块状态/进度，**不在任务里碰 LVGL**；
  进入页面（可见性 false→true）时才发起检查。

---

## 7. 验证清单

- [x] 2026-11-25 换 v2 工具后重做：`python tools/pack_cdrom.py` 生成 251,404 B
      镜像（payload 251,392 B），读回校验通过；CRC32 = `0x641CA06F`。
- [x] 固件编译通过（debug，`idfc build`）。
- [x] 烧录 app（`idfc flash`）+ `esptool write-flash 0x410000 spiffs/cdrom.bin`；
      读回 251,404 B，SHA-256 与 `spiffs/cdrom.bin` 完全一致。
- [x] 烧录后正常开机（fps≈62，无异常日志）。
- [ ] **页面路径**：进入「设置 → 电脑版工具」，SD 卡无 exe 时应显示「未下载」→
      点「下载软件」→ 进度条走满 → Toast「已写入 SD 卡并完成校验」；
      电脑上核对文件大小/哈希与 `spiffs/NightPlayerNanoInfoScanner.exe` 一致。
- [ ] **旧文件识别**：SD 卡上放 v1 的 exe（537,088 B）时应判为「需要更新」，
      下载后替换为 v2。

---

## 8. 相关文件

| 文件 | 作用 |
|---|---|
| `partitions.csv` | `cdrom, data, 0x42, 0x410000, 0x1F0000`（含布局说明） |
| `main/core/storage/cdrom_tool.{h,c}` | 读头 / 检查 SD 卡文件 / 下载 + 校验（数据层） |
| `main/ui/settings/settings_page_desktop_tool.c` | 「电脑版工具」页（unity build 片段） |
| `main/ui/settings/settings_page_root.c` | 入口行（「关于」上方） |
| `tools/pack_cdrom.py` | exe → `spiffs/cdrom.bin`，格式自检（**exe 与镜像都不入库**） |
| `tools/make_full_firmware.py` | 全量固件合并 cdrom（`--no-cdrom` 可跳过） |
| `spiffs/cdrom.bin` | 本地生成的分区镜像（不入库）；`spiffs/NightPlayerNanoInfoScanner.exe` 同样不入库 |
| `related_project/MP3InfoScanner2` | 电脑版工具源码（v2 WPF / 纯 C#，无 BASS；v1 见 git 历史） |
