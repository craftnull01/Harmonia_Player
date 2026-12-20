using System;
using System.IO;
using NightPlayerNanoInfoScanner.Core.Id3;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Tags;
using NightPlayerNanoInfoScanner.Core.Util;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    /// <summary>
    /// FLAC：fLaC + 元数据块。读 VORBIS_COMMENT（标题/艺术家/专辑/ReplayGain）与 PICTURE（封面）。
    /// 部分文件在 FLAC 前带 ID3v2，这里也兼容。
    /// </summary>
    public sealed class FlacTagReader : IAudioTagReader
    {
        public string Extension => ".flac";
        public string FormatName => "FLAC";

        private const int MaxMetadataBlock = 32 * 1024 * 1024;
        private const int MaxPictures = 8;

        public AudioTagInfo Read(string filePath)
        {
            var info = new AudioTagInfo { FormatName = FormatName };

            using (var stream = new FileStream(filePath, FileMode.Open, FileAccess.Read,
                       FileShare.ReadWrite | FileShare.Delete, 64 * 1024, FileOptions.SequentialScan))
            {
                Id3v2Tag leadingId3 = null;
                var marker = new byte[4];
                if (!ReadExactly(stream, marker, 4))
                {
                    return info;
                }

                if (marker[0] == (byte)'I' && marker[1] == (byte)'D' && marker[2] == (byte)'3')
                {
                    stream.Position = 0;
                    try
                    {
                        leadingId3 = Id3v2Parser.TryReadFromStream(stream);
                    }
                    catch
                    {
                        leadingId3 = null;
                    }
                    if (!ReadExactly(stream, marker, 4))
                    {
                        return info;
                    }
                }

                if (marker[0] != (byte)'f' || marker[1] != (byte)'L' ||
                    marker[2] != (byte)'a' || marker[3] != (byte)'C')
                {
                    info.Notes.Add("不是 FLAC 容器");
                    return info;
                }

                ReadMetadataBlocks(stream, info);

                if (leadingId3 != null)
                {
                    info.HasAnyTag = true;
                    info.Id3Version = leadingId3.MajorVersion;
                    if (string.IsNullOrWhiteSpace(info.Title))
                    {
                        info.Title = Id3Text.DecodeTextFrame(leadingId3.GetFirstFrame("TIT2"));
                    }
                    if (string.IsNullOrWhiteSpace(info.Artist))
                    {
                        info.Artist = Id3Text.DecodeTextFrame(leadingId3.GetFirstFrame("TPE1"));
                    }
                    if (string.IsNullOrWhiteSpace(info.Album))
                    {
                        info.Album = Id3Text.DecodeTextFrame(leadingId3.GetFirstFrame("TALB"));
                    }
                    if (!info.ReplayGainDb.HasValue &&
                        Id3Text.TryParseReplayGain(leadingId3.GetFrames("TXXX"), out double id3Gain, out string id3Raw))
                    {
                        info.ReplayGainDb = id3Gain;
                        info.ReplayGainRaw = id3Raw;
                    }

                    Id3Lyrics.Apply(leadingId3, info);
                }
            }

            return info;
        }

        private static void ReadMetadataBlocks(Stream stream, AudioTagInfo info)
        {
            while (true)
            {
                var header = new byte[4];
                if (!ReadExactly(stream, header, 4))
                {
                    break;
                }

                bool last = (header[0] & 0x80) != 0;
                int type = header[0] & 0x7F;
                int length = (header[1] << 16) | (header[2] << 8) | header[3];

                if (length < 0 || length > MaxMetadataBlock)
                {
                    break;
                }

                if (type == 4) // VORBIS_COMMENT
                {
                    var block = new byte[length];
                    if (!ReadExactly(stream, block, length))
                    {
                        break;
                    }
                    var comment = VorbisComment.Parse(block, 0, block.Length);
                    info.HasAnyTag = true;
                    info.Title = comment.Get("TITLE");
                    info.Artist = comment.Get("ARTIST");
                    info.Album = comment.Get("ALBUM");

                    string gain = comment.Get("REPLAYGAIN_TRACK_GAIN");
                    if (!string.IsNullOrWhiteSpace(gain) && ReplayGainText.TryParseDb(gain, out double gainDb))
                    {
                        info.ReplayGainDb = gainDb;
                        info.ReplayGainRaw = gain.Trim();
                    }

                    VorbisLyrics.Apply(comment, info);

                    AddCommentPictures(info, comment);
                }
                else if (type == 6) // PICTURE
                {
                    var block = new byte[length];
                    if (!ReadExactly(stream, block, length))
                    {
                        break;
                    }
                    if (info.Pictures.Count < MaxPictures)
                    {
                        var picture = FlacPicture.Parse(block, 0, block.Length);
                        if (picture != null && picture.Data != null && picture.Data.Length > 0)
                        {
                            info.Pictures.Add(picture);
                        }
                    }
                    info.HasAnyTag = true;
                }
                else
                {
                    if (stream.CanSeek)
                    {
                        stream.Seek(length, SeekOrigin.Current);
                    }
                    else
                    {
                        var discard = new byte[length];
                        if (!ReadExactly(stream, discard, length))
                        {
                            break;
                        }
                    }
                }

                if (last)
                {
                    break;
                }
            }
        }

        private static void AddCommentPictures(AudioTagInfo info, VorbisComment comment)
        {
            foreach (string base64 in comment.GetAll("METADATA_BLOCK_PICTURE"))
            {
                if (info.Pictures.Count >= MaxPictures)
                {
                    return;
                }
                var picture = FlacPicture.ParseBase64(base64);
                if (picture != null && picture.Data != null && picture.Data.Length > 0)
                {
                    info.Pictures.Add(picture);
                }
            }
        }

        private static bool ReadExactly(Stream stream, byte[] buffer, int count)
        {
            int read = 0;
            while (read < count)
            {
                int n = stream.Read(buffer, read, count - read);
                if (n <= 0)
                {
                    return false;
                }
                read += n;
            }
            return true;
        }
    }
}
