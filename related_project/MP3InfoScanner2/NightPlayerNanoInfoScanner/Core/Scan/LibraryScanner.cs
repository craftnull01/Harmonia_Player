using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using NightPlayerNanoInfoScanner.Core.Formats;
using NightPlayerNanoInfoScanner.Core.Imaging;
using NightPlayerNanoInfoScanner.Core.Lyrics;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Npd;
using NightPlayerNanoInfoScanner.Core.Util;

namespace NightPlayerNanoInfoScanner.Core.Scan
{
    /// <summary>
    /// 曲库扫描器：枚举 → 解析标签 → 封面归一化 → 写 .npd / 或与基线对比。
    ///
    /// 线程模型：Parallel.For 多文件并行；每个文件独立读写，互不共享状态。
    /// 日志按文件索引排序后再落盘，保证 scanlog 与基线顺序一致（与并行完成顺序无关）。
    /// </summary>
    public sealed class LibraryScanner
    {
        public const double DefaultReplayGainDb = -6.0;

        private readonly TagReaderRegistry _registry;

        public event Action<ScanLogEntry> Log;
        public event Action<ScanProgressSnapshot> Progress;

        public LibraryScanner(TagReaderRegistry registry)
        {
            _registry = registry ?? TagReaderRegistry.CreateDefault();
        }

        public ScanRunResult Run(ScanOptions options, CancellationToken cancellationToken)
        {
            if (options == null)
            {
                throw new ArgumentNullException(nameof(options));
            }

            options.LibraryRoot = PathUtil.NormalizeRoot(options.LibraryRoot);
            if (string.IsNullOrEmpty(options.LibraryRoot) || !Directory.Exists(options.LibraryRoot))
            {
                throw new DirectoryNotFoundException("音乐库目录不存在：" + options.LibraryRoot);
            }

            options.OutputRoot = string.IsNullOrEmpty(options.OutputRoot)
                ? Path.Combine(options.LibraryRoot, ".ecov")
                : PathUtil.NormalizeRoot(options.OutputRoot);
            options.BaselineRoot = string.IsNullOrEmpty(options.BaselineRoot)
                ? Path.Combine(options.LibraryRoot, ".ecov")
                : PathUtil.NormalizeRoot(options.BaselineRoot);

            var result = new ScanRunResult { Options = options };
            var stopwatch = Stopwatch.StartNew();

            var files = EnumerateAudioFiles(options);
            result.Statistics.Total = files.Count;

            EmitLog(LogLevel.Info, "开始扫描：" + files.Count + " 个文件（" + DescribeMode(options.Mode) + "）");

            var context = new Context
            {
                Options = options,
                Stats = result.Statistics,
                Warnings = result.OrderedWarnings,
                Details = result.CompareDetails,
                Total = files.Count,
                Watch = stopwatch,
                Token = cancellationToken,
            };

            if (options.MaxDegreeOfParallelism <= 1)
            {
                // 与原版一致：普通递归遍历 + 串行处理，保证扫描顺序与日志顺序稳定
                for (int index = 0; index < files.Count; index++)
                {
                    if (cancellationToken.IsCancellationRequested)
                    {
                        result.Cancelled = true;
                        break;
                    }
                    ProcessIndex(context, files, index, result);
                }
            }
            else
            {
                try
                {
                    var parallelOptions = new ParallelOptions
                    {
                        MaxDegreeOfParallelism = options.MaxDegreeOfParallelism,
                        CancellationToken = cancellationToken,
                    };

                    Parallel.For(0, files.Count, parallelOptions,
                        index => ProcessIndex(context, files, index, result));
                }
                catch (OperationCanceledException)
                {
                    result.Cancelled = true;
                }
            }

            // 取消时补一次“已完成”的进度
            ReportProgress(context, force: true);

            stopwatch.Stop();
            result.Elapsed = stopwatch.Elapsed;

            result.ScanLogText = BuildScanLog(result);
            if (ShouldWriteScanLog(options))
            {
                string logPath;
                if (!string.IsNullOrEmpty(options.ScanLogPath))
                {
                    logPath = options.ScanLogPath;
                }
                else if ((options.Mode == ScanMode.ScanAndSave || options.Mode == ScanMode.LyricsOnly) &&
                         options.WriteScanLog)
                {
                    // 歌词模式单独一份日志，避免覆盖扫描并保存的 scanlog.txt
                    logPath = Path.Combine(options.OutputRoot,
                        options.Mode == ScanMode.LyricsOnly ? "lyricslog.txt" : "scanlog.txt");
                }
                else
                {
                    logPath = null;
                }

                if (!string.IsNullOrEmpty(logPath))
                {
                    WriteTextFile(logPath, result.ScanLogText);
                    result.ScanLogPath = logPath;
                }
            }

            if (options.Mode == ScanMode.Compare)
            {
                result.CompareReportText = BuildCompareReport(result);
                if (!string.IsNullOrEmpty(options.ReportPath))
                {
                    WriteTextFile(options.ReportPath, result.CompareReportText);
                    result.CompareReportPath = options.ReportPath;
                }
            }

            if (result.Cancelled)
            {
                EmitLog(LogLevel.Warning, "扫描已取消（已完成 " + result.Statistics.Completed + " / " + result.Statistics.Total + "）");
            }
            else
            {
                EmitLog(LogLevel.Success, BuildSummaryLine(result));
            }

            return result;
        }

