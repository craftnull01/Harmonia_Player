// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;

namespace NightPlayerInstaller.Core
{
    /// <summary>刷写进度快照。</summary>
    public sealed class InstallProgress
    {
        public int StepIndex;        // 1 基
        public int StepCount;
        public string StepTitle = "";
        public double Percent;       // 0~100（整包口径）
        public long Address;         // 当前写入的 flash 地址
    }

    /// <summary>探测结果。</summary>
    public sealed class ProbeOutcome
    {
        public bool Ok;
        public string ChipDescription = "";
        public string Error = "";
        public string Hint = "";
    }

    /// <summary>刷写结果。</summary>
    public sealed class FlashOutcome
    {
        public bool Ok;
        public bool Canceled;
        public string Error = "";
        public string Hint = "";
        public int VerifiedCount;
    }

    /// <summary>设备会话：真机（esptool）或模拟器，VM 只依赖这个接口。</summary>
    public interface IDeviceSession
    {
        event Action<string> LogLine;
        event Action<InstallProgress> ProgressChanged;
        event Action<string> StatusChanged;

        Task<ProbeOutcome> ProbeAsync(string port, CancellationToken ct);
        Task<FlashOutcome> FlashAsync(string port, IList<InstallStep> steps, CancellationToken ct);
        void Cleanup();
    }

    /// <summary>
    /// 真机会话：调用 esptool.exe 完成探测与刷写，并把输出翻译成「步骤 + 进度 + 日志」。
    /// </summary>
    public sealed class RealDeviceSession : IDeviceSession
    {
        // esptool 5.6 起探测输出是 "Chip type: ESP32-S31 (revision v0.0)"，
        // 老版本是 "Chip is ESP32-S31 (revision v0.0)"，两种都要认。
        private static readonly Regex ChipLine = new Regex(@"^\s*(?:Chip type:|Chip is)\s*(.+?)\s*$", RegexOptions.Compiled);
        private static readonly Regex WritingAt = new Regex(@"Writing at (0x[0-9A-Fa-f]+)", RegexOptions.Compiled);
        private static readonly Regex EraseFrom = new Regex(@"Flash will be erased from (0x[0-9A-Fa-f]+)", RegexOptions.Compiled);
        private static readonly Regex WroteBytes = new Regex(@"Wrote (\d+) bytes", RegexOptions.Compiled);

        private readonly FirmwarePackage _package;
        private readonly EsptoolRunner _runner;
        private readonly InstallerBranding _brand;
        private readonly List<string> _tempFiles = new List<string>();

        public event Action<string> LogLine;
        public event Action<InstallProgress> ProgressChanged;
        public event Action<string> StatusChanged;

        public RealDeviceSession(FirmwarePackage package, EsptoolRunner runner, InstallerBranding branding = null)
        {
            _package = package;
            _runner = runner;
            // 错误提示里的「目标设备/产品名」都取自品牌配置，换项目时不用改代码
            _brand = branding ?? InstallerBranding.Load(package);
        }

        public async Task<ProbeOutcome> ProbeAsync(string port, CancellationToken ct)
        {
            StatusChanged?.Invoke("正在读取芯片信息…（设备会重启一次）");
            var args = _runner.BuildProbeArgs(_package, port);
            EsptoolResult result = await _runner.RunAsync(args, line => EmitLog(line), ct).ConfigureAwait(false);

            string chip = result.Lines.Select(l => ChipLine.Match(l)).Where(m => m.Success)
                .Select(m => m.Groups[1].Value).FirstOrDefault() ?? "";
            if (string.IsNullOrEmpty(chip))
            {
                // 兜底：v5.6 的 "Connected to ESP32-S31 on COM11:" 里也有型号
                var connected = new Regex(@"Connected to (\S+) on").Match(result.AllText);
                if (connected.Success) chip = connected.Groups[1].Value;
            }

            var outcome = new ProbeOutcome { ChipDescription = chip };
            if (result.Canceled)
            {
                outcome.Error = "已取消";
                return outcome;
            }
            if (result.ExitCode != 0)
            {
                TranslateError(result, outcome);
                return outcome;
            }

            bool isS31 = chip.IndexOf("ESP32-S31", StringComparison.OrdinalIgnoreCase) >= 0 ||
                         chip.IndexOf("ESP32S31", StringComparison.OrdinalIgnoreCase) >= 0;
            if (string.IsNullOrEmpty(chip))
            {
                outcome.Error = "无法确认芯片型号（esptool 没有返回 Chip is ...）";
                outcome.Hint = $"请确认固件包里的 esptool 版本支持 {_brand.Chip}（需要 5.6 或更高）。";
                return outcome;
            }
            if (!isS31)
            {
                outcome.Error = $"检测到的芯片是 {chip}，不是 {_brand.Chip}。";
                outcome.Hint = _brand.Expand(
                    "{product} 固件只能刷进 {device}（{chip}），请不要刷到其它设备上。");
                return outcome;
            }

            outcome.Ok = true;
            return outcome;
        }

