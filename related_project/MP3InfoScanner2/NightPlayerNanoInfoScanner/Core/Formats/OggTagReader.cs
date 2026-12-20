using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Tags;
using NightPlayerNanoInfoScanner.Core.Util;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    /// <summary>
    /// OGG（Vorbis / Opus）：解析 Ogg 页 → 取出 comment 包 → Vorbis comment。
    /// 封面在 comment 的 METADATA_BLOCK_PICTURE（base64 FLAC PICTURE）里。
    /// </summary>
    public sealed class OggTagReader : IAudioTagReader
    {
        public string Extension => ".ogg";
        public string FormatName => "OGG";

        private const int MaxScanBytes = 16 * 1024 * 1024;
        private const int MaxPictures = 8;

        public AudioTagInfo Read(string filePath)
        {
            var info = new AudioTagInfo { FormatName = FormatName };

            byte[] data;
            using (var stream = new FileStream(filePath, FileMode.Open, FileAccess.Read,
                       FileShare.ReadWrite | FileShare.Delete, 64 * 1024, FileOptions.SequentialScan))
            {
                int length = (int)Math.Min(stream.Length, MaxScanBytes);
                data = new byte[length];
                int read = 0;
                while (read < length)
                {
                    int n = stream.Read(data, read, length - read);
                    if (n <= 0)
                    {
                        break;
                    }
                    read += n;
                }
                if (read < length)
                {
                    Array.Resize(ref data, read);
                }
            }

            VorbisComment comment = FindCommentPacket(data);
            if (comment == null)
            {
                info.Notes.Add("未找到 Ogg comment 包");
                return info;
            }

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

            AddPictures(info, comment);
            return info;
        }

        private static VorbisComment FindCommentPacket(byte[] data)
        {
            var streams = ReadPackets(data);
            foreach (var stream in streams.Values)
            {
                foreach (var packet in stream)
                {
                    if (packet.Length > 7 && packet[0] == 0x03 &&
                        packet[1] == (byte)'v' && packet[2] == (byte)'o' && packet[3] == (byte)'r' &&
                        packet[4] == (byte)'b' && packet[5] == (byte)'i' && packet[6] == (byte)'s')
                    {
                        return VorbisComment.Parse(packet, 7, packet.Length - 7);
                    }
                    if (packet.Length > 8 &&
                        packet[0] == (byte)'O' && packet[1] == (byte)'p' && packet[2] == (byte)'u' &&
                        packet[3] == (byte)'s' && packet[4] == (byte)'T' && packet[5] == (byte)'a' &&
                        packet[6] == (byte)'g' && packet[7] == (byte)'s')
                    {
                        return VorbisComment.Parse(packet, 8, packet.Length - 8);
                    }
                }
            }
            return null;
        }

        /// <summary>解析 Ogg 页，按逻辑流（serial）重组包；不跨流的 lacing 混在一起。</summary>
        private static Dictionary<int, List<byte[]>> ReadPackets(byte[] data)
        {
            var result = new Dictionary<int, List<byte[]>>();
            var pending = new Dictionary<int, MemoryStream>();

            int pos = 0;
            while (pos + 27 <= data.Length)
            {
                if (data[pos] != (byte)'O' || data[pos + 1] != (byte)'g' ||
                    data[pos + 2] != (byte)'g' || data[pos + 3] != (byte)'S')
                {
                    break;
                }

                int serial = data[pos + 14] | (data[pos + 15] << 8) | (data[pos + 16] << 16) | (data[pos + 17] << 24);
                int segmentCount = data[pos + 26];
                if (pos + 27 + segmentCount > data.Length)
                {
                    break;
                }

                int payloadOffset = pos + 27 + segmentCount;
                int payloadSize = 0;
                for (int i = 0; i < segmentCount; i++)
                {
                    payloadSize += data[pos + 27 + i];
                }
                if (payloadOffset + payloadSize > data.Length)
                {
                    break;
                }

                if (!result.TryGetValue(serial, out var packets))
                {
                    packets = new List<byte[]>();
                    result[serial] = packets;
                    pending[serial] = new MemoryStream();
                }

                int cursor = payloadOffset;
                for (int i = 0; i < segmentCount; i++)
                {
                    int lace = data[pos + 27 + i];
                    var buffer = pending[serial];
                    if (buffer.Length + lace > 32 * 1024 * 1024)
                    {
                        break; // 防御异常大包
                    }
                    buffer.Write(data, cursor, lace);
                    cursor += lace;

                    if (lace < 255)
                    {
                        packets.Add(buffer.ToArray());
                        buffer.SetLength(0);
                    }
                }

                pos = payloadOffset + payloadSize;
            }

            return result;
        }

        private static void AddPictures(AudioTagInfo info, VorbisComment comment)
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

            if (info.Pictures.Count < MaxPictures)
            {
                string mime = comment.Get("COVERARTMIME");
                foreach (string base64 in comment.GetAll("COVERART"))
                {
                    if (info.Pictures.Count >= MaxPictures)
                    {
                        break;
                    }
                    try
                    {
                        byte[] image = Convert.FromBase64String(base64);
                        if (image.Length > 0)
                        {
                            info.Pictures.Add(new CoverCandidate(image, mime, "", 3));
                        }
                    }
                    catch
                    {
                        // 忽略坏的 base64
                    }
                }
            }
        }
    }
}
