// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;

namespace NightPlayerInstaller.Core
{
    /// <summary>
    /// 开发者诊断模式：
    ///   --probe COMx   对指定串口跑一次真实探测（与界面走同一条 RealDeviceSession 路径）
    ///   --flash COMx   无界面刷写（与界面同一个会话实现），退出码表示成败
    /// 结果同时写进 %TEMP% 下的日志文件，方便贴给开发者看。
    /// </summary>
    public static class Diagnostics
    {
        /// <summary>列出串口（--ports）：等待页识别不到播放器时，先看这里能不能枚举到 COM 口。</summary>
        public static int ListPorts()
        {
            ConsoleIo.Attach();
            var sb = new StringBuilder();
            sb.AppendLine("NightPlayerInstaller 串口枚举（与等待页共用 SerialPorts.List）");
            sb.AppendLine("------------------------------------------------------------");
            var ports = SerialPorts.List();
            if (ports.Count == 0)
            {
                sb.AppendLine("（没有枚举到任何串口：WMI 被限制且注册表里也没有 COM 口）");
            }
            foreach (PortEntry port in ports)
            {
                sb.AppendLine($"  {port.Port,-8} {(port.IsEspressif ? "[ESP32]" : "       ")} " +
                              $"VID={port.Vid ?? "-"} PID={port.Pid ?? "-"}  {port.Name}");
                if (!string.IsNullOrEmpty(port.DeviceId)) sb.AppendLine("           " + port.DeviceId);
            }
            WriteLog("NightPlayerInstaller_ports.log", sb);
            return 0;
        }

        public static int Probe(string manifestPath, string esptoolPath, string port)
        {            ConsoleIo.Attach();
            var sb = new StringBuilder();
            int exitCode = 1;
            try
            {
                sb.AppendLine($"NightPlayerInstaller 设备诊断  port={port}");
                sb.AppendLine("------------------------------------------------------------");

                FirmwarePackage package = FirmwarePackage.Locate(manifestPath, out string error);
                var probePackage = package ?? new FirmwarePackage { Chip = "esp32s31" };
                if (package == null)
                {
                    sb.AppendLine("[WARN] 没找到固件包，芯片按默认 esp32s31 探测：" + (error ?? ""));
                }
                else
                {
                    sb.AppendLine($"固件包：{package.ManifestPath}");
                    sb.AppendLine($"版本  ：{package.DisplayVersion}");
                }

                var runner = new EsptoolRunner(esptoolPath);
                if (!runner.Locate(package, out error))
                {
                    sb.AppendLine("[FAIL] 找不到 esptool.exe：" + (error ?? ""));
                    return 2;
                }
                sb.AppendLine($"esptool：{runner.ExePath}（{runner.Source}）");
                Version version = runner.ReadVersionAsync(CancellationToken.None).GetAwaiter().GetResult();
                sb.AppendLine($"版本  ：{version?.ToString() ?? "读不出来"}");
                sb.AppendLine("------------------------------------------------------------");

                var session = new RealDeviceSession(probePackage, runner);
                session.LogLine += line => sb.AppendLine("  | " + line);
                session.StatusChanged += text => sb.AppendLine("  » " + text);

                ProbeOutcome outcome = session.ProbeAsync(port, CancellationToken.None).GetAwaiter().GetResult();
                sb.AppendLine("------------------------------------------------------------");
                if (outcome.Ok)
                {
                    sb.AppendLine("[OK] " + outcome.ChipDescription);
                    exitCode = 0;
                }
                else
                {
                    sb.AppendLine("[FAIL] " + outcome.Error);
                    if (!string.IsNullOrEmpty(outcome.Hint)) sb.AppendLine("       提示：" + outcome.Hint);
                    exitCode = 3;
                }
            }
            catch (Exception ex)
            {
                sb.AppendLine("[FAIL] 诊断异常：" + ex);
                exitCode = 4;
            }
            finally
            {
                WriteLog("NightPlayerInstaller_probe.log", sb);
            }

            return exitCode;
        }

