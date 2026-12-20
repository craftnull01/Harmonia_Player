using System;
using System.Collections.Generic;
using System.Text;

namespace NightPlayerNanoInfoScanner.Core.Tags
{
    /// <summary>
    /// Vorbis comment（OGG Vorbis / Opus / FLAC 共用）：
    /// [uint32 vendor 长度][vendor UTF-8][uint32 条目数][每条 uint32 长度 + "KEY=VALUE"]。
    /// </summary>
    public sealed class VorbisComment
    {
        public string Vendor = "";
        public readonly List<KeyValuePair<string, string>> Entries =
            new List<KeyValuePair<string, string>>();

        public string Get(string key)
        {
            foreach (var pair in Entries)
            {
                if (string.Equals(pair.Key, key, StringComparison.OrdinalIgnoreCase))
                {
                    return pair.Value;
                }
            }
            return "";
        }

        public IEnumerable<string> GetAll(string key)
        {
            foreach (var pair in Entries)
            {
                if (string.Equals(pair.Key, key, StringComparison.OrdinalIgnoreCase))
                {
                    yield return pair.Value;
                }
            }
        }

        public static VorbisComment Parse(byte[] data, int offset, int count)
        {
            var result = new VorbisComment();
            if (data == null || count <= 0)
            {
                return result;
            }

            int pos = offset;
            int end = offset + count;

            if (!TryReadUInt32(data, ref pos, end, out uint vendorLength))
            {
                return result;
            }
            if (vendorLength > (uint)(end - pos))
            {
                return result;
            }
            result.Vendor = Encoding.UTF8.GetString(data, pos, (int)vendorLength);
            pos += (int)vendorLength;

            if (!TryReadUInt32(data, ref pos, end, out uint entryCount))
            {
                return result;
            }
            if (entryCount > 100000)
            {
                return result;
            }

            for (uint i = 0; i < entryCount; i++)
            {
                if (!TryReadUInt32(data, ref pos, end, out uint length))
                {
                    break;
                }
                if (length > (uint)(end - pos))
                {
                    break;
                }

                string entry = Encoding.UTF8.GetString(data, pos, (int)length);
                pos += (int)length;

                int equals = entry.IndexOf('=');
                if (equals <= 0)
                {
                    continue;
                }
                result.Entries.Add(new KeyValuePair<string, string>(
                    entry.Substring(0, equals).Trim(),
                    entry.Substring(equals + 1)));
            }

            return result;
        }

        private static bool TryReadUInt32(byte[] data, ref int pos, int end, out uint value)
        {
            value = 0;
            if (pos + 4 > end)
            {
                return false;
            }
            value = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
            pos += 4;
            return true;
        }
    }
}
