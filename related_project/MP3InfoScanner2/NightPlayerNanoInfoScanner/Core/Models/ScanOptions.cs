using System;
using System.Collections.Generic;

namespace NightPlayerNanoInfoScanner.Core.Models
{
    public enum ScanMode
    {
        /// <summary>扫描并写 .npd（增量；勾选全量则覆盖）。</summary>
        ScanAndSave,

        /// <summary>只体检标签/封面，不写任何文件。</summary>
        CheckOnly,

        /// <summary>与已有基线 .npd 逐项对比，不写任何文件。</summary>
        Compare,

        /// <summary>只从标签提取内嵌歌词写成 .ecov 下的 .lrc，不写 .npd、不做封面处理。</summary>
        LyricsOnly,
    }

    public sealed class ScanOptions
    {
        public string LibraryRoot;
        public string OutputRoot;
        public string BaselineRoot;
        public ScanMode Mode = ScanMode.ScanAndSave;

        /// <summary>忽略时间戳，重扫全部文件。</summary>
        public bool Force;

        /// <summary>
        /// “扫描并保存”时是否顺带提取内嵌歌词（USLT/SYLT、Vorbis LYRICS、MP4 ©lyr）。
        /// 只在 .npd 需要生成/重写（即文件没有被增量跳过）时才检查歌词；
        /// “只提取歌词”模式忽略此开关（永远提取）。
        /// </summary>
        public bool ExtractLyrics = true;

        /// <summary>允许的扩展名（小写，含点）。与 TagReaderRegistry 注册的读取器保持一致。</summary>
        public HashSet<string> Extensions = new HashSet<string>(StringComparer.OrdinalIgnoreCase)
        {
            ".mp3", ".wav", ".ogg", ".flac", ".m4a", ".aac",
        };

        /// <summary>对比模式：是否连封面像素一起核对（更慢）。</summary>
        public bool VerifyCoverPixels = true;

        public bool WriteScanLog = true;

        /// <summary>可选：把扫描日志（含 WARN 行）写到指定文件；默认写 &lt;输出目录&gt;\scanlog.txt。</summary>
        public string ScanLogPath;

        /// <summary>可选：把对比报告写到指定文件。</summary>
        public string ReportPath;

        /// <summary>逐文件写入信息级日志（排查用；默认只记警告/错误）。</summary>
        public bool VerboseLog;

        /// <summary>并行度。默认 1（与原版一致：递归 + 串行）；调大可加快但会打乱顺序。</summary>
        public int MaxDegreeOfParallelism = 1;
    }

    public enum LogLevel
    {
        Info,
        Success,
        Warning,
        Error,
    }

    public sealed class ScanLogEntry
    {
        public LogLevel Level;
        public string Message;
        public DateTime Time;
        public int FileIndex = -1;

        public string TimeText => Time.ToString("HH:mm:ss");

        public ScanLogEntry(LogLevel level, string message, int fileIndex = -1)
        {
            Level = level;
            Message = message;
            Time = DateTime.Now;
            FileIndex = fileIndex;
        }
    }
}