        private void ProcessIndex(Context context, IReadOnlyList<string> files, int index, ScanRunResult result)
        {
            if (context.Token.IsCancellationRequested)
            {
                return;
            }

            FileScanResult fileResult;
            try
            {
                fileResult = ProcessFile(context, files[index], index);
            }
            catch (OperationCanceledException)
            {
                return;
            }
            catch (Exception ex)
            {
                fileResult = new FileScanResult
                {
                    Index = index,
                    FullPath = files[index],
                    RelativePath = PathUtil.GetRelativePath(context.Options.LibraryRoot, files[index]),
                    Failed = true,
                    Error = ex.Message,
                };
                lock (context.ErrorLock)
                {
                    if (result.Failures.Count < 200)
                    {
                        result.Failures.Add(fileResult);
                    }
                }
                Interlocked.Increment(ref result.Statistics.Errors);
                EmitLog(LogLevel.Error, "[" + index + "] " + files[index] + "：" + ex.Message, index);
            }

            Interlocked.Increment(ref context.Stats.Completed);
            if (fileResult != null)
            {
                if (fileResult.Skipped)
                {
                    Interlocked.Increment(ref context.Stats.Skipped);
                }
                else if (!fileResult.Failed)
                {
                    Interlocked.Increment(ref context.Stats.Processed);
                }

                if (!fileResult.Failed)
                {
                    AddWarnings(context, fileResult);
                }

                if (fileResult.PreviewJpeg != null || !fileResult.Skipped)
                {
                    Volatile.Write(ref context.Latest, fileResult);
                }
            }

            ReportProgress(context, force: false);
        }