        public async Task<FlashOutcome> FlashAsync(string port, IList<InstallStep> steps, CancellationToken ct)
        {
            var outcome = new FlashOutcome();
            List<InstallStep> ordered = steps.OrderBy(s => s.Offset).ToList();

            // 「清空 NVS」这类步骤没有源文件：现场生成一个 size 字节全 0xFF 的临时文件，
            // 写进 flash 与擦除等价（eraser 已把扇区擦成 0xFF）。
            InstallStep.MaterializeFills(ordered, _tempFiles);

            long totalBytes = ordered.Sum(s => s.Size);
            long bytesBefore = 0;
            int currentIndex = -1;
            long currentStepBase = 0;

            StatusChanged?.Invoke("正在写入固件…");

            var args = _runner.BuildWriteFlashArgs(_package, port, ordered);
            EsptoolResult result = await _runner.RunAsync(args, line =>
            {
                if (string.IsNullOrWhiteSpace(line)) return;

                // 进度行：只更新地址，不写进日志（日志里用一行临时行显示当前地址）
                Match writing = WritingAt.Match(line);
                if (writing.Success)
                {
                    long address = ParseHex(writing.Groups[1].Value);
                    ReportProgress(ordered, address, totalBytes, ref bytesBefore, ref currentIndex, ref currentStepBase);
                    return;
                }

                // 新一段开始（每个文件一次 erase）
                Match erase = EraseFrom.Match(line);
                if (erase.Success)
                {
                    long start = ParseHex(erase.Groups[1].Value);
                    int index = FindStepIndex(ordered, start);
                    if (index >= 0 && index != currentIndex)
                    {
                        currentIndex = index;
                        currentStepBase = ordered[index].Offset;
                        bytesBefore = ordered.Take(index).Sum(s => s.Size);
                    }
                    EmitLog(line.Trim());
                    ReportProgressAt(ordered, currentIndex, currentStepBase, totalBytes, bytesBefore);
                    return;
                }

                if (line.StartsWith("Writing at", StringComparison.OrdinalIgnoreCase)) return;

                // 「Writing 'C:\...\xxx.bin' at 0x...」这行只是回显文件名，路径很长且信息重复
                // （步骤名/地址在进度行与进度条里都有），日志里不显示
                if (line.StartsWith("Writing '", StringComparison.OrdinalIgnoreCase))
                {
                    return;
                }

                // 某一段写完：把这一段补满到 100%（esptool 的最后几次进度更新可能还没发出）
                Match wrote = WroteBytes.Match(line);
                if (wrote.Success)
                {
                    if (currentIndex >= 0 && currentIndex < ordered.Count)
                    {
                        InstallStep finished = ordered[currentIndex];
                        ProgressChanged?.Invoke(new InstallProgress
                        {
                            StepIndex = currentIndex + 1,
                            StepCount = ordered.Count,
                            StepTitle = finished.Title,
                            Percent = Math.Min(100, (bytesBefore + finished.Size) * 100.0 / Math.Max(1, totalBytes)),
                            Address = finished.End,
                        });
                    }
                }

                EmitLog(line.Trim());

                if (line.IndexOf("Hash of data verified", StringComparison.OrdinalIgnoreCase) >= 0)
                {
                    outcome.VerifiedCount++;
                }
            }, ct).ConfigureAwait(false);

            outcome.Canceled = result.Canceled;
            if (result.Canceled)
            {
                outcome.Error = "已取消";
                return outcome;
            }
            if (result.ExitCode != 0)
            {
                ProbeOutcome dummy = new ProbeOutcome();
                TranslateError(result, dummy);
                outcome.Error = dummy.Error;
                outcome.Hint = dummy.Hint;
                return outcome;
            }

            // 进度条补到 100%（最后一段写完时可能只到 99.x）
            if (ordered.Count > 0)
            {
                ProgressChanged?.Invoke(new InstallProgress
                {
                    StepIndex = ordered.Count,
                    StepCount = ordered.Count,
                    StepTitle = ordered[ordered.Count - 1].Title,
                    Percent = 100,
                    Address = ordered[ordered.Count - 1].End,
                });
            }

            outcome.Ok = true;
            return outcome;
        }

