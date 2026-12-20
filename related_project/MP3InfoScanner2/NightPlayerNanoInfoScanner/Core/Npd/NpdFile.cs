using System;
using System.IO;
using System.Text;

namespace NightPlayerNanoInfoScanner.Core.Npd
{
    /// <summary>
    /// .npd 二进制格式（小端，与固件 main/core/music/song_meta.c 一一对应）：
    ///   uint32 标题长度 + UTF-8 标题
    ///   uint32 副标题长度 + UTF-8 副标题
    ///   uint32 回放增益（线性 × 65536，即 Q16）
    ///   uint32 封面长度 + JPEG（0 表示无封面）
    /// </summary>
    public sealed class NpdFile
    {
        public const int MaxTextBytes = 512;
        public const int MaxJpegBytes = 256 * 1024;

        public string Title = "";
        public string Subtitle = "";
        public uint GainQ16;
        public byte[] Jpeg;

        public bool HasCover => Jpeg != null && Jpeg.Length > 0;

        /// <summary>把 dB 转成固件使用的 Q16 线性增益（旧工具同一公式）。</summary>
        public static uint DecibelToQ16(double gainDb)
        {
            double linear = Math.Exp(gainDb * (Math.Log(10.0) / 20.0));
            double scaled = linear * 65536.0;
            if (double.IsNaN(scaled) || scaled <= 0)
            {
                return 0;
            }
            if (scaled >= uint.MaxValue)
            {
                return uint.MaxValue;
            }
            return (uint)Math.Round(scaled);
        }

        public static double Q16ToDecibel(uint q16)
        {
            if (q16 == 0)
            {
                return double.NegativeInfinity;
            }
            return 20.0 * Math.Log10(q16 / 65536.0);
        }

        public byte[] ToBytes()
        {
            byte[] title = Encoding.UTF8.GetBytes(Title ?? "");
            byte[] subtitle = Encoding.UTF8.GetBytes(Subtitle ?? "");
            byte[] jpeg = Jpeg ?? Array.Empty<byte>();

            title = Truncate(title, MaxTextBytes);
            subtitle = Truncate(subtitle, MaxTextBytes);
            jpeg = Truncate(jpeg, MaxJpegBytes);

            using (var stream = new MemoryStream(4 + title.Length + 4 + subtitle.Length + 4 + 4 + jpeg.Length))
            using (var writer = new BinaryWriter(stream, Encoding.UTF8))
            {
                writer.Write((uint)title.Length);
                writer.Write(title);
                writer.Write((uint)subtitle.Length);
                writer.Write(subtitle);
                writer.Write(GainQ16);
                writer.Write((uint)jpeg.Length);
                writer.Write(jpeg);
                writer.Flush();
                return stream.ToArray();
            }
        }

        public static NpdFile Read(string path)
        {
            byte[] data = File.ReadAllBytes(path);
            return FromBytes(data);
        }

        public static NpdFile FromBytes(byte[] data)
        {
            if (data == null || data.Length < 16)
            {
                throw new InvalidDataException("npd 文件过短");
            }

            int offset = 0;
            var result = new NpdFile();

            result.Title = ReadText(data, ref offset);
            result.Subtitle = ReadText(data, ref offset);

            if (offset + 4 > data.Length)
            {
                throw new InvalidDataException("npd 缺少回放增益字段");
            }
            result.GainQ16 = BitConverter.ToUInt32(data, offset);
            offset += 4;

            if (offset + 4 > data.Length)
            {
                throw new InvalidDataException("npd 缺少封面长度字段");
            }
            uint jpegLength = BitConverter.ToUInt32(data, offset);
            offset += 4;

            if (jpegLength > 0)
            {
                if (jpegLength > MaxJpegBytes * 4 || offset + jpegLength > data.Length)
                {
                    throw new InvalidDataException("npd 封面长度非法");
                }
                result.Jpeg = new byte[jpegLength];
                Buffer.BlockCopy(data, offset, result.Jpeg, 0, (int)jpegLength);
            }
            else
            {
                result.Jpeg = Array.Empty<byte>();
            }

            return result;
        }

        private static string ReadText(byte[] data, ref int offset)
        {
            if (offset + 4 > data.Length)
            {
                throw new InvalidDataException("npd 文本长度字段缺失");
            }
            uint length = BitConverter.ToUInt32(data, offset);
            offset += 4;
            if (length > 4096 || offset + length > data.Length)
            {
                throw new InvalidDataException("npd 文本长度非法");
            }
            string text = Encoding.UTF8.GetString(data, offset, (int)length);
            offset += (int)length;
            return text;
        }

        private static byte[] Truncate(byte[] data, int maxBytes)
        {
            if (data.Length <= maxBytes)
            {
                return data;
            }
            var result = new byte[maxBytes];
            Buffer.BlockCopy(data, 0, result, 0, maxBytes);
            return result;
        }
    }
}
