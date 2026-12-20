using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace NightPlayerNanoInfoScanner.Core.Id3
{
    /// <summary>
    /// 极简 ID3v2 标签（2.2 / 2.3 / 2.4）。
    /// 只保留扫描器需要的帧，但解析循环会完整跳过其它帧，保证偏移正确。
    /// </summary>
    public sealed class Id3v2Tag
    {
        public int MajorVersion;
        public int Revision;
        public bool IsUnsynchronised;
        public bool HasFooter;

        public readonly Dictionary<string, List<byte[]>> Frames =
            new Dictionary<string, List<byte[]>>(StringComparer.Ordinal);

        public bool HasFrame(string id)
        {
            return Frames.TryGetValue(id, out var list) && list.Count > 0;
        }

        public IReadOnlyList<byte[]> GetFrames(string id)
        {
            return Frames.TryGetValue(id, out var list) ? (IReadOnlyList<byte[]>)list : Array.Empty<byte[]>();
        }

        public byte[] GetFirstFrame(string id)
        {
            return Frames.TryGetValue(id, out var list) && list.Count > 0 ? list[0] : null;
        }
    }

    /// <summary>
    /// ID3v2 解析。输入是一段字节（MP3 通常是文件开头；WAV 是 "ID3 " 块内容），
    /// 因此同一个解析器可以被两种容器复用。
    /// </summary>
    public static class Id3v2Parser
    {
        /// <summary>防御异常文件：单个 ID3 标签最大读取 32 MB（正常封面标签 0.1~1 MB）。</summary>
        public const int MaxTagSize = 32 * 1024 * 1024;

        public static Id3v2Tag TryReadFromStream(Stream stream)
        {
            if (stream == null || !stream.CanRead)
            {
                return null;
            }

            long start = stream.Position;
            var header = new byte[10];
            if (!ReadExactly(stream, header, 0, 10))
            {
                stream.Position = start;
                return null;
            }

            if (header[0] != (byte)'I' || header[1] != (byte)'D' || header[2] != (byte)'3')
            {
                stream.Position = start;
                return null;
            }

            int size = SyncSafeToInt(header, 6);
            if (size < 0 || size > MaxTagSize)
            {
                return null;
            }

            var body = new byte[size];
            int read = ReadUpTo(stream, body, 0, size);
            if (read <= 0)
            {
                return null;
            }
            if (read < size)
            {
                // 标签声明长度超过文件（截断文件）：按实际读到的长度解析
                Array.Resize(ref body, read);
            }

            return Parse(header, body);
        }

        /// <summary>从完整字节缓冲中解析（WAV 的 ID3 块走这里）。</summary>
        public static Id3v2Tag Parse(byte[] data, int offset, int count)
        {
            if (data == null || count < 10 || offset < 0 || offset + count > data.Length)
            {
                return null;
            }

            if (data[offset] != (byte)'I' || data[offset + 1] != (byte)'D' || data[offset + 2] != (byte)'3')
            {
                return null;
            }

            var header = new byte[10];
            Buffer.BlockCopy(data, offset, header, 0, 10);
            int size = SyncSafeToInt(header, 6);
            size = Math.Min(size, count - 10);
            if (size <= 0)
            {
                return null;
            }

            var body = new byte[size];
            Buffer.BlockCopy(data, offset + 10, body, 0, size);
            return Parse(header, body);
        }

        private static Id3v2Tag Parse(byte[] header, byte[] body)
        {
            var tag = new Id3v2Tag
            {
                MajorVersion = header[3],
                Revision = header[4],
            };

            if (tag.MajorVersion < 2 || tag.MajorVersion > 4)
            {
                return tag;
            }

            byte flags = header[5];
            tag.IsUnsynchronised = (flags & 0x80) != 0;
            tag.HasFooter = tag.MajorVersion == 4 && (flags & 0x10) != 0;

            if (tag.IsUnsynchronised)
            {
                body = RemoveUnsynchronisation(body);
            }

            int pos = 0;

            // 扩展头
            if ((flags & 0x40) != 0)
            {
                if (tag.MajorVersion == 3)
                {
                    if (body.Length < 4)
                    {
                        return tag;
                    }
                    int extSize = ReadInt32BigEndian(body, 0);
                    if (extSize < 0 || 4 + extSize > body.Length)
                    {
                        return tag;
                    }
                    pos = 4 + extSize;
                }
                else if (tag.MajorVersion == 4)
                {
                    if (body.Length < 4)
                    {
                        return tag;
                    }
                    int extSize = SyncSafeToInt(body, 0);
                    if (extSize < 4 || extSize > body.Length)
                    {
                        return tag;
                    }
                    pos = extSize;
                }
                else
                {
                    // ID3v2.2 的 0x40 是“整标签压缩”，本项目不支持，直接放弃帧
                    return tag;
                }
            }

            int guard = 0;
            while (pos < body.Length && guard++ < 100000)
            {
                if (tag.MajorVersion == 2)
                {
                    if (pos + 6 > body.Length)
                    {
                        break;
                    }

                    string id = Ascii(body, pos, 3);
                    if (!IsValidFrameId(id))
                    {
                        break;
                    }

                    int frameSize = (body[pos + 3] << 16) | (body[pos + 4] << 8) | body[pos + 5];
                    pos += 6;
                    if (frameSize <= 0 || pos + frameSize > body.Length)
                    {
                        break;
                    }

                    AddFrame(tag, id, body, pos, frameSize);
                    pos += frameSize;
                }
                else
                {
                    if (pos + 10 > body.Length)
                    {
                        break;
                    }

                    string id = Ascii(body, pos, 4);
                    if (!IsValidFrameId(id))
                    {
                        break;
                    }

                    int frameSize;
                    if (tag.MajorVersion == 4)
                    {
                        frameSize = SyncSafeToInt(body, pos + 4);

                        // 兼容把 v2.4 帧长写成普通大端 32 位的错误标签：
                        // 当 syncsafe 解释明显不成立、而普通 32 位长度成立时改按普通长度。
                        int plainSize = ReadInt32BigEndian(body, pos + 4);
                        if (!IsPlausibleFrameEnd(body, pos + 10, frameSize) &&
                            IsPlausibleFrameEnd(body, pos + 10, plainSize))
                        {
                            frameSize = plainSize;
                        }
                    }
                    else
                    {
                        frameSize = ReadInt32BigEndian(body, pos + 4);
                    }

                    int frameFlags = (body[pos + 8] << 8) | body[pos + 9];
                    pos += 10;

                    if (frameSize < 0 || pos + frameSize > body.Length)
                    {
                        break;
                    }

                    int payloadOffset = pos;
                    int payloadSize = frameSize;

                    if (tag.MajorVersion == 3)
                    {
                        bool compressed = (frameFlags & 0x0080) != 0;
                        bool encrypted = (frameFlags & 0x0040) != 0;
                        bool grouped = (frameFlags & 0x0020) != 0;
                        if (compressed || encrypted)
                        {
                            pos += frameSize;
                            continue;
                        }
                        if (grouped && payloadSize > 1)
                        {
                            payloadOffset++;
                            payloadSize--;
                        }
                    }
                    else // v2.4
                    {
                        bool grouped = (frameFlags & 0x0040) != 0;
                        bool compressed = (frameFlags & 0x0008) != 0;
                        bool encrypted = (frameFlags & 0x0004) != 0;
                        bool unsync = (frameFlags & 0x0002) != 0;
                        bool dataLength = (frameFlags & 0x0001) != 0;

                        if (compressed || encrypted)
                        {
                            pos += frameSize;
                            continue;
                        }

                        if (grouped && payloadSize > 1)
                        {
                            payloadOffset++;
                            payloadSize--;
                        }

                        if (dataLength && payloadSize >= 4)
                        {
                            // 数据长度指示器（4 字节 syncsafe）不属于帧内容
                            payloadOffset += 4;
                            payloadSize -= 4;
                        }

                        if (unsync && payloadSize > 0)
                        {
                            var raw = new byte[payloadSize];
                            Buffer.BlockCopy(body, payloadOffset, raw, 0, payloadSize);
                            AddFrame(tag, id, RemoveUnsynchronisation(raw), 0, -1);
                            pos += frameSize;
                            continue;
                        }
                    }

                    AddFrame(tag, id, body, payloadOffset, payloadSize);
                    pos += frameSize;
                }
            }

            return tag;
        }

        private static void AddFrame(Id3v2Tag tag, string id, byte[] data, int offset, int count)
        {
            if (count < 0)
            {
                return;
            }

            // 只保留扫描需要的帧，避免把整张封面之外的大块无用数据再复制一份
            if (id != "TIT2" && id != "TT2" &&
                id != "TPE1" && id != "TP1" &&
                id != "TALB" && id != "TAL" &&
                id != "TXXX" && id != "APIC" && id != "PIC" &&
                id != "USLT" && id != "ULT" && id != "SYLT" && id != "SLT")
            {
                return;
            }

            var payload = new byte[count];
            if (count > 0)
            {
                Buffer.BlockCopy(data, offset, payload, 0, count);
            }

            if (!tag.Frames.TryGetValue(id, out var list))
            {
                list = new List<byte[]>();
                tag.Frames[id] = list;
            }
            list.Add(payload);
        }

        private static bool IsPlausibleFrameEnd(byte[] body, int dataStart, int size)
        {
            if (size < 0)
            {
                return false;
            }
            long end = (long)dataStart + size;
            if (end > body.Length)
            {
                return false;
            }
            if (end == body.Length)
            {
                return true;
            }
            if ((int)end + 4 <= body.Length)
            {
                string nextId = Ascii(body, (int)end, 4);
                if (IsValidFrameId(nextId))
                {
                    return true;
                }
            }
            // 末尾 padding
            return body[(int)end] == 0;
        }

        private static bool IsValidFrameId(string id)
        {
            if (string.IsNullOrEmpty(id))
            {
                return false;
            }
            for (int i = 0; i < id.Length; i++)
            {
                char c = id[i];
                if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
                {
                    return false;
                }
            }
            return true;
        }

        internal static byte[] RemoveUnsynchronisation(byte[] data)
        {
            var result = new List<byte>(data.Length);
            for (int i = 0; i < data.Length; i++)
            {
                result.Add(data[i]);
                if (data[i] == 0xFF && i + 1 < data.Length && data[i + 1] == 0x00)
                {
                    i++; // 跳过被插入的 0x00
                }
            }
            return result.ToArray();
        }

        internal static int SyncSafeToInt(byte[] data, int offset)
        {
            return ((data[offset] & 0x7F) << 21) |
                   ((data[offset + 1] & 0x7F) << 14) |
                   ((data[offset + 2] & 0x7F) << 7) |
                   (data[offset + 3] & 0x7F);
        }

        internal static int ReadInt32BigEndian(byte[] data, int offset)
        {
            return (data[offset] << 24) | (data[offset + 1] << 16) | (data[offset + 2] << 8) | data[offset + 3];
        }

        internal static string Ascii(byte[] data, int offset, int count)
        {
            var chars = new char[count];
            for (int i = 0; i < count; i++)
            {
                chars[i] = (char)data[offset + i];
            }
            return new string(chars);
        }

        private static bool ReadExactly(Stream stream, byte[] buffer, int offset, int count)
        {
            return ReadUpTo(stream, buffer, offset, count) == count;
        }

        private static int ReadUpTo(Stream stream, byte[] buffer, int offset, int count)
        {
            int read = 0;
            while (read < count)
            {
                int n = stream.Read(buffer, offset + read, count - read);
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