        private void ReportProgress(List<InstallStep> steps, long address, long totalBytes,
            ref long bytesBefore, ref int currentIndex, ref long currentStepBase)
        {
            int index = FindStepIndex(steps, address);
            if (index >= 0 && index != currentIndex)
            {
                currentIndex = index;
                currentStepBase = steps[index].Offset;
                bytesBefore = steps.Take(index).Sum(s => s.Size);
            }
            ReportProgressAt(steps, currentIndex, currentStepBase, totalBytes, bytesBefore, address);
        }

        private void ReportProgressAt(List<InstallStep> steps, int index, long stepBase, long totalBytes, long bytesBefore, long address = -1)
        {
            if (index < 0 || index >= steps.Count || totalBytes <= 0) return;
            InstallStep step = steps[index];
            long within = address >= 0 ? Math.Min(step.Size, Math.Max(0, address - stepBase)) : 0;
            double percent = (bytesBefore + within) * 100.0 / totalBytes;
            ProgressChanged?.Invoke(new InstallProgress
            {
                StepIndex = index + 1,
                StepCount = steps.Count,
                StepTitle = step.Title,
                Percent = Math.Max(0, Math.Min(100, percent)),
                // 还没开始写时用段起点，避免界面上出现 0xFFFF...
                Address = address >= 0 ? address : stepBase,
            });
        }

        private static int FindStepIndex(List<InstallStep> steps, long address)
        {
            for (int i = 0; i < steps.Count; i++)
            {
                if (address >= steps[i].Offset && address < steps[i].End) return i;
            }
            // 地址正好落在最后一步末尾时归到最后一步
            if (steps.Count > 0 && address >= steps[steps.Count - 1].Offset) return steps.Count - 1;
            return -1;
        }

        private static long ParseHex(string text)
        {
            string s = text.StartsWith("0x", StringComparison.OrdinalIgnoreCase) ? text.Substring(2) : text;
            return long.TryParse(s, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out long v) ? v : 0;
        }

        /// <summary>生成 size 字节全 0xFF 的临时文件（清分区用），返回路径。</summary>

        private void EmitLog(string line)
        {
            if (string.IsNullOrWhiteSpace(line)) return;
            LogLine?.Invoke(line);
        }

