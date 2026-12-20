using System;
using System.IO;
using NightPlayerNanoInfoScanner.Core.Id3;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    /// <summary>
    /// AAC（ADTS 裸流）：标签通常只在文件头的 ID3v2（TIT2/TPE1/TALB/APIC/TXXX）里；
    /// 没有 ID3 时就是纯音频，回退文件名/默认值。
    /// </summary>
    public sealed class AacTagReader : IAudioTagReader
    {
        public string Extension => ".aac";
        public string FormatName => "AAC";

        private const int MaxPictures = 8;

        public AudioTagInfo Read(string filePath)
        {
            var info = new AudioTagInfo { FormatName = FormatName };

            using (var stream = new FileStream(filePath, FileMode.Open, FileAccess.Read,
                       FileShare.ReadWrite | FileShare.Delete, 64 * 1024, FileOptions.SequentialScan))
            {
                var header = new byte[12];
                int read = ReadUpTo(stream, header, 12);

                if (read < 3 || header[0] != (byte)'I' || header[1] != (byte)'D' || header[2] != (byte)'3')
                {
                    info.Notes.Add("ADTS 裸流无 ID3 标签");
                    return info;
                }

                stream.Position = 0;
                Id3v2Tag tag = Id3v2Parser.TryReadFromStream(stream);
                if (tag == null)
                {
                    return info;
                }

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
            var apic = tag.GetFrames("APIC");
            for (int i = 0; i < apic.Count && info.Pictures.Count < MaxPictures; i++)
            {
                var picture = Id3Text.ParsePicture(apic[i], v22: false);
                if (picture != null && picture.Data != null && picture.Data.Length > 0)
                {
                    info.Pictures.Add(picture);
                }
            }

            var pic = tag.GetFrames("PIC");
            for (int i = 0; i < pic.Count && info.Pictures.Count < MaxPictures; i++)
            {
                var picture = Id3Text.ParsePicture(pic[i], v22: true);
                if (picture != null && picture.Data != null && picture.Data.Length > 0)
                {
                    info.Pictures.Add(picture);
                }
            }
        }

        private static int ReadUpTo(Stream stream, byte[] buffer, int count)
        {
            int read = 0;
            while (read < count)
            {
                int n = stream.Read(buffer, read, count - read);
                if (n <= 0)
                {
                    break;
                }
                read += n;
            }
            return read;
        }
    }
}
