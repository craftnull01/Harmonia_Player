using System;
using System.Collections.Generic;
using System.Text;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Util;

namespace NightPlayerNanoInfoScanner.Core.Id3
{
    /// <summary>ID3 文本编码（0=ISO-8859-1，1=UTF-16+BOM，2=UTF-16BE，3=UTF-8）。</summary>
    public static class Id3Text
    {
        private static readonly Encoding Latin1 = Encoding.GetEncoding(28591);
        private static readonly Encoding Utf8 = new UTF8Encoding(false, false);
        private static readonly Encoding Utf8Strict = new UTF8Encoding(false, true);
        private static readonly Encoding Gbk = CreateGbk();

        private static Encoding CreateGbk()
        {
            try
            {
                return Encoding.GetEncoding(936);
            }
            catch
            {
                return Encoding.Default;
            }
        }

        public static string Decode(byte encoding, byte[] data, int offset, int count)
        {
            if (data == null || count <= 0)
            {
                return "";
            }

            try
            {
                switch (encoding)
                {
                    case 1:
                        return DecodeUtf16WithBom(data, offset, count);
                    case 2:
                        return Encoding.BigEndianUnicode.GetString(data, offset, count);
                    case 3:
                        return Utf8.GetString(data, offset, count);
                    default:
                        return Latin1.GetString(data, offset, count);
                }
            }
            catch
            {
                return "";
            }
        }

        private static string DecodeUtf16WithBom(byte[] data, int offset, int count)
        {
            if (count >= 2)
            {
                if (data[offset] == 0xFF && data[offset + 1] == 0xFE)
                {
                    return Encoding.Unicode.GetString(data, offset + 2, count - 2);
                }
                if (data[offset] == 0xFE && data[offset + 1] == 0xFF)
                {
                    return Encoding.BigEndianUnicode.GetString(data, offset + 2, count - 2);
                }
            }
            return Encoding.Unicode.GetString(data, offset, count);
        }

        /// <summary>取文本帧的第一个字符串（多值帧以 NUL 分隔，扫描器只用第一个）。</summary>
        public static string DecodeTextFrame(byte[] payload)
        {
            if (payload == null || payload.Length < 1)
            {
                return "";
            }

            byte encoding = payload[0];
            string text = Decode(encoding, payload, 1, payload.Length - 1);
            return Clean(text);
        }

        /// <summary>去掉 BOM、NUL 与首尾空白（与 BASS 的显示文本保持一致的“干净”结果）。</summary>
        public static string Clean(string text)
        {
            if (string.IsNullOrEmpty(text))
            {
                return "";
            }

            int nul = text.IndexOf('\0');
            if (nul >= 0)
            {
                text = text.Substring(0, nul);
            }

            return text.Trim('\uFEFF', '\0', ' ', '\t', '\r', '\n');
        }

        /// <summary>
        /// 解析 TXXX（用户自定义文本）帧，返回 (描述, 值) 列表。
        /// 注意 UTF-16 的分隔符是**对齐的两个 0 字节**，不能简单按 0x00 切分。
        /// </summary>
        public static List<KeyValuePair<string, string>> ParseUserText(byte[] payload)
        {
            var list = new List<KeyValuePair<string, string>>();
            if (payload == null || payload.Length < 2)
            {
                return list;
            }

            byte encoding = payload[0];
            int dataStart = 1;
            int dataLength = payload.Length - 1;

            int descriptionEnd;
            if (encoding == 1 || encoding == 2)
            {
                descriptionEnd = FindUtf16Terminator(payload, dataStart, payload.Length);
                if (descriptionEnd < 0)
                {
                    descriptionEnd = payload.Length;
                }
                int valueStart = Math.Min(payload.Length, descriptionEnd + 2);
                string description = Clean(Decode(encoding, payload, dataStart, descriptionEnd - dataStart));
                string value = Clean(Decode(encoding, payload, valueStart, payload.Length - valueStart));
                list.Add(new KeyValuePair<string, string>(description, value));
            }
            else
            {
                descriptionEnd = Array.IndexOf(payload, (byte)0, dataStart);
                if (descriptionEnd < 0)
                {
                    descriptionEnd = payload.Length;
                }
                int valueStart = Math.Min(payload.Length, descriptionEnd + 1);
                string description = Clean(Decode(encoding, payload, dataStart, descriptionEnd - dataStart));
                string value = Clean(Decode(encoding, payload, valueStart, payload.Length - valueStart));
                list.Add(new KeyValuePair<string, string>(description, value));
            }

            return list;
        }

