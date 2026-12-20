using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using NightPlayerNanoInfoScanner.Core.Id3;

namespace NightPlayerNanoInfoScanner.Core.Wav
{
    /// <summary>RIFF/WAVE 容器里与标签相关的块内容。</summary>
    public sealed class RiffTagData
    {
        public Id3v2Tag Id3Tag;
        public Dictionary<string, string> Info = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        public long DataBytes;
        public int SampleRate;
        public int Channels;
        public int BitsPerSample;
        public string AudioFormat = "";
        public List<string> ChunkNames = new List<string>();
    }

    /// <summary>
    /// 顺序遍历 RIFF 块。WAV 的标签可能出现在 data 之后（ID3 块），
    /// 所以不能只读文件头：必须按块头 seek 跳过 data。
    /// </summary>
    public static class RiffReader
    {
        private const int MaxId3ChunkSize = 32 * 1024 * 1024;
        private const int MaxListChunkRead = 4 * 1024 * 1024;

        public static RiffTagData TryRead(Stream stream)
        {
            if (stream == null || !stream.CanSeek || stream.Length < 12)
            {
                return null;
            }

            long fileLength = stream.Length;
            stream.Position = 0;

            var header = new byte[12];
            if (!ReadExactly(stream, header, 0, 12))
            {
                return null;
            }

            string riff = Ascii(header, 0, 4);
            string wave = Ascii(header, 8, 4);
            if ((riff != "RIFF" && riff != "RF64") || wave != "WAVE")
            {
                return null;
            }

            var result = new RiffTagData();
            long position = 12;

            while (position + 8 <= fileLength)
            {
                stream.Position = position;
                var chunkHeader = new byte[8];
                if (!ReadExactly(stream, chunkHeader, 0, 8))
                {
                    break;
                }

                string id = Ascii(chunkHeader, 0, 4);
                uint size = (uint)(chunkHeader[4] | (chunkHeader[5] << 8) | (chunkHeader[6] << 16) | (chunkHeader[7] << 24));
                long dataPosition = position + 8;

                result.ChunkNames.Add(id + ":" + size);

                if (dataPosition + size > fileLength)
                {
                    // 截断文件：能读多少读多少（标签块可能仍可解析）
                    size = (uint)Math.Max(0, fileLength - dataPosition);
                }

                if (id == "fmt ")
                {
                    ReadFormatChunk(stream, dataPosition, size, result);
                }
                else if (id == "LIST")
                {
                    ReadListChunk(stream, dataPosition, size, result);
                }
                else if (id == "ID3 " || id == "id3 " || id == "ID3")
                {
                    if (size <= MaxId3ChunkSize)
                    {
                        var buffer = new byte[size];
                        stream.Position = dataPosition;
                        int read = ReadUpTo(stream, buffer, 0, (int)size);
                        if (read >= 10)
                        {
                            result.Id3Tag = Id3v2Parser.Parse(buffer, 0, read);
                        }
                    }
                }
                else if (id == "data")
                {
                    result.DataBytes = size;
                }

                position = dataPosition + size;
                if ((size & 1) != 0)
                {
                    position++; // RIFF 块按 2 字节对齐
                }
            }

            return result;
        }

        private static void ReadFormatChunk(Stream stream, long dataPosition, uint size, RiffTagData result)
        {
            if (size < 16 || size > 1024 * 1024)
            {
                return;
            }

            var buffer = new byte[size];
            stream.Position = dataPosition;
            int read = ReadUpTo(stream, buffer, 0, (int)size);
            if (read < 16)
            {
                return;
            }

            int formatTag = buffer[0] | (buffer[1] << 8);
            result.Channels = buffer[2] | (buffer[3] << 8);
            result.SampleRate = buffer[4] | (buffer[5] << 8) | (buffer[6] << 16) | (buffer[7] << 24);
            result.BitsPerSample = buffer[14] | (buffer[15] << 8);
            result.AudioFormat = DescribeFormat(formatTag, result.BitsPerSample);
        }

        private static string DescribeFormat(int formatTag, int bits)
        {
            switch (formatTag)
            {
                case 1: return bits == 32 ? "WAV/PCM32" : bits == 24 ? "WAV/PCM24" : bits == 8 ? "WAV/PCM8" : "WAV/PCM16";
                case 3: return "WAV/FLOAT" + bits;
                case 6: return "WAV/ALAW";
                case 7: return "WAV/MULAW";
                case 0xFFFE: return "WAV/EXTENSIBLE";
                default: return "WAV/0x" + formatTag.ToString("X4");
            }
        }

        private static void ReadListChunk(Stream stream, long dataPosition, uint size, RiffTagData result)
        {
            if (size < 4 || size > MaxListChunkRead)
            {
                return;
            }

            var buffer = new byte[size];
            stream.Position = dataPosition;
            int read = ReadUpTo(stream, buffer, 0, (int)size);
            if (read < 4)
            {
                return;
            }

            string listType = Ascii(buffer, 0, 4);
            if (listType != "INFO")
            {
                return;
            }

            int pos = 4;
            while (pos + 8 <= read)
            {
                string id = Ascii(buffer, pos, 4);
                uint itemSize = (uint)(buffer[pos + 4] | (buffer[pos + 5] << 8) | (buffer[pos + 6] << 16) | (buffer[pos + 7] << 24));
                pos += 8;

                if (itemSize > int.MaxValue || pos + itemSize > read)
                {
                    break;
                }

                result.Info[id] = DecodeInfoText(buffer, pos, (int)itemSize);
                pos += (int)itemSize;
                if ((itemSize & 1) != 0)
                {
                    pos++;
                }
            }
        }

        /// <summary>
        /// RIFF INFO 文本没有统一编码：常见 ASCII、UTF-8，也有本地 ANSI（中文即 GBK）。
        /// 处理顺序：BOM → 严格 UTF-8 → 本地 ANSI。
        /// </summary>
        private static string DecodeInfoText(byte[] data, int offset, int count)
        {
            if (count <= 0)
            {
                return "";
            }

            int end = offset + count;
            while (end > offset && data[end - 1] == 0)
            {
                end--;
            }
            int length = end - offset;
            if (length <= 0)
            {
                return "";
            }

            try
            {
                if (length >= 2 && data[offset] == 0xFF && data[offset + 1] == 0xFE)
                {
                    return Encoding.Unicode.GetString(data, offset + 2, length - 2).Trim('\0', ' ');
                }
                if (length >= 2 && data[offset] == 0xFE && data[offset + 1] == 0xFF)
                {
                    return Encoding.BigEndianUnicode.GetString(data, offset + 2, length - 2).Trim('\0', ' ');
                }
                return new UTF8Encoding(false, true).GetString(data, offset, length).Trim('\0', ' ');
            }
            catch
            {
                try
                {
                    return Encoding.GetEncoding(936).GetString(data, offset, length).Trim('\0', ' ');
                }
                catch
                {
                    return Encoding.GetEncoding(28591).GetString(data, offset, length).Trim('\0', ' ');
                }
            }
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

        private static string Ascii(byte[] data, int offset, int count)
        {
            var chars = new char[count];
            for (int i = 0; i < count; i++)
            {
                chars[i] = (char)data[offset + i];
            }
            return new string(chars);
        }
    }
}