        private FileScanResult ProcessFile(Context context, string filePath, int index)
        {
            var options = context.Options;
            var stats = context.Stats;

            var result = new FileScanResult
            {
                Index = index,
                FullPath = filePath,
                RelativePath = PathUtil.GetRelativePath(options.LibraryRoot, filePath),
                Format = Path.GetExtension(filePath).TrimStart('.').ToUpperInvariant(),
            };
            result.NpdPath = Path.Combine(options.OutputRoot, result.RelativePath + ".npd");
            result.LrcPath = Path.Combine(options.OutputRoot, Path.ChangeExtension(result.RelativePath, ".lrc"));

            var sourceInfo = new FileInfo(filePath);

            // 增量：目标文件存在且不比源文件旧（5 秒容差）就跳过。
            // “扫描并保存”看 .npd，“只提取歌词”看 .lrc；体检/对比必须逐个解析。
            if (!options.Force && IsUpToDate(options, sourceInfo, result))
            {
                result.Skipped = true;
                if (options.VerboseLog)
                {
                    EmitLog(LogLevel.Info, "跳过（已是新）" + result.RelativePath, index);
                }
                return result;
            }

            if (!_registry.TryGetReader(filePath, out IAudioTagReader reader))
            {
                throw new NotSupportedException("不支持的扩展名：" + Path.GetExtension(filePath));
            }

            var tag = reader.Read(filePath) ?? new AudioTagInfo { FormatName = result.Format };
            result.Format = string.IsNullOrEmpty(tag.FormatName) ? result.Format : tag.FormatName;
            result.HasAnyTag = tag.HasAnyTag;

            string title = TagTextNormalizer.NormalizeTitle(tag.Title);
            if (string.IsNullOrWhiteSpace(title))
            {
                title = Path.GetFileNameWithoutExtension(filePath);
            }

            string artist = TagTextNormalizer.NormalizeArtist(tag.Artist);
            string album = TagTextNormalizer.NormalizeAlbum(tag.Album);
            string subtitle = BuildSubtitle(artist, album);

            result.Title = TagTextNormalizer.TruncateUtf8(title, NpdFile.MaxTextBytes);
            result.Subtitle = TagTextNormalizer.TruncateUtf8(subtitle, NpdFile.MaxTextBytes);
            result.ReplayGainDb = tag.ReplayGainDb ?? DefaultReplayGainDb;
            result.ReplayGainRaw = tag.ReplayGainRaw;
            result.GainQ16 = NpdFile.DecibelToQ16(result.ReplayGainDb);

            bool lyricsMode = options.Mode == ScanMode.LyricsOnly;
            bool wantLyrics = lyricsMode || (options.Mode == ScanMode.ScanAndSave && options.ExtractLyrics);

            byte[] coverJpeg = null;
            if (!lyricsMode)
            {
                // 封面归一化是扫描里最贵的一步；“只提取歌词”完全跳过，也不报封面/增益警告
                bool isMp3 = string.Equals(Path.GetExtension(filePath), ".mp3", StringComparison.OrdinalIgnoreCase);
                bool noTagAtAll = isMp3 && !tag.HasAnyTag;

                if (!noTagAtAll)
                {
                    if (!tag.ReplayGainDb.HasValue)
                    {
                        result.Warnings.Add("无回放增益");
                    }

                    if (tag.Pictures.Count == 0)
                    {
                        result.Warnings.Add("无封面图");
                    }
                    else
                    {
                        coverJpeg = CoverProcessor.TryCreateCover(tag.Pictures, out string _, out string coverError, tag.Notes);
                        if (coverJpeg == null)
                        {
                            result.Warnings.Add("图片解码失败");
                            if (!string.IsNullOrEmpty(coverError) && options.VerboseLog)
                            {
                                EmitLog(LogLevel.Warning, "封面解码失败：" + result.RelativePath + " · " + coverError, index);
                            }
                        }
                    }
                }
                else
                {
                    result.Warnings.Add("无ID3Tag");
                }
            }

            result.HasCover = coverJpeg != null && coverJpeg.Length > 0;
            result.CoverByteCount = coverJpeg?.Length ?? 0;
            result.PreviewJpeg = coverJpeg;

            if (wantLyrics)
            {
                ProcessLyrics(context, result, tag, sourceInfo, index);
            }

            if (options.Mode == ScanMode.ScanAndSave)
            {
                var npd = new NpdFile
                {
                    Title = result.Title,
                    Subtitle = result.Subtitle,
                    GainQ16 = result.GainQ16,
                    Jpeg = coverJpeg ?? Array.Empty<byte>(),
                };

                byte[] bytes = npd.ToBytes();
                NpdWriter.WriteAtomic(result.NpdPath, bytes, sourceInfo.LastWriteTime);
                Interlocked.Add(ref stats.BytesWritten, bytes.Length);
                Interlocked.Increment(ref stats.Written);
            }
            else if (options.Mode == ScanMode.Compare)
            {
                CompareWithBaseline(context, result, coverJpeg);
            }

            if (options.VerboseLog)
            {
                EmitLog(LogLevel.Info,
                    $"[{index}] {result.RelativePath} · {result.Title} · {result.Subtitle} · {result.ReplayGainDb:0.00} dB" +
                    (result.LyricsWritten ? " · 歌词 " + result.LyricsSource : ""), index);
            }

            return result;
        }

