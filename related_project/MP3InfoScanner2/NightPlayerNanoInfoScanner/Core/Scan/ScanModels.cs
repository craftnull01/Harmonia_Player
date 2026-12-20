using System;
using System.Collections.Generic;
using System.Threading;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Npd;

namespace NightPlayerNanoInfoScanner.Core.Scan
{
    public sealed class FileScanResult
    {
        public int Index;
        public string FullPath = "";
        public string RelativePath = "";
        public string NpdPath = "";
        /// <summary>对应的 .ecov 歌词路径（与 .npd 同目录，扩展名换成 .lrc）。</summary>
        public string LrcPath = "";
        public string Format = "";

        public string Title = "";
        public string Subtitle = "";
        public double ReplayGainDb;
        public uint GainQ16;
        public string ReplayGainRaw = "";

        public bool HasCover;
        public int CoverByteCount;
        public bool HasAnyTag;

        /// <summary>标签里有内嵌歌词（不论是否可用）。</summary>
        public bool HasLyrics;
        public string LyricsSource = "";
        /// <summary>本次写出了 .lrc。</summary>
        public bool LyricsWritten;
        /// <summary>有歌词但没有时间标签，固件无法显示，已跳过。</summary>
        public bool LyricsUnsynced;

        public bool Skipped;
        public bool Failed;
        public string Error = "";

        public List<string> Warnings = new List<string>();
        public NpdComparison Comparison;

        /// <summary>仅用于 UI 预览；不参与结果统计，处理完由 GC 回收。</summary>
        public byte[] PreviewJpeg;
    }

    public sealed class NpdComparison
    {
        public bool BaselineMissing;
        public bool BaselineInvalid;
        public string BaselineError = "";

        public bool TitleEqual;
        public bool SubtitleEqual;
        public bool GainEqual;
        public bool CoverPresenceEqual;
        public bool CoverBytesEqual;

        public int GainDelta;
        public double CoverPixelMae = double.NaN;

        public string BaselineTitle = "";
        public string BaselineSubtitle = "";
        public uint BaselineGain;
        public int BaselineCoverLength;

        /// <summary>基线副标题为空、新工具非空：绝大多数是旧工具“只有艺术家或只有专辑时写空”的 bug。</summary>
        public bool SubtitleExpectedOldBugFix;
    }

    public sealed class ScanStatistics
    {
        public int Total;
        public int Completed;
        public int Processed;
        public int Skipped;
        public int Written;
        public int Warnings;
        public int Errors;

        /// <summary>写出 .lrc 的数量（不含被跳过/无时间标签的）。</summary>
        public int LyricsWritten;
        /// <summary>有内嵌歌词但没有时间标签、被跳过的文件数。</summary>
        public int LyricsUnsynced;

        public int Compared;
        public int TitleDiff;
        public int SubtitleDiff;
        public int SubtitleExpectedFix;
        public int GainDiff;
        public int GainNear;
        public int CoverPresenceDiff;
        public int CoverBytesEqual;
        public int CoverBothEmpty;
        public int CoverPixelSame;
        public int CoverDiff;
        public int BaselineMissing;
        public int BaselineInvalid;

        public long BytesWritten;

        public void AddTitleDiff() => Interlocked.Increment(ref TitleDiff);
        public void AddSubtitleDiff() => Interlocked.Increment(ref SubtitleDiff);
        public void AddSubtitleExpectedFix() => Interlocked.Increment(ref SubtitleExpectedFix);
        public void AddGainDiff() => Interlocked.Increment(ref GainDiff);
        public void AddGainNear() => Interlocked.Increment(ref GainNear);
        public void AddCoverPresenceDiff() => Interlocked.Increment(ref CoverPresenceDiff);
        public void AddCoverBytesEqual() => Interlocked.Increment(ref CoverBytesEqual);
        public void AddCoverBothEmpty() => Interlocked.Increment(ref CoverBothEmpty);
        public void AddCoverPixelSame() => Interlocked.Increment(ref CoverPixelSame);
        public void AddCoverDiff() => Interlocked.Increment(ref CoverDiff);
        public void AddBaselineMissing() => Interlocked.Increment(ref BaselineMissing);
        public void AddBaselineInvalid() => Interlocked.Increment(ref BaselineInvalid);
    }

    public sealed class ScanWarning
    {
        public int FileIndex;
        public string Line;
    }

    public sealed class ScanProgressSnapshot
    {
        public int Total;
        public int Completed;
        public int Skipped;
        public int Warnings;
        public int Errors;
        public int Written;
        public int Lyrics;

        public string CurrentPath = "";
        public string CurrentTitle = "";
        public string CurrentSubtitle = "";
        public double CurrentGainDb;
        public string CurrentFormat = "";
        public bool CurrentHasCover;
        public byte[] CurrentCoverJpeg;

        public TimeSpan Elapsed;
    }

    public sealed class ScanRunResult
    {
        public ScanOptions Options;
        public ScanStatistics Statistics = new ScanStatistics();
        public List<ScanWarning> OrderedWarnings = new List<ScanWarning>();
        public List<string> CompareDetails = new List<string>();
        public List<FileScanResult> Failures = new List<FileScanResult>();
        public string ScanLogText = "";
        public string CompareReportText = "";
        public string ScanLogPath = "";
        public string CompareReportPath = "";
        public TimeSpan Elapsed;
        public bool Cancelled;
    }
}
