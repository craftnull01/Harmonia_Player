// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;

namespace NightPlayerInstaller.Core
{
    /// <summary>flash 参数（对应 flasher_args.json 里的 write_flash_args）。</summary>
    public sealed class FlashSettings
    {
        public string Mode = "dio";
        public string Freq = "80m";
        public string Size = "16MB";

        /// <summary>0 或 null 表示不显式传 --baud（USB-Serial/JTAG 下波特率无实际意义）。</summary>
        public int Baud;
    }

    /// <summary>一个刷写步骤 = 一个分区/一段数据（manifest 里的 steps[]）。</summary>
    public sealed class InstallStep
    {
        public string Id;
        public string Title;
        public long Offset;
        public long Size;
        public string FilePath;
        public string Sha256;

        /// <summary>true 表示这一步不是文件，而是写 size 字节的 0xFF（清空分区用）。</summary>
        public bool FillFF;

        /// <summary>步骤结束地址（不含）。</summary>
        public long End => Offset + Size;

        public string OffsetHex => "0x" + Offset.ToString("X", CultureInfo.InvariantCulture);

        /// <summary>
        /// 把 fill 步骤（清空 NVS 这类）落成 size 字节全 0xFF 的临时文件。
        /// 写 0xFF 与擦除等价（esptool 会先把扇区擦干净再写）。
        /// </summary>
        public static void MaterializeFills(IEnumerable<InstallStep> steps, ICollection<string> tempFiles)
        {
            var buffer = new byte[4096];
            for (int i = 0; i < buffer.Length; i++) buffer[i] = 0xFF;

            foreach (InstallStep step in steps.Where(s => s.FillFF && string.IsNullOrEmpty(s.FilePath)))
            {
                string path = Path.Combine(Path.GetTempPath(),
                    $"nightplayer_installer_ff_{step.Offset:x}_{step.Size}.bin");
                using (var stream = File.Create(path))
                {
                    long remaining = step.Size;
                    while (remaining > 0)
                    {
                        int chunk = (int)Math.Min(buffer.Length, remaining);
                        stream.Write(buffer, 0, chunk);
                        remaining -= chunk;
                    }
                }
                step.FilePath = path;
                tempFiles.Add(path);
            }
        }
    }

    /// <summary>
    /// 固件包：定位 firmware/manifest.json，校验文件与偏移，提供刷写步骤列表。
    /// 目录约定（与 tools/pack_installer.py 一致）：
    ///   包根\tools\NightPlayerInstaller.exe + esptool.exe
    ///   包根\firmware\manifest.json + 各分区 bin
    /// 也兼容 exe 与 firmware 同级、或直接传 --manifest。
    /// </summary>
    public sealed class FirmwarePackage
    {
        public string RootDir;
        public string FirmwareDir;
        public string ManifestPath;
        public string Product = "NightPlayer";
        public string Version = "";
        public string BuildType = "";
        public string BuiltAt = "";
        public string Chip = "esp32s31";
        public FlashSettings Flash = new FlashSettings();
        public string EsptoolRelativePath = "esptool.exe";
        public string EsptoolMinVersion = "5.0";

        /// <summary>
        /// manifest 的 installer 段（安装器品牌配置：窗口标题、设备名、文案、图标/图片路径）。
        /// 由打包脚本从 related_project/NightPlayerInstaller/NightPlayerInstaller/branding.json 写入；
        /// 也可以事后手改，把同一个安装器改成别的项目的安装器。
        /// </summary>
        public Dictionary<string, object> InstallerConfig;
        public readonly List<InstallStep> Steps = new List<InstallStep>();
        public readonly List<InstallStep> FactoryResetSteps = new List<InstallStep>();

        public long TotalBytes => Steps.Sum(s => s.Size);

        public string DisplayVersion
        {
            get
            {
                if (string.IsNullOrEmpty(BuildType)) return Version;
                return $"{Version}（{BuildType}）";
            }
        }

