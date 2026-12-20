// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;

namespace NightPlayerInstaller.Core
{
    /// <summary>一次 esptool 调用的结果。</summary>
    public sealed class EsptoolResult
    {
        public int ExitCode;
        public readonly List<string> Lines = new List<string>();
        public bool Canceled;

        public string AllText => string.Join("\n", Lines);

        /// <summary>从输出里挑一条最像「失败原因」的行给用户看。</summary>
        public string BestErrorLine
        {
            get
            {
                foreach (string line in Lines)
                {
                    if (line.IndexOf("A fatal error occurred", StringComparison.OrdinalIgnoreCase) >= 0)
                        return line.Trim();
                }
                foreach (string line in Lines)
                {
                    if (line.IndexOf("error:", StringComparison.OrdinalIgnoreCase) >= 0)
                        return line.Trim();
                }
                foreach (string line in Enumerable.Reverse(Lines))
                {
                    if (!string.IsNullOrWhiteSpace(line)) return line.Trim();
                }
                return "";
            }
        }
    }

    /// <summary>
    /// esptool.exe 的定位与调用。
    /// 只负责「拼参数 / 起进程 / 逐行回吐输出」，进度解释在 InstallSession 里做。
    /// </summary>
    public sealed class EsptoolRunner
    {
        public string ExePath { get; private set; }
        public string Source { get; private set; }
        public Version Version { get; private set; }

        private readonly string _explicitPath;

        public EsptoolRunner(string explicitPath)
        {
            _explicitPath = explicitPath;
        }

        /// <summary>
        /// 定位 esptool.exe：显式参数 → exe 所在目录 → 包根 → 包根\tools → PATH。
        /// 找不到返回 false，error 里写清找过哪里。
        /// </summary>
        public bool Locate(FirmwarePackage package, out string error)
        {
            error = null;
            var candidates = new List<string>();
            if (!string.IsNullOrEmpty(_explicitPath)) candidates.Add(_explicitPath);

            string baseDir = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\');
            string manifestEsptool = package?.EsptoolRelativePath;
            if (!string.IsNullOrEmpty(package?.RootDir))
            {
                if (!string.IsNullOrEmpty(manifestEsptool))
                {
                    candidates.Add(Path.Combine(package.FirmwareDir, manifestEsptool));
                    candidates.Add(Path.Combine(package.RootDir, manifestEsptool));
                    candidates.Add(Path.Combine(package.RootDir, "tools", manifestEsptool));
                }
                candidates.Add(Path.Combine(package.RootDir, "tools", "esptool.exe"));
                candidates.Add(Path.Combine(package.RootDir, "esptool.exe"));
            }
            candidates.Add(Path.Combine(baseDir, "esptool.exe"));
            candidates.Add(Path.Combine(baseDir, "tools", "esptool.exe"));

            foreach (string candidate in candidates)
            {
                if (string.IsNullOrEmpty(candidate)) continue;
                string full;
                try { full = Path.GetFullPath(candidate); }
                catch { continue; }
                if (File.Exists(full))
                {
                    ExePath = full;
                    Source = string.Equals(full, SafeFullPath(_explicitPath ?? ""), StringComparison.OrdinalIgnoreCase)
                        ? "指定路径"
                        : "包内";
                    return true;
                }
            }

            // 最后回落到 PATH（开发机方便，正式包里应带 esptool.exe）
            string onPath = FindOnPath("esptool.exe");
            if (onPath != null)
            {
                ExePath = onPath;
                Source = "PATH";
                return true;
            }

            error = "未找到 esptool.exe。\n它应该和本工具放在同一个目录里（tools\\esptool.exe）。\n已查找：\n  " +
                    string.Join("\n  ", candidates.Where(c => !string.IsNullOrEmpty(c)).Select(SafeFullPath));
            return false;
        }

        private static string SafeFullPath(string path)
        {
            try { return Path.GetFullPath(path); } catch { return path; }
        }

