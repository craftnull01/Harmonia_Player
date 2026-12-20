using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Util;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    /// <summary>
    /// M4A（MP4 容器）：moov → udta → meta → ilst。
    /// 文本：©nam / ©ART / ©alb；封面：covr；ReplayGain：----:com.apple.iTunes:REPLAYGAIN_TRACK_GAIN。
    /// </summary>
    public sealed class Mp4TagReader : IAudioTagReader
    {
        public string Extension => ".m4a";
        public string FormatName => "M4A";

        private const int MaxMoovBytes = 128 * 1024 * 1024;
        private const int MaxPictures = 8;

        public AudioTagInfo Read(string filePath)
        {
            var info = new AudioTagInfo { FormatName = FormatName };

            byte[] moov = ReadTopLevelAtom(filePath, "moov");
            if (moov == null)
            {
                info.Notes.Add("未找到 moov atom");
                return info;
            }

            if (!TryFindIlst(moov, 0, moov.Length, 0, out int ilstStart, out int ilstEnd))
            {
                info.Notes.Add("未找到 ilst");
                return info;
            }

            string gainRaw = "";
            double? gain = null;
            bool any = false;

            foreach (var item in EnumerateAtoms(moov, ilstStart, ilstEnd))
            {
                switch (item.Type)
                {
                    case "©nam":
                        info.Title = ReadTextItem(moov, item);
                        any = true;
                        break;
                    case "©ART":
                        info.Artist = ReadTextItem(moov, item);
                        any = true;
                        break;
                    case "©alb":
                        info.Album = ReadTextItem(moov, item);
                        any = true;
                        break;
                    case "©lyr":
                        // MP4 内嵌歌词（通常是非同步文本，带时间标签时才能被固件显示）
                        info.LyricsText = ReadTextItem(moov, item);
                        info.LyricsSource = "©lyr";
                        any = true;
                        break;
                    case "covr":
                        AddCoverPictures(info, moov, item);
                        any = true;
                        break;
                    case "----":
                        if (TryReadFreeform(moov, item, out string name, out string value))
                        {
                            if (string.Equals(name, "REPLAYGAIN_TRACK_GAIN", StringComparison.OrdinalIgnoreCase) &&
                                ReplayGainText.TryParseDb(value, out double parsed))
                            {
                                gain = parsed;
                                gainRaw = value.Trim();
                            }
                            any = true;
                        }
                        break;
                }
            }

            info.HasAnyTag = any;
            if (gain.HasValue)
            {
                info.ReplayGainDb = gain;
                info.ReplayGainRaw = gainRaw;
            }
            return info;
        }

        private static string ReadTextItem(byte[] data, Atom item)        {
            foreach (var child in EnumerateAtoms(data, item.DataStart, item.DataEnd))
            {
                if (child.Type != "data")
                {
                    continue;
                }
                return DecodeDataText(data, child);
            }
            return "";
        }

        private static void AddCoverPictures(AudioTagInfo info, byte[] data, Atom covr)
        {
            foreach (var child in EnumerateAtoms(data, covr.DataStart, covr.DataEnd))
            {
                if (child.Type != "data" || info.Pictures.Count >= MaxPictures)
                {
                    continue;
                }

                // data: 4 字节类型 + 4 字节 locale + 图片数据
                int start = child.DataStart + 8;
                if (start >= child.DataEnd)
                {
                    continue;
                }
                var image = new byte[child.DataEnd - start];
                Buffer.BlockCopy(data, start, image, 0, image.Length);
                if (image.Length < 4)
                {
                    continue;
                }

                string mime = SniffImageMime(image);
                if (mime.Length == 0)
                {
                    continue;
                }
                info.Pictures.Add(new CoverCandidate(image, mime, "", 3));
            }
        }

        private static bool TryReadFreeform(byte[] data, Atom item, out string name, out string value)
        {
            name = "";
            value = "";
            string mean = "";
            var dataAtoms = new List<Atom>();

            foreach (var child in EnumerateAtoms(data, item.DataStart, item.DataEnd))
            {
                if (child.Type == "name")
                {
                    name = DecodeFullBoxString(data, child);
                }
                else if (child.Type == "mean")
                {
                    mean = DecodeFullBoxString(data, child);
                }
                else if (child.Type == "data")
                {
                    dataAtoms.Add(child);
                }
            }

            if (dataAtoms.Count == 0)
            {
                return false;
            }

            value = DecodeDataText(data, dataAtoms[0]);
            return !string.IsNullOrEmpty(name);
        }

        /// <summary>mean/name 是 full box：payload 前 4 字节 version/flags，其余是 UTF-8。</summary>
        private static string DecodeFullBoxString(byte[] data, Atom atom)
        {
            int start = atom.DataStart + 4;
            int count = atom.DataEnd - start;
            if (count <= 0)
            {
                return "";
            }
            try
            {
                return Encoding.UTF8.GetString(data, start, count).Trim('\0', ' ');
            }
            catch
            {
                return "";
            }
        }

        /// <summary>data atom：payload 前 4 字节是类型（1=UTF-8，2=UTF-16），后 4 字节 locale。</summary>
        private static string DecodeDataText(byte[] data, Atom dataAtom)
        {
            int start = dataAtom.DataStart;
            if (start + 8 > dataAtom.DataEnd)
            {
                return "";
            }

            uint dataType = ReadUInt32BigEndian(data, start);
            start += 8;
            int count = dataAtom.DataEnd - start;
            if (count <= 0)
            {
                return "";
            }

            try
            {
                if (dataType == 2)
                {
                    return Encoding.BigEndianUnicode.GetString(data, start, count).Trim('\0', ' ');
                }
                return Encoding.UTF8.GetString(data, start, count).Trim('\0', ' ');
            }
            catch
            {
                return "";
            }
        }

        private static string SniffImageMime(byte[] data)
        {
            if (data.Length >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
            {
                return "image/jpeg";
            }
            if (data.Length >= 8 && data[0] == 0x89 && data[1] == 0x50 &&
                data[2] == 0x4E && data[3] == 0x47)
            {
                return "image/png";
            }
            if (data.Length >= 2 && data[0] == (byte)'B' && data[1] == (byte)'M')
            {
                return "image/bmp";
            }
            return "";
        }

        private static byte[] ReadTopLevelAtom(string filePath, string wantedType)
        {
            using (var stream = new FileStream(filePath, FileMode.Open, FileAccess.Read,
                       FileShare.ReadWrite | FileShare.Delete, 64 * 1024, FileOptions.RandomAccess))
            {
                long length = stream.Length;
                long position = 0;
                var header = new byte[16];

                while (position + 8 <= length)
                {
                    stream.Position = position;
                    if (!ReadExactly(stream, header, 8))
                    {
                        break;
                    }

                    long size = ReadUInt32BigEndian(header, 0);
                    string type = Encoding.GetEncoding(28591).GetString(header, 4, 4);
                    int headerSize = 8;

                    if (size == 1)
                    {
                        var large = new byte[8];
                        stream.Position = position + 8;
                        if (!ReadExactly(stream, large, 8))
                        {
                            break;
                        }
                        ulong big = ((ulong)ReadUInt32BigEndian(large, 0) << 32) | ReadUInt32BigEndian(large, 4);
                        if (big > long.MaxValue)
                        {
                            break;
                        }
                        size = (long)big;
                        headerSize = 16;
                    }
                    else if (size == 0)
                    {
                        size = length - position;
                    }

                    if (size < headerSize || position + size > length)
                    {
                        break;
                    }

                    if (type == wantedType)
                    {
                        long payloadLength = size - headerSize;
                        if (payloadLength <= 0 || payloadLength > MaxMoovBytes)
                        {
                            return null;
                        }
                        var payload = new byte[payloadLength];
                        stream.Position = position + headerSize;
                        if (!ReadExactly(stream, payload, payload.Length))
                        {
                            return null;
                        }
                        return payload;
                    }

                    position += size;
                }
            }
            return null;
        }

        private static bool TryFindIlst(byte[] data, int start, int end, int depth,
            out int ilstStart, out int ilstEnd)
        {
            ilstStart = ilstEnd = 0;
            if (depth > 8)
            {
                return false;
            }

            foreach (var atom in EnumerateAtoms(data, start, end))
            {
                if (atom.Type == "ilst")
                {
                    ilstStart = atom.DataStart;
                    ilstEnd = atom.DataEnd;
                    return true;
                }

                if (atom.Type == "meta")
                {
                    // meta 是 full box：4 字节 version/flags 后才是子 atom
                    if (TryFindIlst(data, atom.DataStart + 4, atom.DataEnd, depth + 1, out ilstStart, out ilstEnd))
                    {
                        return true;
                    }
                }
                else if (atom.Type == "moov" || atom.Type == "udta" || atom.Type == "trak" ||
                         atom.Type == "mdia" || atom.Type == "minf" || atom.Type == "stbl")
                {
                    if (TryFindIlst(data, atom.DataStart, atom.DataEnd, depth + 1, out ilstStart, out ilstEnd))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        private static IEnumerable<Atom> EnumerateAtoms(byte[] data, int start, int end)
        {
            int pos = start;
            while (pos + 8 <= end)
            {
                long size = ReadUInt32BigEndian(data, pos);
                string type = Encoding.GetEncoding(28591).GetString(data, pos + 4, 4);
                int headerSize = 8;

                if (size == 1)
                {
                    if (pos + 16 > end)
                    {
                        yield break;
                    }
                    ulong big = ((ulong)ReadUInt32BigEndian(data, pos + 8) << 32) |
                                ReadUInt32BigEndian(data, pos + 12);
                    if (big > int.MaxValue)
                    {
                        yield break;
                    }
                    size = (long)big;
                    headerSize = 16;
                }
                else if (size == 0)
                {
                    size = end - pos;
                }

                if (size < headerSize || pos + size > end)
                {
                    yield break;
                }

                yield return new Atom
                {
                    Type = type,
                    DataStart = pos + headerSize,
                    DataEnd = (int)(pos + size),
                };

                pos += (int)size;
            }
        }

        private static uint ReadUInt32BigEndian(byte[] data, int offset)
        {
            return (uint)((data[offset] << 24) | (data[offset + 1] << 16) |
                          (data[offset + 2] << 8) | data[offset + 3]);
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

        private struct Atom
        {
            public string Type;
            public int DataStart;
            public int DataEnd;
        }
    }
}