        /// <summary>
        /// 在常见位置寻找 firmware 目录下的 manifest。找不到时 error 里给出已搜索的路径，
        /// 便于提示用户「请先解压整个压缩包」。
        /// </summary>
        public static FirmwarePackage Locate(string explicitManifest, out string error)
        {
            error = null;
            if (!string.IsNullOrEmpty(explicitManifest))
            {
                if (!File.Exists(explicitManifest))
                {
                    error = $"指定的 manifest 不存在：{explicitManifest}";
                    return null;
                }
                return Load(explicitManifest, out error);
            }

            string baseDir = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\');
            var candidates = new List<string>
            {
                Path.Combine(baseDir, "firmware"),
                Path.Combine(baseDir, "..", "firmware"),
                Path.Combine(baseDir, "..", "..", "firmware"),
                baseDir,
            };

            var searched = new List<string>();
            foreach (string dir in candidates)
            {
                string full = Path.GetFullPath(dir);
                searched.Add(full);
                foreach (string name in new[] { "manifest.json", "firmware.json" })
                {
                    string path = Path.Combine(full, name);
                    if (File.Exists(path))
                    {
                        var pkg = Load(path, out error);
                        if (pkg != null) return pkg;
                        return null;
                    }
                }
            }

            error = "未找到固件数据（firmware\\manifest.json）。已查找：\n  " + string.Join("\n  ", searched);
            return null;
        }

        public static FirmwarePackage Load(string manifestPath, out string error)
        {
            error = null;
            try
            {
                string json = File.ReadAllText(manifestPath, Encoding.UTF8);
                var root = JsonParser.Parse(json) as Dictionary<string, object>;
                if (root == null)
                {
                    error = "manifest.json 不是合法的 JSON 对象";
                    return null;
                }

                var pkg = new FirmwarePackage
                {
                    ManifestPath = Path.GetFullPath(manifestPath),
                    FirmwareDir = Path.GetDirectoryName(Path.GetFullPath(manifestPath)),
                };
                pkg.RootDir = Path.GetDirectoryName(pkg.FirmwareDir);

                int schema = (int)Json.Number(root, "schema", 1);
                if (schema > 1)
                {
                    // 向前兼容：字段只增不减时继续读，缺字段才报错
                    error = $"manifest schema={schema} 比本工具支持的版本（1）更新，请更新安装器";
                    return null;
                }

                pkg.Product = Json.Str(root, "product", pkg.Product);
                pkg.Version = Json.Str(root, "version", "");
                pkg.BuildType = Json.Str(root, "build_type", "");
                pkg.BuiltAt = Json.Str(root, "built_at", "");
                pkg.Chip = Json.Str(root, "chip", "");
                if (string.IsNullOrEmpty(pkg.Chip))
                {
                    error = "manifest 缺少 chip 字段";
                    return null;
                }

                var flash = Json.Map(root, "flash");
                if (flash != null)
                {
                    pkg.Flash.Mode = Json.Str(flash, "mode", pkg.Flash.Mode);
                    pkg.Flash.Freq = Json.Str(flash, "freq", pkg.Flash.Freq);
                    pkg.Flash.Size = Json.Str(flash, "size", pkg.Flash.Size);
                    pkg.Flash.Baud = (int)Json.Number(flash, "baud", 0);
                }

                var esptool = Json.Map(root, "esptool");
                if (esptool != null)
                {
                    pkg.EsptoolRelativePath = Json.Str(esptool, "path", pkg.EsptoolRelativePath);
                    pkg.EsptoolMinVersion = Json.Str(esptool, "min_version", pkg.EsptoolMinVersion);
                }

                pkg.ReadSteps(Json.List(root, "steps"), pkg.Steps, false, out error);
                if (error != null) return null;
                if (pkg.Steps.Count == 0)
                {
                    error = "manifest 里 steps 为空";
                    return null;
                }

                // 品牌配置：可选（老包没有这一段，安装器用编进 exe 的 branding.json）
                pkg.InstallerConfig = Json.Map(root, "installer");

                var factoryReset = Json.Map(root, "factory_reset");
                if (factoryReset != null)
                {
                    pkg.ReadSteps(Json.List(factoryReset, "steps"), pkg.FactoryResetSteps, true, out error);
                    if (error != null) return null;
                }

                if (!pkg.Validate(out error)) return null;
                return pkg;
            }
            catch (Exception ex)
            {
                error = "读取 manifest 失败：" + ex.Message;
                return null;
            }
        }