        /// <summary>把 esptool 的英文报错翻成用户能照做的提示。</summary>
        private void TranslateError(EsptoolResult result, ProbeOutcome outcome)
        {
            string all = result.AllText;
            if (all.IndexOf("Failed to connect", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                outcome.Error = _brand.Expand("无法连接 {device}。");
                outcome.Hint = _brand.Expand(
                    "请确认：① {device} 已用能传数据的 USB-C 线连到电脑；② 拔掉后等 5 秒再插；" +
                    "③ 如果一直连不上，把 USB-C 换个面插入；④ 关掉占用串口的程序（串口监视器、idfc monitor）。");
                return;
            }
            if (all.IndexOf("This chip is", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                outcome.Error = $"检测到的芯片不是 {_brand.Chip}。";
                outcome.Hint = _brand.Expand(
                    "这可能是别的 ESP32 设备，刷入会导致它无法启动。请只连接 {device}。");
                return;
            }
            if (all.IndexOf("Access is denied", StringComparison.OrdinalIgnoreCase) >= 0 ||
                all.IndexOf("could not open port", StringComparison.OrdinalIgnoreCase) >= 0 ||
                all.IndexOf("PermissionError", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                outcome.Error = "串口被占用或无法打开。";
                outcome.Hint = "关闭串口监视器 / idfc monitor / 其它烧录工具后重试。";
                return;
            }
            if (all.IndexOf("Invalid value for '--chip'", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                outcome.Error = $"当前 esptool 不认识 {_package.Chip}。";
                outcome.Hint = $"请使用 5.6 或更新的 esptool（旧版没有 {_brand.Chip} 支持）。";
                return;
            }
            if (all.IndexOf("MD5 of file does not match", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                outcome.Error = "写入后校验失败（MD5 不一致）。";
                outcome.Hint = "请重试一次；连续失败请检查 USB 线/接口，或换一个 USB 口。";
                return;
            }

            outcome.Error = "esptool 执行失败。";
            outcome.Hint = result.BestErrorLine;
        }

        public void Cleanup()
        {
            foreach (string path in _tempFiles)
            {
                try { if (File.Exists(path)) File.Delete(path); } catch { /* 临时文件删不掉不影响结果 */ }
            }
            _tempFiles.Clear();
        }
    }

    /// <summary>
    /// 模拟会话：不接触串口/esptool，按真实节奏走一遍流程（--simulate 与 --selftest 用）。
    /// </summary>
    public sealed class SimulatedDeviceSession : IDeviceSession
    {
        private readonly FirmwarePackage _package;
        private readonly Random _random = new Random(20261130);

        public event Action<string> LogLine;
        public event Action<InstallProgress> ProgressChanged;
        public event Action<string> StatusChanged;

        public SimulatedDeviceSession(FirmwarePackage package)
        {
            _package = package;
        }

        public async Task<ProbeOutcome> ProbeAsync(string port, CancellationToken ct)
        {
            StatusChanged?.Invoke("正在读取芯片信息…（模拟模式）");
            LogLine?.Invoke("esptool v5.6.0（模拟）");
            await Task.Delay(400, ct).ConfigureAwait(false);
            LogLine?.Invoke($"Connecting to {port}...");
            await Task.Delay(600, ct).ConfigureAwait(false);
            LogLine?.Invoke("Detecting chip type... ESP32-S31");
            await Task.Delay(300, ct).ConfigureAwait(false);
            LogLine?.Invoke("Chip is ESP32-S31 (revision v0.0)");
            await Task.Delay(300, ct).ConfigureAwait(false);
            LogLine?.Invoke("Features: Wi-Fi 6, BT 5.4 (LE), IEEE802.15.4, Dual Core + LP Core, 300MHz");
            LogLine?.Invoke("Crystal is 40MHz");
            LogLine?.Invoke("MAC: 14:c1:9f:00:00:00");
            return new ProbeOutcome { Ok = true, ChipDescription = "ESP32-S31 (revision v0.0)" };
        }

        public async Task<FlashOutcome> FlashAsync(string port, IList<InstallStep> steps, CancellationToken ct)
        {
            var ordered = steps.OrderBy(s => s.Offset).ToList();
            long totalBytes = ordered.Sum(s => s.Size);
            long bytesBefore = 0;
            var outcome = new FlashOutcome();

            LogLine?.Invoke("【模拟模式】不会真的写入设备，仅演示进度。");
            await Task.Delay(300, ct).ConfigureAwait(false);

            for (int i = 0; i < ordered.Count; i++)
            {
                InstallStep step = ordered[i];
                StatusChanged?.Invoke($"正在安装 {step.Title}…");
                LogLine?.Invoke($"Flash will be erased from 0x{step.Offset:x} to 0x{step.End - 1:x}...");

                int ticks = Math.Max(6, (int)(step.Size / 120000.0));
                long baseline = bytesBefore;
                for (int t = 1; t <= ticks; t++)
                {
                    ct.ThrowIfCancellationRequested();
                    double ratio = (double)t / ticks;
                    long address = step.Offset + (long)(step.Size * ratio);
                    ProgressChanged?.Invoke(new InstallProgress
                    {
                        StepIndex = i + 1,
                        StepCount = ordered.Count,
                        StepTitle = step.Title,
                        Percent = (baseline + step.Size * ratio) * 100.0 / Math.Max(1, totalBytes),
                        Address = address,
                    });
                    await Task.Delay(35 + _random.Next(20), ct).ConfigureAwait(false);
                }

                double seconds = Math.Max(0.2, step.Size / 700000.0);
                LogLine?.Invoke($"Wrote {step.Size} bytes at 0x{step.Offset:x} in {seconds:F1} seconds ({step.Size / seconds * 8 / 1000:F1} kbit/s).");
                LogLine?.Invoke("Verifying written data...");
                await Task.Delay(120, ct).ConfigureAwait(false);
                LogLine?.Invoke("Hash of data verified.");
                outcome.VerifiedCount++;
                bytesBefore += step.Size;
            }

            ProgressChanged?.Invoke(new InstallProgress
            {
                StepIndex = ordered.Count,
                StepCount = ordered.Count,
                StepTitle = ordered[ordered.Count - 1].Title,
                Percent = 100,
                Address = ordered[ordered.Count - 1].End,
            });

            LogLine?.Invoke("Leaving...");
            LogLine?.Invoke("Hard resetting via RTS pin...");
            await Task.Delay(1200, ct).ConfigureAwait(false);
            outcome.Ok = true;
            return outcome;
        }

        public void Cleanup()
        {
            // 模拟模式没有临时文件
        }
    }
}
