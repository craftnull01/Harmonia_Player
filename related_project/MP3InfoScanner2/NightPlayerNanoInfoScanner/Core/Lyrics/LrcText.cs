using System;
using System.Text;
using System.Text.RegularExpressions;

namespace NightPlayerNanoInfoScanner.Core.Lyrics
{
    /// <summary>
    /// LRC 文本处理：识别时间标签、统一换行、按固件上限截断。
    ///
    /// 固件（main/core/music/lyrics.c）只接受带时间标签的 LRC：
    /// - 单行上限 512 字符 / 2048 字节（超出截断，不影响整份歌词）；
    /// - 整个文件上限 256 KB、8192 条，超限直接判为“无效歌词”。
    /// 所以工具写盘前要做同样的检查，没有时间标签的歌词直接跳过。
    /// </summary>
    public static class LrcText
    {
        /// <summary>与固件 LYRICS_MAX_FILE_BYTES 一致。</summary>
        public const int MaxFileBytes = 256 * 1024;

        /// <summary>与固件 LYRICS_MAX_ENTRIES 一致。</summary>
        public const int MaxEntries = 8192;

        /// <summary>
        /// 时间标签：[mm:ss] / [mm:ss.x] / [mm:ss.xx] / [mm:ss.xxx] / [mm:ss:xx]。
        /// 与固件 parse_time_tag 的宽松度保持一致（分钟 1~3 位、秒 1~2 位）。
        /// </summary>
        private static readonly Regex TimeTagRegex =
            new Regex(@"\[\d{1,3}:\d{1,2}(?:[.:]\d{1,3})?\]", RegexOptions.Compiled);

        /// <summary>文本里是否至少有一个可识别的时间标签。</summary>
        public static bool HasTimeTag(string text)
        {
            return !string.IsNullOrEmpty(text) && TimeTagRegex.IsMatch(text);
        }

        /// <summary>
        /// 统一成固件友好的形态：去掉 BOM / NUL，CRLF、CR 换成 LF，末尾补一个换行。
        /// （固件同时支持 LF 与 CRLF，这里统一成 LF 只为让产物稳定、便于对比。）
        /// </summary>
        public static string Normalize(string raw)
        {
            if (string.IsNullOrEmpty(raw))
            {
                return "";
            }

            string text = raw.Replace("\uFEFF", "").Replace("\0", "");
            text = text.Replace("\r\n", "\n").Replace('\r', '\n');
            text = text.Trim('\n');
            return text.Length == 0 ? "" : text + "\n";
        }

        /// <summary>
        /// 按固件上限截断（256 KB / 8192 条），只按整行切，不会切坏多字节字符。
        /// 返回的文本仍然以 LF 结尾。
        /// </summary>
        public static string ClampToFirmwareLimits(string lrc, out bool truncated)
        {
            truncated = false;
            if (string.IsNullOrEmpty(lrc))
            {
                return lrc ?? "";
            }

            var builder = new StringBuilder(Math.Min(lrc.Length, MaxFileBytes));
            int bytes = 0;
            int entries = 0;

            foreach (string line in lrc.Split('\n'))
            {
                if (line.Length == 0)
                {
                    continue; // 末尾换行 / 空行：固件会忽略，不必写入
                }

                int lineBytes = Encoding.UTF8.GetByteCount(line) + 1; // + LF
                if (bytes + lineBytes > MaxFileBytes)
                {
                    truncated = true;
                    break;
                }

                int tagCount = TimeTagRegex.Matches(line).Count;
                if (tagCount > 0)
                {
                    // 一行可能有多个时间标签（双语歌词偶见），固件按标签数计条目
                    if (entries + tagCount > MaxEntries)
                    {
                        truncated = true;
                        break;
                    }
                    entries += tagCount;
                }

                builder.Append(line).Append('\n');
                bytes += lineBytes;
            }

            return builder.ToString();
        }

        /// <summary>把毫秒格式化成 `[mm:ss.xx]`（两位厘秒，标准 LRC 写法）。</summary>
        public static string FormatTimeTag(int milliseconds)
        {
            if (milliseconds < 0)
            {
                milliseconds = 0;
            }

            long centiseconds = milliseconds / 10;
            long minutes = centiseconds / 6000;
            int seconds = (int)((centiseconds / 100) % 60);
            int cs = (int)(centiseconds % 100);
            return "[" + minutes.ToString("00") + ":" + seconds.ToString("00") + "." + cs.ToString("00") + "]";
        }
    }
}