        /// <summary>
        /// 增量判断：.npd / .lrc 不比源文件旧（5 秒容差）就跳过。
        /// 只有“扫描并保存”和“只提取歌词”需要增量；体检/对比永远逐首解析。
        /// </summary>
        private static bool IsUpToDate(ScanOptions options, FileInfo source, FileScanResult result)
        {
            string target;
            if (options.Mode == ScanMode.ScanAndSave)
            {
                target = result.NpdPath;
            }
            else if (options.Mode == ScanMode.LyricsOnly)
            {
                target = result.LrcPath;
            }
            else
            {
                return false;
            }

            if (string.IsNullOrEmpty(target) || !File.Exists(target))
            {
                return false;
            }

            try
            {
                double delta = Math.Abs((File.GetLastWriteTime(target) - source.LastWriteTime).TotalSeconds);
                return delta <= 5.0;
            }
            catch
            {
                return false; // 时间戳读取失败：按需要重扫处理
            }
        }

        /// <summary>
        /// 提取内嵌歌词并写成 .ecov 下与歌曲同相对路径的 .lrc。
        /// 固件只显示带时间标签的 LRC；没有时间标签的歌词跳过并记一条警告，
        /// 避免把“纯文本歌词”写成设备上永远显示不出来的文件。
        /// </summary>
        private void ProcessLyrics(Context context, FileScanResult result, AudioTagInfo tag,
            FileInfo sourceInfo, int index)
        {
            if (tag == null || string.IsNullOrEmpty(tag.LyricsText))
            {
                return;
            }

            result.HasLyrics = true;
            result.LyricsSource = tag.LyricsSource;

            if (!LrcText.HasTimeTag(tag.LyricsText))
            {
                result.LyricsUnsynced = true;
                result.Warnings.Add("内嵌歌词无时间标签（" + tag.LyricsSource + "），已跳过");
                Interlocked.Increment(ref context.Stats.LyricsUnsynced);
                return;
            }

            string lrc = LrcText.ClampToFirmwareLimits(LrcText.Normalize(tag.LyricsText), out bool truncated);
            if (lrc.Length == 0)
            {
                // 只有“单行就超过 256KB”这种极端情况会走到这里
                result.Warnings.Add("内嵌歌词无法写入（超过固件上限），已跳过");
                return;
            }

            if (truncated)
            {
                result.Warnings.Add("内嵌歌词超过固件上限（256KB / 8192 条），已截断");
            }

            byte[] bytes = new UTF8Encoding(false).GetBytes(lrc);
            AtomicFileWriter.Write(result.LrcPath, bytes, sourceInfo.LastWriteTime);
            Interlocked.Add(ref context.Stats.BytesWritten, bytes.Length);
            Interlocked.Increment(ref context.Stats.LyricsWritten);
            result.LyricsWritten = true;

            if (context.Options.VerboseLog)
            {
                EmitLog(LogLevel.Info, "写入歌词（" + tag.LyricsSource + "）：" + result.LrcPath, index);
            }
        }

        private static string BuildSubtitle(string artist, string album)
        {
            bool hasArtist = !string.IsNullOrWhiteSpace(artist);
            bool hasAlbum = !string.IsNullOrWhiteSpace(album);

            if (!hasArtist && !hasAlbum)
            {
                return "Various Artist";
            }
            if (hasArtist && hasAlbum)
            {
                return artist + " - " + album;
            }
            // 旧工具这里错误地取了“另一个空值”，导致副标题为空；新工具取存在的那个
            return hasArtist ? artist : album;
        }