        /// <summary>
        /// 无界面刷写（--flash COMx [--erase-nvs]）：走与界面完全相同的 RealDeviceSession，
        /// 只是把日志写到文件、退出码表示成败。用于开发期回归/排障，也方便脚本化测试。
        /// </summary>
        public static int Flash(string manifestPath, string esptoolPath, string port, bool eraseNvs)
        {
            ConsoleIo.Attach();
            var sb = new StringBuilder();
            int exitCode = 1;
            try
            {
                sb.AppendLine($"NightPlayerInstaller 无界面刷写  port={port}  eraseNvs={eraseNvs}");
                sb.AppendLine("------------------------------------------------------------");

                FirmwarePackage package = FirmwarePackage.Locate(manifestPath, out string error);
                if (package == null)
                {
                    sb.AppendLine("[FAIL] 固件包不可用：" + (error ?? ""));
                    return 2;
                }
                sb.AppendLine($"固件包：{package.ManifestPath}");
                sb.AppendLine($"版本  ：{package.DisplayVersion}  芯片：{package.Chip}");
                if (!package.Validate(out error))
                {
                    sb.AppendLine("[FAIL] 固件文件校验失败：" + error);
                    return 2;
                }

                var runner = new EsptoolRunner(esptoolPath);
                if (!runner.Locate(package, out error))
                {
                    sb.AppendLine("[FAIL] 找不到 esptool.exe：" + (error ?? ""));
                    return 2;
                }
                sb.AppendLine($"esptool：{runner.ExePath}（{runner.Source}）");
                Version version = runner.ReadVersionAsync(CancellationToken.None).GetAwaiter().GetResult();
                sb.AppendLine($"版本  ：{version?.ToString() ?? "读不出来"}");

                var session = new RealDeviceSession(package, runner);
                session.LogLine += line => sb.AppendLine("  | " + line);
                session.StatusChanged += text => sb.AppendLine("  » " + text);

                int lastStep = -1;
                int lastPercent = -1;
                session.ProgressChanged += p =>
                {
                    int percent = (int)Math.Round(p.Percent);
                    if (p.StepIndex != lastStep || percent - lastPercent >= 5 || percent == 100)
                    {
                        lastStep = p.StepIndex;
                        lastPercent = percent;
                        sb.AppendLine($"  [{p.StepIndex}/{p.StepCount}] {p.StepTitle}  {p.Percent:F1}%  (0x{p.Address:X})");
                    }
                };

                sb.AppendLine("------------------------------------------------------------");
                ProbeOutcome probe = session.ProbeAsync(port, CancellationToken.None).GetAwaiter().GetResult();
                if (!probe.Ok)
                {
                    sb.AppendLine("[FAIL] 探测失败：" + probe.Error);
                    if (!string.IsNullOrEmpty(probe.Hint)) sb.AppendLine("        提示：" + probe.Hint);
                    return 3;
                }
                sb.AppendLine("探测成功：" + probe.ChipDescription);

                var steps = new System.Collections.Generic.List<InstallStep>(package.Steps);
                if (eraseNvs) steps.AddRange(package.FactoryResetSteps);
                long total = steps.Sum(s => s.Size);
                sb.AppendLine($"开始刷写：{steps.Count} 段，共 {total} 字节");
                sb.AppendLine("------------------------------------------------------------");

                FlashOutcome flash = session.FlashAsync(port, steps, CancellationToken.None).GetAwaiter().GetResult();
                session.Cleanup();

                sb.AppendLine("------------------------------------------------------------");
                if (!flash.Ok)
                {
                    sb.AppendLine("[FAIL] 刷写失败：" + flash.Error);
                    if (!string.IsNullOrEmpty(flash.Hint)) sb.AppendLine("        提示：" + flash.Hint);
                    return 4;
                }
                sb.AppendLine($"[OK] 刷写完成，校验通过 {flash.VerifiedCount}/{steps.Count} 段");
                exitCode = 0;
            }
            catch (Exception ex)
            {
                sb.AppendLine("[FAIL] 异常：" + ex);
                exitCode = 5;
            }
            finally
            {
                WriteLog("NightPlayerInstaller_flash.log", sb);
            }

            return exitCode;
        }

        private static void WriteLog(string fileName, StringBuilder sb)
        {
            string logPath = Path.Combine(Path.GetTempPath(), fileName);
            try { File.WriteAllText(logPath, sb.ToString(), new UTF8Encoding(false)); } catch { }
            sb.AppendLine("（日志：" + logPath + "）");
            Console.Write(sb.ToString());
            Console.Out.Flush();
        }
    }
}