        private static string FindOnPath(string fileName)
        {
            string pathVar = Environment.GetEnvironmentVariable("PATH") ?? "";
            foreach (string dir in pathVar.Split(new[] { ';' }, StringSplitOptions.RemoveEmptyEntries))
            {
                try
                {
                    string candidate = Path.Combine(dir.Trim('"'), fileName);
                    if (File.Exists(candidate)) return candidate;
                }
                catch
                {
                    // PATH 里有非法项就跳过
                }
            }
            return null;
        }

        /// <summary>读取 esptool 版本（`esptool version` 输出形如 `esptool v5.6.0`）。</summary>
        public async Task<Version> ReadVersionAsync(CancellationToken ct)
        {
            if (Version != null) return Version;
            EsptoolResult result = await RunAsync(new[] { "version" }, null, ct).ConfigureAwait(false);
            var regex = new Regex(@"v?(\d+)\.(\d+)(?:\.(\d+))?", RegexOptions.Compiled);
            foreach (string line in result.Lines)
            {
                Match m = regex.Match(line);
                if (m.Success && line.IndexOf("esptool", StringComparison.OrdinalIgnoreCase) >= 0)
                {
                    Version = ParseVersion(m);
                    return Version;
                }
            }
            foreach (string line in result.Lines)
            {
                Match m = regex.Match(line.Trim());
                if (m.Success && line.Trim().Length <= 16)
                {
                    Version = ParseVersion(m);
                    return Version;
                }
            }
            return null;
        }

        private static Version ParseVersion(Match m)
        {
            int major = int.Parse(m.Groups[1].Value);
            int minor = int.Parse(m.Groups[2].Value);
            int patch = m.Groups[3].Success ? int.Parse(m.Groups[3].Value) : 0;
            return new Version(major, minor, patch);
        }

        /// <summary>v5+ 用连字符（write-flash / --flash-mode），v4 用下划线。</summary>
        public bool UsesHyphenSyntax => Version == null || Version.Major >= 5;

        /// <summary>探测芯片：`esptool --chip esp32s31 -p COMx flash-id`。</summary>
        public List<string> BuildProbeArgs(FirmwarePackage package, string port)
        {
            var args = new List<string>
            {
                "--chip", package.Chip,
                "--port", port,
                "--before", "default-reset",
                // 探测后不重启，让 stub 留在 RAM 里，正式刷写可以更快接上
                "--after", "no-reset",
                "flash-id",
            };
            return args;
        }

        /// <summary>拼 write-flash 参数：一个 offset/file 对 + 刷写参数。</summary>
        public List<string> BuildWriteFlashArgs(FirmwarePackage package, string port, IList<InstallStep> steps)
        {
            var args = new List<string>
            {
                "--chip", package.Chip,
                "--port", port,
            };
            if (package.Flash.Baud > 0)
            {
                args.Add("--baud");
                args.Add(package.Flash.Baud.ToString());
            }
            args.Add("--before");
            args.Add("default-reset");
            args.Add("--after");
            args.Add("hard-reset");

            args.Add(UsesHyphenSyntax ? "write-flash" : "write_flash");
            args.Add(UsesHyphenSyntax ? "--flash-mode" : "--flash_mode");
            args.Add(package.Flash.Mode);
            args.Add(UsesHyphenSyntax ? "--flash-size" : "--flash_size");
            args.Add(package.Flash.Size);
            args.Add(UsesHyphenSyntax ? "--flash-freq" : "--flash_freq");
            args.Add(package.Flash.Freq);

            foreach (InstallStep step in steps.OrderBy(s => s.Offset))
            {
                if (string.IsNullOrEmpty(step.FilePath))
                {
                    // 走到这里说明 fill 步骤没有落成临时文件，传空文件名会让 esptool 报奇怪的错
                    throw new InvalidOperationException($"步骤 {step.Id} 没有可刷写的文件");
                }
                args.Add(step.OffsetHex);
                args.Add(step.FilePath);
            }
            return args;
        }

        /// <summary>
        /// 起进程执行，逐行回调（同时合并 stderr）。取消时杀掉整个进程树。
        /// </summary>
        public Task<EsptoolResult> RunAsync(IEnumerable<string> args, Action<string> onLine, CancellationToken ct)
        {
            return Task.Run(() => Run(args, onLine, ct), ct);
        }