        private void CompareWithBaseline(Context context, FileScanResult result, byte[] newCoverJpeg)
        {
            string baselinePath = Path.Combine(context.Options.BaselineRoot, result.RelativePath + ".npd");

            if (!File.Exists(baselinePath))
            {
                result.Comparison = new NpdComparison { BaselineMissing = true };
                context.Stats.AddBaselineMissing();
                AddDetail(context, "[缺失] " + result.RelativePath + "：基线没有对应的 .npd");
                return;
            }

            NpdFile baseline;
            try
            {
                baseline = NpdFile.Read(baselinePath);
            }
            catch (Exception ex)
            {
                result.Comparison = new NpdComparison { BaselineInvalid = true, BaselineError = ex.Message };
                context.Stats.AddBaselineInvalid();
                AddDetail(context, "[损坏] " + result.RelativePath + "：" + ex.Message);
                return;
            }

            var comparison = NpdComparer.Compare(baseline, result, newCoverJpeg, context.Options.VerifyCoverPixels);
            result.Comparison = comparison;
            Interlocked.Increment(ref context.Stats.Compared);

            if (!comparison.TitleEqual)
            {
                context.Stats.AddTitleDiff();
                AddDetail(context, "[标题] " + result.RelativePath +
                                   " | 基线: " + Shorten(comparison.BaselineTitle) +
                                   " | 新: " + Shorten(result.Title));
            }

            if (!comparison.SubtitleEqual)
            {
                if (comparison.SubtitleExpectedOldBugFix)
                {
                    context.Stats.AddSubtitleExpectedFix();
                    AddDetail(context, "[副标题·旧 bug 修复] " + result.RelativePath +
                                       " | 基线: (空) | 新: " + Shorten(result.Subtitle));
                }
                else
                {
                    context.Stats.AddSubtitleDiff();
                    AddDetail(context, "[副标题] " + result.RelativePath +
                                       " | 基线: " + Shorten(comparison.BaselineSubtitle) +
                                       " | 新: " + Shorten(result.Subtitle));
                }
            }

            if (!comparison.GainEqual)
            {
                if (Math.Abs(comparison.GainDelta) <= 1)
                {
                    context.Stats.AddGainNear();
                }
                else
                {
                    context.Stats.AddGainDiff();
                    AddDetail(context, "[回放增益] " + result.RelativePath +
                                       " | 基线: " + comparison.BaselineGain + " (" + FormatDb(comparison.BaselineGain) + ")" +
                                       " | 新: " + result.GainQ16 + " (" + FormatDb(result.GainQ16) + ")" +
                                       " | 标签: " + (string.IsNullOrEmpty(result.ReplayGainRaw) ? "(无)" : result.ReplayGainRaw));
                }
            }

            if (!comparison.CoverPresenceEqual)
            {
                context.Stats.AddCoverPresenceDiff();
                AddDetail(context, "[封面存在性] " + result.RelativePath +
                                   " | 基线: " + (comparison.BaselineCoverLength > 0 ? comparison.BaselineCoverLength + " B" : "无") +
                                   " | 新: " + (result.HasCover ? result.CoverByteCount + " B" : "无"));
            }
            else if (!comparison.CoverBytesEqual && comparison.BaselineCoverLength > 0)
            {
                if (!double.IsNaN(comparison.CoverPixelMae) && comparison.CoverPixelMae <= 3.0)
                {
                    context.Stats.AddCoverPixelSame();
                }
                else
                {
                    context.Stats.AddCoverDiff();
                    AddDetail(context, "[封面像素] " + result.RelativePath +
                                       " | 基线: " + comparison.BaselineCoverLength + " B" +
                                       " | 新: " + result.CoverByteCount + " B" +
                                       " | MAE: " + (double.IsNaN(comparison.CoverPixelMae) ? "尺寸不同/无法解码" : comparison.CoverPixelMae.ToString("0.00")));
                }
            }
            else if (comparison.CoverBytesEqual)
            {
                if (comparison.BaselineCoverLength == 0)
                {
                    context.Stats.AddCoverBothEmpty();
                }
                else
                {
                    context.Stats.AddCoverBytesEqual();
                }
            }
        }

