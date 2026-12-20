using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using NightPlayerNanoInfoScanner.Core.Lyrics;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Core.Id3
{
    /// <summary>
    /// 从 ID3v2 标签提取内嵌歌词：
    /// - SYLT / SLT（同步歌词，时间戳为毫秒）：逐条转成 LRC 的 `[mm:ss.xx]`；
    /// - USLT / ULT（非同步歌词）：很多标签编辑器会把整份 LRC 文本直接存进 USLT，
    ///   所以只要文本里带时间标签就能直接用；
    /// - TXXX:LYRICS / UNSYNCEDLYRICS 等自定义帧兜底。
    ///
    /// 多条歌词帧时的取舍：优先“带时间标签”的、再优先中文（chi/zho/cmn），最后按帧顺序。
    /// 没有时间标签的歌词会原样交给扫描器，由扫描器统一警告并跳过（固件只显示同步歌词）。
    /// </summary>
    public static class Id3Lyrics
    {
        /// <summary>自定义文本帧里常见的歌词键名（大小写不敏感）。</summary>
        private static readonly string[] TxxxLyricsKeys =
        {
            "LYRICS", "LYRIC", "UNSYNCEDLYRICS", "UNSYNCED LYRICS",
            "SYNCEDLYRICS", "SYNCED LYRICS",
        };

        public static void Apply(Id3v2Tag tag, AudioTagInfo info)
        {
            if (tag == null || info == null || !string.IsNullOrEmpty(info.LyricsText))
            {
                return;
            }

            var candidates = new List<Candidate>();

            // 同步歌词优先尝试：v2.2 是 SLT，v2.3/2.4 是 SYLT
            foreach (var payload in tag.GetFrames("SLT"))
            {
                AddSylt(payload, candidates, info);
            }
            foreach (var payload in tag.GetFrames("SYLT"))
            {
                AddSylt(payload, candidates, info);
            }

            // 非同步歌词：v2.2 是 ULT，v2.3/2.4 是 USLT
            foreach (var payload in tag.GetFrames("ULT"))
            {
                AddUslt(payload, "ULT", candidates);
            }
            foreach (var payload in tag.GetFrames("USLT"))
            {
                AddUslt(payload, "USLT", candidates);
            }

            AddTxxx(tag, candidates);

            Candidate best = PickBest(candidates);
            if (best != null)
            {
                info.LyricsText = best.Text;
                info.LyricsSource = best.Source;
            }
        }

        private static void AddUslt(byte[] payload, string frameId, List<Candidate> candidates)
        {
            if (!TryParseUslt(payload, out string text, out string language))
            {
                return;
            }

            candidates.Add(new Candidate
            {
                Text = text,
                Source = BuildSource(frameId, language),
                Timed = LrcText.HasTimeTag(text),
                PreferredLanguage = IsPreferredLanguage(language),
            });
        }

        private static void AddSylt(byte[] payload, List<Candidate> candidates, AudioTagInfo info)
        {
            if (!TryParseSylt(payload, out string lrc, out string language, out string note))
            {
                if (!string.IsNullOrEmpty(note))
                {
                    info.Notes.Add(note);
                }
                return;
            }

            candidates.Add(new Candidate
            {
                Text = lrc,
                Source = BuildSource("SYLT", language),
                Timed = true,
                PreferredLanguage = IsPreferredLanguage(language),
            });
        }

        private static void AddTxxx(Id3v2Tag tag, List<Candidate> candidates)
        {
            foreach (var payload in tag.GetFrames("TXXX"))
            {
                foreach (var pair in Id3Text.ParseUserText(payload))
                {
                    string key = (pair.Key ?? "").Trim();
                    if (!IsLyricsKey(key) || string.IsNullOrWhiteSpace(pair.Value))
                    {
                        continue;
                    }

                    candidates.Add(new Candidate
                    {
                        Text = pair.Value,
                        Source = "TXXX:" + key,
                        Timed = LrcText.HasTimeTag(pair.Value),
                        PreferredLanguage = false,
                    });
                }
            }
        }

        private static bool IsLyricsKey(string key)
        {
            foreach (string known in TxxxLyricsKeys)
            {
                if (string.Equals(key, known, StringComparison.OrdinalIgnoreCase))
                {
                    return true;
                }
            }
            return false;
        }

        /// <summary>
        /// 取“最有用”的一条：带时间标签 &gt; 中文 &gt; 帧顺序。
        /// 都带/都不带时间标签时，先把中文那条挑出来（曲库里常见 chi + eng 两份）。
        /// </summary>
        private static Candidate PickBest(List<Candidate> candidates)
        {
            Candidate best = null;
            int bestScore = -1;
            foreach (var candidate in candidates)
            {
                int score = (candidate.Timed ? 2 : 0) + (candidate.PreferredLanguage ? 1 : 0);
                if (score > bestScore)
                {
                    best = candidate;
                    bestScore = score;
                }
            }
            return best;
        }

        /// <summary>
        /// USLT/ULT：编码(1) + 语言(3) + 内容描述（编码相关的 NUL 结尾）+ 歌词正文。
        /// </summary>
        private static bool TryParseUslt(byte[] payload, out string text, out string language)
        {
            text = "";
            language = "";
            if (payload == null || payload.Length < 5)
            {
                return false;
            }

            byte encoding = payload[0];
            language = SanitizeLanguage(Id3v2Parser.Ascii(payload, 1, 3));

            int descriptorEnd = FindTerminator(payload, 4, encoding);
            if (descriptorEnd < 0)
            {
                return false;
            }

            int textStart = descriptorEnd + (IsUtf16(encoding) ? 2 : 1);
            if (textStart >= payload.Length)
            {
                return false;
            }

            text = Id3Text.Decode(encoding, payload, textStart, payload.Length - textStart);
            text = CleanLyricsText(text);
            return text.Length > 0;
        }

        /// <summary>
        /// SYLT：编码(1) + 语言(3) + 时间格式(1) + 内容类型(1) + 内容描述 + 重复的
        /// "文本（NUL 结尾）+ uint32 时间戳"。时间格式 2 = 毫秒（可转 LRC），
        /// 1 = MPEG 帧序号（脱离帧头无法换算，跳过）。
        /// </summary>
        private static bool TryParseSylt(byte[] payload, out string lrc, out string language, out string note)
        {
            lrc = "";
            language = "";
            note = "";
            if (payload == null || payload.Length < 7)
            {
                return false;
            }

            byte encoding = payload[0];
            language = SanitizeLanguage(Id3v2Parser.Ascii(payload, 1, 3));
            byte timeFormat = payload[4];
            byte contentType = payload[5];

            if (contentType != 0 && contentType != 1)
            {
                note = "SYLT 内容类型不是歌词（content type=" + contentType + "）";
                return false;
            }

            if (timeFormat != 2)
            {
                note = "SYLT 时间戳为 MPEG 帧序号（format=1），暂时无法转换成 LRC";
                return false;
            }

            int descriptorEnd = FindTerminator(payload, 6, encoding);
            if (descriptorEnd < 0)
            {
                return false;
            }

            int pos = descriptorEnd + (IsUtf16(encoding) ? 2 : 1);
            var entries = new List<SyltEntry>();
            int guard = 0;

            while (pos < payload.Length && guard++ < 20000)
            {
                int textEnd = FindTerminator(payload, pos, encoding);
                if (textEnd < 0)
                {
                    break;
                }

                string text = Id3Text.Decode(encoding, payload, pos, textEnd - pos);
                // SYLT 的一个事件可能塞了多行；压成一行，避免产生没有时间标签的残行
                text = CleanLyricsText(text)
                    .Replace('\r', ' ')
                    .Replace('\n', ' ')
                    .Replace("  ", " ")
                    .Trim();
                pos = textEnd + (IsUtf16(encoding) ? 2 : 1);

                if (pos + 4 > payload.Length)
                {
                    break;
                }

                int timestamp = (payload[pos] << 24) | (payload[pos + 1] << 16) |
                                (payload[pos + 2] << 8) | payload[pos + 3];
                pos += 4;

                if (timestamp < 0)
                {
                    break;
                }

                // 末尾常用一个空文本 + 0 时间戳做终止符
                if (text.Length == 0)
                {
                    continue;
                }

                entries.Add(new SyltEntry { Timestamp = timestamp, Text = text });
            }

            if (entries.Count == 0)
            {
                return false;
            }

            // 时间戳偶尔乱序；OrderBy 是稳定排序，同一时刻的多条保持原顺序
            var builder = new StringBuilder();
            foreach (var entry in entries.OrderBy(e => e.Timestamp))
            {
                builder.Append(LrcText.FormatTimeTag(entry.Timestamp))
                       .Append(entry.Text)
                       .Append('\n');
            }
            lrc = builder.ToString();
            return true;
        }

        private static int FindTerminator(byte[] data, int start, byte encoding)
        {
            if (start >= data.Length)
            {
                return -1;
            }

            if (IsUtf16(encoding))
            {
                return Id3Text.FindUtf16Terminator(data, start, data.Length);
            }

            return Array.IndexOf(data, (byte)0, start);
        }

        private static string CleanLyricsText(string text)
        {
            if (string.IsNullOrEmpty(text))
            {
                return "";
            }

            // 去掉 BOM、NUL 填充与首尾空白（USLT 正文里通常以 NUL 补齐）
            int nul = text.IndexOf('\0');
            if (nul >= 0)
            {
                text = text.Substring(0, nul);
            }
            return text.Replace("\uFEFF", "").Trim('\r', '\n', ' ', '\t');
        }

        private static bool IsUtf16(byte encoding)
        {
            return encoding == 1 || encoding == 2;
        }

        private static string BuildSource(string frameId, string language)
        {
            return string.IsNullOrEmpty(language) ? frameId : frameId + ":" + language;
        }

        private static string SanitizeLanguage(string language)
        {
            if (string.IsNullOrEmpty(language))
            {
                return "";
            }

            var builder = new StringBuilder(3);
            foreach (char c in language)
            {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                {
                    builder.Append(c);
                }
                if (builder.Length == 3)
                {
                    break;
                }
            }
            return builder.ToString();
        }

        private static bool IsPreferredLanguage(string language)
        {
            if (string.IsNullOrEmpty(language))
            {
                return false;
            }
            string value = language.ToLowerInvariant();
            return value == "chi" || value == "zho" || value == "cmn" || value == "zh";
        }

        private sealed class Candidate
        {
            public string Text;
            public string Source;
            public bool Timed;
            public bool PreferredLanguage;
        }

        private sealed class SyltEntry
        {
            public int Timestamp;
            public string Text;
        }
    }
}
