// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace NightPlayerInstaller.Core
{
    /// <summary>
    /// 无界面自检（--selftest）：定位/校验固件包，再用模拟会话跑一遍「探测 + 刷写」，
    /// 检查进度是否推进到 100%。退出码 0 表示通过。开发期回归用，不影响正式运行。
    /// </summary>
    public static class SelfTest
    {
        public static int Run(CommandLineOptions options)
        {
            ConsoleIo.Attach();
            var output = new StringBuilder();
            bool ok = RunCore(options, output);

            // WinExe 从命令行启动时不一定有可写的控制台（尤其带重定向时），
            // 所以固定再写一份日志文件，便于脚本/自动化读取。
            string logPath = Path.Combine(Path.GetTempPath(), "NightPlayerInstaller_selftest.log");
            try
            {
                File.WriteAllText(logPath, output.ToString(), new UTF8Encoding(false));
                output.AppendLine("（自检日志：" + logPath + "）");
            }
            catch
            {
                // 日志写不进去也不影响退出码
            }

            Console.Write(output.ToString());
            Console.Out.Flush();
            return ok ? 0 : 1;
        }

        private static bool RunCore(CommandLineOptions options, StringBuilder output)
        {
            int failures = 0;
            void Check(bool condition, string what, string detail = "")
            {
                output.AppendLine((condition ? "[PASS] " : "[FAIL] ") + what + (string.IsNullOrEmpty(detail) ? "" : "  → " + detail));
                if (!condition) failures++;
            }

            var sw = Stopwatch.StartNew();
            output.AppendLine("NightPlayerInstaller 自检");
            output.AppendLine("------------------------------------------------------------");

            // 1) 固件包
            FirmwarePackage package = FirmwarePackage.Locate(options.ManifestPath, out string error);
            if (package == null && string.IsNullOrEmpty(options.ManifestPath))
            {
                output.AppendLine("[INFO] 没找到真实固件包，改用临时生成的假包做自检。");
                package = BuildSyntheticPackage(out error);
            }
            Check(package != null, "固件包定位与解析", error ?? "");
            if (package == null) return false;

            output.AppendLine($"  产品      : {package.Product}");
            output.AppendLine($"  版本      : {package.DisplayVersion}");
            output.AppendLine($"  芯片      : {package.Chip}");
            output.AppendLine($"  刷写参数  : mode={package.Flash.Mode} freq={package.Flash.Freq} size={package.Flash.Size}");
            output.AppendLine($"  步骤      : {package.Steps.Count} 段，共 {package.TotalBytes} 字节");
            foreach (InstallStep step in package.Steps)
            {
                output.AppendLine($"    {step.OffsetHex,-10} {step.Size,10}  {step.Title}  ({Path.GetFileName(step.FilePath ?? "<fill 0xFF>")})");
            }
            foreach (InstallStep step in package.FactoryResetSteps)
            {
                output.AppendLine($"    [恢复出厂] {step.OffsetHex,-10} {step.Size,10}  {step.Title}");
            }

            Check(package.Validate(out error), "固件文件大小/哈希校验", error ?? "");

            // 2) 品牌配置与图标素材（默认来自嵌入的 branding.json，可被 manifest 的 installer 段覆盖）
            InstallerBranding brand = InstallerBranding.Load(package);
            output.AppendLine($"  目标设备  : {brand.TargetDeviceName}");
            output.AppendLine($"  窗口标题  : {brand.Expand(brand.WindowTitle)}");
            Check(!string.IsNullOrEmpty(brand.TargetDeviceName), "品牌配置：目标设备名非空");
            Check(brand.Expand(brand.AckDevice).Contains(brand.TargetDeviceName),
                "品牌配置：设备确认文案里带设备名", brand.Expand(brand.AckDevice));
            Check(brand.Expand(brand.ConnectionGuide).Contains(brand.TargetDeviceName),
                "品牌配置：连接指引里带设备名");
            System.Windows.Media.ImageSource banner = AssetLoader.Load(brand.BannerImage, null);
            Check(banner != null, "品牌图素材可加载", banner == null ? AssetLoader.LastError : brand.BannerImage);
            System.Windows.Media.ImageSource guide = AssetLoader.Load(brand.ConnectionGuideImage, null);
            Check(guide != null, "连接示意图可加载", guide == null ? AssetLoader.LastError : brand.ConnectionGuideImage);
            System.Windows.Media.ImageSource icon = AssetLoader.Load(brand.Icon, null);
            Check(icon != null, "窗口/exe 图标可加载", icon == null ? AssetLoader.LastError : brand.Icon);
            if (icon != null)
            {
                output.AppendLine($"  图标      : {icon.Width}x{icon.Height}");
            }

            // 2) esptool（沙箱/无包环境里可能跑不起来，只做提示，不算失败项）
            var runner = new EsptoolRunner(options.EsptoolPath);
            bool located = runner.Locate(package, out error);
            if (located)
            {
                output.AppendLine($"  esptool   : {runner.ExePath}（{runner.Source}）");
                try
                {
                    Version version = runner.ReadVersionAsync(CancellationToken.None).GetAwaiter().GetResult();
                    if (version == null)
                    {
                        output.AppendLine("[WARN] esptool 版本读不出来（进程可能被拦截或没有输出）");
                    }
                    else
                    {
                        Check(version.Major >= 5, "esptool 版本 ≥ 5（ESP32-S31 需要 5.6+）", version.ToString());
                    }
                }
                catch (Exception ex)
                {
                    output.AppendLine("[WARN] esptool 不能执行：" + ex.Message);
                }
            }
            else
            {
                output.AppendLine("[WARN] 未定位到 esptool.exe（模拟模式不需要）：" + (error ?? ""));
            }

            // 3) 模拟刷写全流程
            var session = new SimulatedDeviceSession(package);
            int progressEvents = 0;
            double maxPercent = 0;
            string lastStep = "";
            session.LogLine += line => output.AppendLine("    | " + line);
            session.ProgressChanged += p =>
            {
                progressEvents++;
                maxPercent = Math.Max(maxPercent, p.Percent);
                lastStep = $"{p.StepIndex}/{p.StepCount} {p.StepTitle}";
            };

            ProbeOutcome probe = session.ProbeAsync("COM99", CancellationToken.None).GetAwaiter().GetResult();
            Check(probe.Ok, "模拟探测返回 ESP32-S31", probe.Error);

            var steps = new List<InstallStep>(package.Steps);
            if (package.FactoryResetSteps.Count > 0)
            {
                steps.AddRange(package.FactoryResetSteps);
            }
            FlashOutcome flash = session.FlashAsync("COM99", steps, CancellationToken.None).GetAwaiter().GetResult();
            Check(flash.Ok, "模拟刷写完成", flash.Error);
            Check(progressEvents > 10, "进度事件足够多", progressEvents.ToString());
            Check(maxPercent >= 99.9, "进度推进到 100%", maxPercent.ToString("F1") + "%");
            Check(flash.VerifiedCount == steps.Count, "每段都过了校验（Hash of data verified）",
                $"{flash.VerifiedCount}/{steps.Count}");

            // 4) 命令行拼装
            var tempFiles = new System.Collections.Generic.List<string>();
            InstallStep.MaterializeFills(steps, tempFiles);
            string commandLine = EsptoolRunner.BuildCommandLine(
                runner.BuildWriteFlashArgs(package, "COM11", steps));
            output.AppendLine("  esptool 命令行：");
            output.AppendLine("    " + commandLine);
            Check(commandLine.Contains("write-flash") || commandLine.Contains("write_flash"), "命令行含 write-flash");
            Check(!commandLine.Contains("\"\""), "命令行里没有空的文件名参数");
            foreach (string temp in tempFiles)
            {
                try { File.Delete(temp); } catch { /* 忽略 */ }
            }

            output.AppendLine("------------------------------------------------------------");
            output.AppendLine($"耗时 {sw.ElapsedMilliseconds} ms，失败项 {failures} 个");
            output.AppendLine(failures == 0 ? "SELFTEST OK" : "SELFTEST FAILED");
            return failures == 0;
        }

        /// <summary>没有真实固件包时生成一个 2 段的小假包，返回 manifest 路径（自检/截图共用）。</summary>
        public static string CreateSyntheticPackage()
        {
            BuildSyntheticPackage(out string error);
            if (error != null) throw new InvalidOperationException(error);
            return Path.Combine(Path.GetTempPath(), "NightPlayerInstaller_selftest", "firmware", "manifest.json");
        }

        /// <summary>没有真实固件包时生成一个 2 段的小假包，保证自检随时可跑。</summary>
        private static FirmwarePackage BuildSyntheticPackage(out string error)
        {
            error = null;
            try
            {
                string root = Path.Combine(Path.GetTempPath(), "NightPlayerInstaller_selftest");
                string firmware = Path.Combine(root, "firmware");
                Directory.CreateDirectory(firmware);

                byte[] blob1 = new byte[0x1000];
                byte[] blob2 = new byte[0x4000];
                new Random(1).NextBytes(blob1);
                new Random(2).NextBytes(blob2);
                File.WriteAllBytes(Path.Combine(firmware, "bootloader.bin"), blob1);
                File.WriteAllBytes(Path.Combine(firmware, "app.bin"), blob2);

                string manifest = @"{
  ""schema"": 1,
  ""product"": ""NightPlayer"",
  ""version"": ""selftest"",
  ""build_type"": ""debug"",
  ""chip"": ""esp32s31"",
  ""flash"": { ""mode"": ""dio"", ""freq"": ""80m"", ""size"": ""16MB"" },
  ""esptool"": { ""path"": ""esptool.exe"", ""min_version"": ""5.6"" },
  ""steps"": [
    { ""id"": ""bootloader"", ""title"": ""bootloader"", ""offset"": ""0x2000"", ""file"": ""bootloader.bin"", ""size"": 4096 },
    { ""id"": ""factory"", ""title"": ""主固件"", ""offset"": ""0x10000"", ""file"": ""app.bin"", ""size"": 16384 }
  ],
  ""factory_reset"": {
    ""steps"": [ { ""id"": ""nvs"", ""title"": ""NVS 分区（清空设置）"", ""offset"": ""0x9000"", ""size"": 24576, ""fill"": ""0xFF"" } ]
  }
}";
                string path = Path.Combine(firmware, "manifest.json");
                File.WriteAllText(path, manifest, new UTF8Encoding(false));
                return FirmwarePackage.Load(path, out error);
            }
            catch (Exception ex)
            {
                error = "生成临时固件包失败：" + ex.Message;
                return null;
            }
        }
    }
}