        private void AddWarnings(Context context, FileScanResult fileResult)
        {
            foreach (string warning in fileResult.Warnings)
            {
                string line = "[WARN] " + warning + "：" + fileResult.FullPath;
                lock (context.WarningLock)
                {
                    context.Warnings.Add(new ScanWarning { FileIndex = fileResult.Index, Line = line });
                }
                Interlocked.Increment(ref context.Stats.Warnings);
                EmitLog(LogLevel.Warning, warning + "：" + fileResult.RelativePath, fileResult.Index);
            }
        }

        private void AddDetail(Context context, string line)
        {
            lock (context.DetailLock)
            {
                if (context.Details.Count < 300)
                {
                    context.Details.Add(line);
                }
                else if (context.Details.Count == 300)
                {
                    context.Details.Add("……更多差异已省略（详见统计）");
                }
            }
        }

        private void ReportProgress(Context context, bool force)
        {
            var progress = Progress;
            if (progress == null)
            {
                return;
            }

            long now = context.Watch.ElapsedMilliseconds;
            if (!force)
            {
                int last = Volatile.Read(ref context.LastProgressMs);
                if (now - last < 80)
                {
                    return;
                }
                if (Interlocked.CompareExchange(ref context.LastProgressMs, (int)now, last) != last)
                {
                    return;
                }
            }

            var latest = Volatile.Read(ref context.Latest);
            var stats = context.Stats;
            var snapshot = new ScanProgressSnapshot
            {
                Total = context.Total,
                Completed = Volatile.Read(ref stats.Completed),
                Skipped = Volatile.Read(ref stats.Skipped),
                Written = Volatile.Read(ref stats.Written),
                Lyrics = Volatile.Read(ref stats.LyricsWritten),
                Warnings = Volatile.Read(ref stats.Warnings),
                Errors = Volatile.Read(ref stats.Errors),
                Elapsed = context.Watch.Elapsed,
                CurrentPath = latest?.FullPath ?? "",
                CurrentTitle = latest?.Title ?? "",
                CurrentSubtitle = latest?.Subtitle ?? "",
                CurrentGainDb = latest?.ReplayGainDb ?? DefaultReplayGainDb,
                CurrentFormat = latest?.Format ?? "",
                CurrentHasCover = latest?.HasCover ?? false,
                CurrentCoverJpeg = latest?.PreviewJpeg,
            };

            try
            {
                progress(snapshot);
            }
            catch
            {
                // 订阅方异常不影响扫描
            }
        }

        private void EmitLog(LogLevel level, string message, int fileIndex = -1)
        {
            var handler = Log;
            if (handler == null)
            {
                return;
            }
            try
            {
                handler(new ScanLogEntry(level, message, fileIndex));
            }
            catch
            {
                // 订阅方异常不影响扫描
            }
        }

        public IReadOnlyList<string> EnumerateAudioFiles(ScanOptions options)
        {
            var result = new List<string>();
            string root = PathUtil.NormalizeRoot(options.LibraryRoot);
            WalkDirectory(root, options, result);
            return result;
        }