        private void ReadSteps(List<object> raw, List<InstallStep> target, bool isFactoryReset, out string error)
        {
            error = null;
            if (raw == null) return;
            int index = 0;
            foreach (var item in raw)
            {
                index++;
                var map = item as Dictionary<string, object>;
                if (map == null)
                {
                    error = $"steps[{index}] 不是对象";
                    return;
                }

                var step = new InstallStep
                {
                    Id = Json.Str(map, "id", "step" + index),
                    Title = Json.Str(map, "title", Json.Str(map, "id", "步骤 " + index)),
                    Offset = Json.Offset(map, "offset"),
                    Size = Json.Number(map, "size", 0),
                };

                string fill = Json.Str(map, "fill", "");
                if (!string.IsNullOrEmpty(fill))
                {
                    if (!string.Equals(fill, "0xFF", StringComparison.OrdinalIgnoreCase) &&
                        !string.Equals(fill, "FF", StringComparison.OrdinalIgnoreCase))
                    {
                        error = $"步骤 {step.Id} 的 fill 只支持 0xFF";
                        return;
                    }
                    step.FillFF = true;
                }
                else
                {
                    string rel = Json.Str(map, "file", "");
                    if (string.IsNullOrEmpty(rel))
                    {
                        error = $"步骤 {step.Id} 既没有 file 也没有 fill";
                        return;
                    }
                    step.FilePath = Path.GetFullPath(Path.Combine(FirmwareDir, rel));
                    step.Sha256 = Json.Str(map, "sha256", "").ToLowerInvariant();
                }

                if (step.Size <= 0 && step.FilePath != null && File.Exists(step.FilePath))
                {
                    step.Size = new FileInfo(step.FilePath).Length;
                }
                target.Add(step);
            }

            // 工厂复位步骤按地址排序，保证先清 nvs 再写固件也没问题（地址天然在低处）
            if (isFactoryReset) target.Sort((a, b) => a.Offset.CompareTo(b.Offset));
        }

        /// <summary>校验文件存在/大小/哈希，以及步骤之间不重叠。</summary>
        public bool Validate(out string error)
        {
            error = null;
            foreach (var step in Steps.Concat(FactoryResetSteps))
            {
                if (step.Offset < 0 || step.Size <= 0)
                {
                    error = $"步骤 {step.Id} 的 offset/size 不合法（offset={step.Offset} size={step.Size}）";
                    return false;
                }
                if (step.FillFF) continue;
                if (!File.Exists(step.FilePath))
                {
                    error = $"缺少固件文件：{step.FilePath}";
                    return false;
                }
                long actual = new FileInfo(step.FilePath).Length;
                if (actual != step.Size)
                {
                    error = $"文件大小与 manifest 不符：{Path.GetFileName(step.FilePath)} 实际 {actual}，manifest 写 {step.Size}";
                    return false;
                }
                if (!string.IsNullOrEmpty(step.Sha256))
                {
                    string hash = Sha256OfFile(step.FilePath);
                    if (!string.Equals(hash, step.Sha256, StringComparison.OrdinalIgnoreCase))
                    {
                        error = $"文件校验失败（sha256 不符）：{Path.GetFileName(step.FilePath)}";
                        return false;
                    }
                }
            }

            // 偏移重叠检查（只查实际写入的步骤）
            var ordered = Steps.OrderBy(s => s.Offset).ToList();
            for (int i = 1; i < ordered.Count; i++)
            {
                if (ordered[i].Offset < ordered[i - 1].End)
                {
                    error = $"步骤 {ordered[i - 1].Id} 与 {ordered[i].Id} 的刷写区间重叠";
                    return false;
                }
            }

            return true;
        }

        public static string Sha256OfFile(string path)
        {
            using (var sha = SHA256.Create())
            using (var stream = File.OpenRead(path))
            {
                byte[] hash = sha.ComputeHash(stream);
                var sb = new StringBuilder(hash.Length * 2);
                foreach (byte b in hash) sb.Append(b.ToString("x2", CultureInfo.InvariantCulture));
                return sb.ToString();
            }
        }
    }
}
