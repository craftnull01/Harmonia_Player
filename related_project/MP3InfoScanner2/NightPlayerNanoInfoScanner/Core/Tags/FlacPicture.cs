using System;
using System.Text;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Core.Tags
{
    /// <summary>
    /// FLAC PICTURE 元数据块（也是 OGG 的 METADATA_BLOCK_PICTURE 的值）：
    /// 大端：类型(4) + MIME 长度(4) + MIME + 描述长度(4) + 描述 + 宽/高/色深/调色板(16)
    ///      + 图片长度(4) + 图片数据。
    /// </summary>
    public static class FlacPicture
    {
        private const int MaxImageBytes = 32 * 1024 * 1024;

        public static CoverCandidate Parse(byte[] data, int offset, int count)
        {
            if (data == null || count < 32 || offset < 0 || offset + count > data.Length)
            {
                return null;
            }

            int pos = offset;
            int end = offset + count;

            if (!TryReadUInt32BigEndian(data, ref pos, end, out uint pictureType))
            {
                return null;
            }
            if (!TryReadUInt32BigEndian(data, ref pos, end, out uint mimeLength) ||
                mimeLength > (uint)(end - pos))
            {
                return null;
            }

            string mime = Encoding.ASCII.GetString(data, pos, (int)mimeLength);
            pos += (int)mimeLength;

            if (!TryReadUInt32BigEndian(data, ref pos, end, out uint descriptionLength) ||
                descriptionLength > (uint)(end - pos))
            {
                return null;
            }
            string description = Encoding.UTF8.GetString(data, pos, (int)descriptionLength);
            pos += (int)descriptionLength;

            // 宽、高、色深、调色板颜色数
            if (pos + 16 > end)
            {
                return null;
            }
            pos += 16;

            if (!TryReadUInt32BigEndian(data, ref pos, end, out uint imageLength))
            {
                return null;
            }
            if (imageLength == 0 || imageLength > MaxImageBytes || imageLength > (uint)(end - pos))
            {
                return null;
            }

            var image = new byte[imageLength];
            Buffer.BlockCopy(data, pos, image, 0, (int)imageLength);
            return new CoverCandidate(image, mime, description, (byte)Math.Min(255, pictureType));
        }

        /// <summary>OGG 里的 METADATA_BLOCK_PICTURE 是 base64 文本。</summary>
        public static CoverCandidate ParseBase64(string base64)
        {
            if (string.IsNullOrWhiteSpace(base64))
            {
                return null;
            }

            try
            {
                byte[] data = Convert.FromBase64String(base64);
                return Parse(data, 0, data.Length);
            }
            catch
            {
                return null;
            }
        }

        private static bool TryReadUInt32BigEndian(byte[] data, ref int pos, int end, out uint value)
        {
            value = 0;
            if (pos + 4 > end)
            {
                return false;
            }
            value = (uint)((data[pos] << 24) | (data[pos + 1] << 16) | (data[pos + 2] << 8) | data[pos + 3]);
            pos += 4;
            return true;
        }
    }
}