        /// <summary>
        /// 普通递归遍历：同一目录内按名称排序（文件与子目录一起排），遇到文件就处理、
        /// 遇到目录就继续深入。与旧工具“按完整路径排序”的观感一致，顺序稳定可复现。
        /// </summary>
        private static void WalkDirectory(string directory, ScanOptions options, List<string> result)
        {
            string[] entries;
            try
            {
                entries = Directory.GetFileSystemEntries(directory);
            }
            catch
            {
                return; // 无权限/坏目录
            }

            Array.Sort(entries, (a, b) =>
                StringComparer.InvariantCulture.Compare(Path.GetFileName(a), Path.GetFileName(b)));

            foreach (string entry in entries)
            {
                string name = Path.GetFileName(entry);
                if (string.IsNullOrEmpty(name) || name[0] == '.')
                {
                    continue; // 跳过 .ecov / .git 等隐藏项
                }

                FileAttributes attributes;
                try
                {
                    attributes = File.GetAttributes(entry);
                }
                catch
                {
                    continue;
                }

                if ((attributes & FileAttributes.Directory) != 0)
                {
                    // 不跟随 junction/symlink，避免递归环
                    if ((attributes & FileAttributes.ReparsePoint) != 0)
                    {
                        continue;
                    }
                    WalkDirectory(entry, options, result);
                }
                else if (options.Extensions.Contains(Path.GetExtension(entry)))
                {
                    result.Add(entry);
                }
            }
        }

        private static bool ShouldWriteScanLog(ScanOptions options)
        {
            if (!string.IsNullOrEmpty(options.ScanLogPath))
            {
                return true;
            }
            return (options.Mode == ScanMode.ScanAndSave || options.Mode == ScanMode.LyricsOnly) &&
                   options.WriteScanLog;
        }

        private static string BuildScanLog(ScanRunResult result)
        {
            var builder = new StringBuilder();
            builder.AppendLine("========= 扫描开始 =========");

            foreach (var warning in result.OrderedWarnings.OrderBy(w => w.FileIndex))
            {
                builder.AppendLine(warning.Line);
            }

            // 旧工具的结束行末尾带一个空格，且文件以 CRLF 结尾；保持逐字节一致
            builder.Append("========= 扫描完成========= ");
            builder.AppendLine();
            return builder.ToString();
        }

        private static string BuildSummaryLine(ScanRunResult result)
        {
            var stats = result.Statistics;
            if (result.Options.Mode == ScanMode.Compare)
            {
                return string.Format(
                    "对比完成：{0} 个文件，标题差异 {1}，副标题差异 {2}（旧 bug 修复 {3}），增益差异 {4}（±1 {5}），封面差异 {6}，失败 {7}",
                    stats.Compared, stats.TitleDiff, stats.SubtitleDiff, stats.SubtitleExpectedFix,
                    stats.GainDiff, stats.GainNear, stats.CoverDiff + stats.CoverPresenceDiff, stats.Errors);
            }

            if (result.Options.Mode == ScanMode.LyricsOnly)
            {
                return string.Format(
                    "歌词提取完成：共 {0}，写入 {1} 份 .lrc，跳过 {2}，无时间标签 {3}，失败 {4}，用时 {5:0.0}s",
                    stats.Total, stats.LyricsWritten, stats.Skipped, stats.LyricsUnsynced, stats.Errors,
                    result.Elapsed.TotalSeconds);
            }

            return string.Format(
                "扫描完成：共 {0}，处理 {1}，写入 {2}，歌词 {3}，跳过 {4}，警告 {5}，失败 {6}，用时 {7:0.0}s",
                stats.Total, stats.Processed, stats.Written, stats.LyricsWritten, stats.Skipped,
                stats.Warnings, stats.Errors, result.Elapsed.TotalSeconds);
        }