        /// <summary>
        /// 解析 APIC（v2.3/2.4）或 PIC（v2.2）帧为封面候选。
        /// 结构：编码(1) + MIME/PIC格式 + 图片类型(1) + 描述(NUL结尾) + 图片数据。
        /// </summary>
        public static CoverCandidate ParsePicture(byte[] payload, bool v22)
        {
            if (payload == null || payload.Length < 6)
            {
                return null;
            }

            byte encoding = payload[0];
            int pos = 1;
            string mime;

            if (v22)
            {
                // "JPG" / "PNG" / "BMP" 三字节格式
                if (pos + 3 > payload.Length)
                {
                    return null;
                }
                string format = Id3v2Parser.Ascii(payload, pos, 3).Trim();
                pos += 3;
                mime = InferMimeFromV22Format(format);
            }
            else
            {
                int mimeEnd = Array.IndexOf(payload, (byte)0, pos);
                if (mimeEnd < 0)
                {
                    return null;
                }
                mime = Id3v2Parser.Ascii(payload, pos, mimeEnd - pos);
                pos = mimeEnd + 1;
            }

            if (pos >= payload.Length)
            {
                return null;
            }

            byte pictureType = payload[pos];
            pos++;

            int descriptionEnd;
            if (encoding == 1 || encoding == 2)
            {
                descriptionEnd = FindUtf16Terminator(payload, pos, payload.Length);
                if (descriptionEnd < 0)
                {
                    descriptionEnd = payload.Length;
                }
                int dataStart = Math.Min(payload.Length, descriptionEnd + 2);
                string description = Clean(Decode(encoding, payload, pos, descriptionEnd - pos));
                if (dataStart >= payload.Length)
                {
                    return null;
                }
                var data = new byte[payload.Length - dataStart];
                Buffer.BlockCopy(payload, dataStart, data, 0, data.Length);
                return new CoverCandidate(data, mime, description, pictureType);
            }
            else
            {
                descriptionEnd = Array.IndexOf(payload, (byte)0, pos);
                if (descriptionEnd < 0)
                {
                    descriptionEnd = payload.Length;
                }
                int dataStart = Math.Min(payload.Length, descriptionEnd + 1);
                string description = Clean(Decode(encoding, payload, pos, descriptionEnd - pos));
                if (dataStart >= payload.Length)
                {
                    return null;
                }
                var data = new byte[payload.Length - dataStart];
                Buffer.BlockCopy(payload, dataStart, data, 0, data.Length);
                return new CoverCandidate(data, mime, description, pictureType);
            }
        }

        private static string InferMimeFromV22Format(string format)
        {
            switch ((format ?? "").Trim().ToUpperInvariant())
            {
                case "PNG": return "image/png";
                case "BMP": return "image/bmp";
                case "GIF": return "image/gif";
                default: return "image/jpeg";
            }
        }

        internal static int FindUtf16Terminator(byte[] data, int start, int end)
        {
            // 从偶数偏移开始按 16 位字符扫描；start 的奇偶性以数据区起点为基准，
            // ID3 的 UTF-16 数据区总是从编码字节之后开始，因此这里按 start 对齐即可。
            for (int i = start; i + 1 < end; i += 2)
            {
                if (data[i] == 0 && data[i + 1] == 0)
                {
                    return i;
                }
            }
            return -1;
        }

        /// <summary>
        /// 解析 ReplayGain 曲目增益。支持 "−8.84 dB"、"-8.84dB"、"8.84" 等常见写法。
        /// 只认 replaygain_track_gain（与旧工具一致；album_gain 不应当按曲目增益使用）。
        /// </summary>
        public static bool TryParseReplayGain(IEnumerable<byte[]> txxxFrames, out double gainDb, out string raw)
        {
            gainDb = 0;
            raw = "";

            if (txxxFrames != null)
            {
                foreach (var payload in txxxFrames)
                {
                    foreach (var pair in ParseUserText(payload))
                    {
                        string key = pair.Key.Trim();
                        string value = pair.Value.Trim();
                        if (value.Length == 0)
                        {
                            continue;
                        }

                        if (string.Equals(key, "replaygain_track_gain", StringComparison.OrdinalIgnoreCase) &&
                            ReplayGainText.TryParseDb(value, out gainDb))
                        {
                            raw = value;
                            return true;
                        }
                    }
                }
            }

            gainDb = 0;
            raw = "";
            return false;
        }

        /// <summary>ID3v1 的 30 字节文本：优先 UTF-8，失败回退本地 ANSI（中文 Windows 即 GBK）。</summary>
        public static string DecodeLegacyText(byte[] data, int offset, int count)
        {
            if (data == null || count <= 0)
            {
                return "";
            }

            int end = offset + count;
            while (end > offset && (data[end - 1] == 0 || data[end - 1] == (byte)' '))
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
                return Utf8Strict.GetString(data, offset, length).Trim();
            }
            catch
            {
                // 不是合法 UTF-8，按本地代码页
            }

            try
            {
                return Gbk.GetString(data, offset, length).Trim();
            }
            catch
            {
                return Latin1.GetString(data, offset, length).Trim();
            }
        }
    }
}
