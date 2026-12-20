using System;
using NightPlayerNanoInfoScanner.Core.Lyrics;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Core.Tags
{
    /// <summary>
    /// FLAC / OGG 的 Vorbis comment 歌词字段。常见键名：
    /// `LYRICS`（很多标签编辑器直接存整份 LRC）、`UNSYNCEDLYRICS`、`SYNCEDLYRICS`、`LYRIC`。
    /// 取值规则同 ID3：优先带时间标签的，其次中文，最后按出现顺序。
    /// </summary>
    public static class VorbisLyrics
    {
        private static readonly string[] Keys =
        {
            "SYNCEDLYRICS", "LYRICS", "UNSYNCEDLYRICS", "LYRIC",
        };

        public static void Apply(VorbisComment comment, AudioTagInfo info)
        {
            if (comment == null || info == null || !string.IsNullOrEmpty(info.LyricsText))
            {
                return;
            }

            Candidate best = null;
            int bestScore = -1;
            foreach (string key in Keys)
            {
                foreach (string value in comment.GetAll(key))
                {
                    if (string.IsNullOrWhiteSpace(value))
                    {
                        continue;
                    }

                    bool timed = LrcText.HasTimeTag(value);
                    string language = FirstLanguage(comment);
                    int score = (timed ? 2 : 0) + (IsPreferredLanguage(language) ? 1 : 0);
                    if (score > bestScore)
                    {
                        best = new Candidate { Text = value, Source = "VORBIS:" + key };
                        bestScore = score;
                    }
                }
            }

            if (best != null)
            {
                info.LyricsText = best.Text;
                info.LyricsSource = best.Source;
            }
        }

        /// <summary>Vorbis comment 没有逐条语言字段；借用 LANGUAGE 标签做中文优先。</summary>
        private static string FirstLanguage(VorbisComment comment)
        {
            string language = comment.Get("LANGUAGE");
            return language == null ? "" : language.Trim();
        }

        private static bool IsPreferredLanguage(string language)
        {
            if (string.IsNullOrEmpty(language))
            {
                return false;
            }
            string value = language.ToLowerInvariant();
            return value.StartsWith("chi") || value.StartsWith("zho") ||
                   value.StartsWith("cmn") || value.StartsWith("zh");
        }

        private sealed class Candidate
        {
            public string Text;
            public string Source;
        }
    }
}