        private static string BuildCompareReport(ScanRunResult result)
        {
            var stats = result.Statistics;
            var builder = new StringBuilder();

            builder.AppendLine("# NightPlayerNanoInfoScanner 基线对比报告");
            builder.AppendLine();
            builder.AppendLine("音乐库：" + result.Options.LibraryRoot);
            builder.AppendLine("基线：" + result.Options.BaselineRoot);
            builder.AppendLine("时间：" + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss"));
            builder.AppendLine("用时：" + result.Elapsed.TotalSeconds.ToString("0.0") + " s");
            builder.AppendLine();
            builder.AppendLine("## 统计");
            builder.AppendLine();
            builder.AppendLine("| 项目 | 数量 |");
            builder.AppendLine("|---|---|");
            builder.AppendLine("| 曲库文件 | " + stats.Total + " |");
            builder.AppendLine("| 实际对比 | " + stats.Compared + " |");
            builder.AppendLine("| 跳过（增量） | " + stats.Skipped + " |");
            builder.AppendLine("| 失败 | " + stats.Errors + " |");
            builder.AppendLine("| 基线缺失 | " + stats.BaselineMissing + " |");
            builder.AppendLine("| 基线损坏 | " + stats.BaselineInvalid + " |");
            builder.AppendLine("| 标题不一致 | " + stats.TitleDiff + " |");
            builder.AppendLine("| 副标题不一致（非旧 bug） | " + stats.SubtitleDiff + " |");
            builder.AppendLine("| 副标题：旧工具 bug 修复 | " + stats.SubtitleExpectedFix + " |");
            builder.AppendLine("| 回放增益不一致（>±1） | " + stats.GainDiff + " |");
            builder.AppendLine("| 回放增益 ±1 LSB | " + stats.GainNear + " |");
            builder.AppendLine("| 封面存在性不一致 | " + stats.CoverPresenceDiff + " |");
            builder.AppendLine("| 封面字节一致 | " + stats.CoverBytesEqual + " |");
            builder.AppendLine("| 封面同为无 | " + stats.CoverBothEmpty + " |");
            builder.AppendLine("| 封面像素一致（字节不同） | " + stats.CoverPixelSame + " |");
            builder.AppendLine("| 封面内容不一致 | " + stats.CoverDiff + " |");
            builder.AppendLine();
            builder.AppendLine("## 差异明细（最多 300 条）");
            builder.AppendLine();

            if (result.CompareDetails.Count == 0)
            {
                builder.AppendLine("无。");
            }
            else
            {
                foreach (string line in result.CompareDetails)
                {
                    builder.AppendLine(line);
                }
            }

            if (result.Failures.Count > 0)
            {
                builder.AppendLine();
                builder.AppendLine("## 失败文件");
                builder.AppendLine();
                foreach (var failure in result.Failures)
                {
                    builder.AppendLine("- " + failure.RelativePath + "：" + failure.Error);
                }
            }

            return builder.ToString();
        }

        private static string FormatDb(uint q16)
        {
            double db = NpdFile.Q16ToDecibel(q16);
            return double.IsNegativeInfinity(db) ? "-∞ dB" : db.ToString("0.00") + " dB";
        }

        private static string Shorten(string text)
        {
            if (string.IsNullOrEmpty(text))
            {
                return "(空)";
            }
            return text.Length <= 60 ? text : text.Substring(0, 57) + "...";
        }

        private static string DescribeMode(ScanMode mode)
        {
            switch (mode)
            {
                case ScanMode.CheckOnly: return "仅体检";
                case ScanMode.Compare: return "对比基线";
                case ScanMode.LyricsOnly: return "只提取歌词";
                default: return "扫描并保存";
            }
        }

        private static void WriteTextFile(string path, string text)
        {
            string directory = Path.GetDirectoryName(path);
            if (!string.IsNullOrEmpty(directory))
            {
                Directory.CreateDirectory(directory);
            }
            File.WriteAllText(path, text, new UTF8Encoding(false));
        }

        private sealed class Context
        {
            public ScanOptions Options;
            public ScanStatistics Stats;
            public List<ScanWarning> Warnings;
            public List<string> Details;
            public object WarningLock = new object();
            public object DetailLock = new object();
            public object ErrorLock = new object();
            public int Total;
            public Stopwatch Watch;
            public CancellationToken Token;
            public int LastProgressMs;
            public FileScanResult Latest;
        }
    }
}
