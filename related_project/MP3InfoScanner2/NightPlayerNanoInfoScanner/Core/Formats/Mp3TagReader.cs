using System;
using System.IO;
using NightPlayerNanoInfoScanner.Core.Id3;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    /// <summary>MP3：ID3v2（2.2/2.3/2.4）为主，ID3v1 兜底；封面取 APIC/PIC。</summary>
    public sealed class Mp3TagReader : IAudioTagReader
    {
        public string Extension => ".mp3";
        public string FormatName => "MP3";

        private const int MaxPictures = 8;

        public AudioTagInfo Read(string filePath)
        {
            var info = new AudioTagInfo { FormatName = FormatName };

            using (var stream = new FileStream(filePath, FileMode.Open, FileAccess.Read,
                       FileShare.ReadWrite | FileShare.Delete, 64 * 1024, FileOptions.SequentialScan))
            {
                Id3v2Tag tag = null;
                try
                {
                    tag = Id3v2Parser.TryReadFromStream(stream);
                }
                catch (Exception ex)
                {
                    info.Notes.Add("ID3v2 读取失败：" + ex.Message);
                }

                string v1Title = "", v1Artist = "", v1Album = "";
                bool hasV1;
                try
                {
                    // ID3v1 与 ID3v2 可能同时存在；无 v2 字段时用 v1 补齐
                    hasV1 = Id3v1Reader.TryRead(stream, out v1Title, out v1Artist, out v1Album);
                }
                catch
                {
                    hasV1 = false;
                }

                if (tag != null)
                {
                    info.Id3Version = tag.MajorVersion;
                    info.HasAnyTag = true;

                    string title = Id3Text.DecodeTextFrame(GetFirst(tag, "TIT2", "TT2"));
                    string artist = Id3Text.DecodeTextFrame(GetFirst(tag, "TPE1", "TP1"));
                    string album = Id3Text.DecodeTextFrame(GetFirst(tag, "TALB", "TAL"));

                    info.Title = title;
                    info.Artist = artist;
                    info.Album = album;

                    if (Id3Text.TryParseReplayGain(tag.GetFrames("TXXX"), out double gain, out string raw))
                    {
                        info.ReplayGainDb = gain;
                        info.ReplayGainRaw = raw;
                    }

                    // 内嵌歌词：SYLT（同步）/ USLT（常直接存整份 LRC）/ TXXX:LYRICS
                    Id3Lyrics.Apply(tag, info);

                    AddPictures(info, tag);
                }

                if (hasV1)
                {
                    info.HasAnyTag = true;
                    if (string.IsNullOrWhiteSpace(info.Title)) info.Title = v1Title;
                    if (string.IsNullOrWhiteSpace(info.Artist)) info.Artist = v1Artist;
                    if (string.IsNullOrWhiteSpace(info.Album)) info.Album = v1Album;
                }
            }

            return info;
        }

        private static byte[] GetFirst(Id3v2Tag tag, params string[] ids)
        {
            foreach (string id in ids)
            {
                var frame = tag.GetFirstFrame(id);
                if (frame != null && frame.Length > 0)
                {
                    return frame;
                }
            }
            return null;
        }

        private static void AddPictures(AudioTagInfo info, Id3v2Tag tag)
        {
            // v2.3/2.4：APIC；v2.2：PIC
            var apicFrames = tag.GetFrames("APIC");
            for (int i = 0; i < apicFrames.Count && info.Pictures.Count < MaxPictures; i++)
            {
                var picture = Id3Text.ParsePicture(apicFrames[i], v22: false);
                if (picture != null && picture.Data != null && picture.Data.Length > 0)
                {
                    info.Pictures.Add(picture);
                }
            }

            var picFrames = tag.GetFrames("PIC");
            for (int i = 0; i < picFrames.Count && info.Pictures.Count < MaxPictures; i++)
            {
                var picture = Id3Text.ParsePicture(picFrames[i], v22: true);
                if (picture != null && picture.Data != null && picture.Data.Length > 0)
                {
                    info.Pictures.Add(picture);
                }
            }
        }
    }
}
