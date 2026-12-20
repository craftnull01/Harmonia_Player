using System;
using System.Collections.Generic;
using System.IO;
using NightPlayerNanoInfoScanner.Core.Id3;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Wav;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    /// <summary>
    /// WAV：优先读文件内嵌的 "ID3 " 块（多数现代工具在 data 之后写 ID3v2），
    /// 其次读 RIFF LIST/INFO（INAM/IART/IPRD）。
    /// </summary>
    public sealed class WavTagReader : IAudioTagReader
    {
        public string Extension => ".wav";
        public string FormatName => "WAV";

        private const int MaxPictures = 8;

        public AudioTagInfo Read(string filePath)
        {
            var info = new AudioTagInfo { FormatName = FormatName };

            using (var stream = new FileStream(filePath, FileMode.Open, FileAccess.Read,
                       FileShare.ReadWrite | FileShare.Delete, 64 * 1024, FileOptions.RandomAccess))
            {
                RiffTagData riff;
                try
                {
                    riff = RiffReader.TryRead(stream);
                }
                catch (Exception ex)
                {
                    info.Notes.Add("RIFF 读取失败：" + ex.Message);
                    return info;
                }

                if (riff == null)
                {
                    info.Notes.Add("不是 RIFF/WAVE 容器");
                    return info;
                }

                if (!string.IsNullOrEmpty(riff.AudioFormat))
                {
                    info.FormatName = riff.AudioFormat;
                }

                string infoTitle = "", infoArtist = "", infoAlbum = "";
                if (riff.Info.TryGetValue("INAM", out string inam)) infoTitle = inam;
                if (riff.Info.TryGetValue("IART", out string iart)) infoArtist = iart;
                if (riff.Info.TryGetValue("IPRD", out string iprd)) infoAlbum = iprd;

                if (riff.Info.Count > 0)
                {
                    info.HasAnyTag = true;
                }

                if (riff.Id3Tag != null)
                {
                    var tag = riff.Id3Tag;
                    info.HasAnyTag = true;
                    info.Id3Version = tag.MajorVersion;

                    info.Title = Id3Text.DecodeTextFrame(GetFirst(tag, "TIT2", "TT2"));
                    info.Artist = Id3Text.DecodeTextFrame(GetFirst(tag, "TPE1", "TP1"));
                    info.Album = Id3Text.DecodeTextFrame(GetFirst(tag, "TALB", "TAL"));

                    if (Id3Text.TryParseReplayGain(tag.GetFrames("TXXX"), out double gain, out string raw))
                    {
                        info.ReplayGainDb = gain;
                        info.ReplayGainRaw = raw;
                    }

                    Id3Lyrics.Apply(tag, info);

                    AddPictures(info, tag);
                }

                // ID3 缺字段时用 INFO 补齐
                if (string.IsNullOrWhiteSpace(info.Title)) info.Title = infoTitle;
                if (string.IsNullOrWhiteSpace(info.Artist)) info.Artist = infoArtist;
                if (string.IsNullOrWhiteSpace(info.Album)) info.Album = infoAlbum;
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