        private EsptoolResult Run(IEnumerable<string> args, Action<string> onLine, CancellationToken ct)
        {
            var result = new EsptoolResult();
            var psi = new ProcessStartInfo
            {
                FileName = ExePath,
                Arguments = BuildCommandLine(args),
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                StandardOutputEncoding = new UTF8Encoding(false),
                StandardErrorEncoding = new UTF8Encoding(false),
                WorkingDirectory = Path.GetDirectoryName(ExePath) ?? Environment.CurrentDirectory,
            };

            // 关掉 ANSI/进度条重绘的干扰：非 TTY 下 esptool 会一行一次刷新，
            // COLUMNS 放宽避免 Rich 把「Writing at 0x...」折行。
            psi.EnvironmentVariables["NO_COLOR"] = "1";
            psi.EnvironmentVariables["TERM"] = "dumb";
            psi.EnvironmentVariables["COLUMNS"] = "240";
            // 若用户给的是 python 启动器（esptool.exe 由 pip 生成），保证中文/日志按 UTF-8 走
            psi.EnvironmentVariables["PYTHONIOENCODING"] = "utf-8";
            psi.EnvironmentVariables["PYTHONUTF8"] = "1";

            using (var process = new Process { StartInfo = psi })
            using (var stopRegistration = ct.Register(() =>
            {
                try
                {
                    if (!process.HasExited) process.Kill();
                }
                catch { /* 进程可能刚好退出 */ }
            }))
            {
                process.Start();

                var pumpOut = Task.Run(() => Pump(process.StandardOutput, result, onLine));
                var pumpErr = Task.Run(() => Pump(process.StandardError, result, onLine));

                process.WaitForExit();
                Task.WaitAll(new[] { pumpOut, pumpErr }, 5000);

                result.ExitCode = process.ExitCode;
                result.Canceled = ct.IsCancellationRequested;
                return result;
            }
        }

        /// <summary>按 \r 和 \n 切行读取（esptool 的进度行可能只用 \r 刷新）。</summary>
        private static void Pump(StreamReader reader, EsptoolResult result, Action<string> onLine)
        {
            var buffer = new StringBuilder();
            var chunk = new char[512];
            while (true)
            {
                int read;
                try { read = reader.Read(chunk, 0, chunk.Length); }
                catch { break; }
                if (read <= 0) break;

                for (int i = 0; i < read; i++)
                {
                    char c = chunk[i];
                    if (c == '\n' || c == '\r')
                    {
                        if (buffer.Length > 0)
                        {
                            string line = StripAnsi(buffer.ToString());
                            buffer.Clear();
                            lock (result.Lines) result.Lines.Add(line);
                            onLine?.Invoke(line);
                        }
                    }
                    else
                    {
                        buffer.Append(c);
                    }
                }
            }

            if (buffer.Length > 0)
            {
                string line = StripAnsi(buffer.ToString());
                lock (result.Lines) result.Lines.Add(line);
                onLine?.Invoke(line);
            }
        }

        private static readonly Regex AnsiRegex = new Regex(@"\x1b\[[0-9;?]*[A-Za-z]", RegexOptions.Compiled);

        private static string StripAnsi(string text) => AnsiRegex.Replace(text, "").TrimEnd();

        /// <summary>net48 没有 ArgumentList，自己拼命令行并对含空格/引号的参数加引号。</summary>
        public static string BuildCommandLine(IEnumerable<string> args)
        {
            var sb = new StringBuilder();
            foreach (string arg in args)
            {
                if (sb.Length > 0) sb.Append(' ');
                string a = arg ?? "";
                if (a.Length == 0)
                {
                    sb.Append("\"\"");
                    continue;
                }
                bool needQuote = a.Any(char.IsWhiteSpace) || a.IndexOf('"') >= 0;
                if (!needQuote)
                {
                    sb.Append(a);
                    continue;
                }
                sb.Append('"');
                foreach (char c in a)
                {
                    if (c == '"') sb.Append("\\\"");
                    else sb.Append(c);
                }
                sb.Append('"');
            }
            return sb.ToString();
        }
    }
}
