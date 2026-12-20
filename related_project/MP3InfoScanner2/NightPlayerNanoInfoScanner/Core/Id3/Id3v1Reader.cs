using System;
using System.IO;

namespace NightPlayerNanoInfoScanner.Core.Id3
{
    /// <summary>ID3v1 / ID3v1.1：文件末尾 128 字节，字段定长，作为 ID3v2 缺失时的兜底。</summary>
    public static class Id3v1Reader
    {
        public const int TagSize = 128;

        public static bool TryRead(Stream stream, out string title, out string artist, out string album)
        {
            title = artist = album = "";

            if (stream == null || !stream.CanSeek || stream.Length < TagSize)
            {
                return false;
            }

            long position = stream.Position;
            try
            {
                stream.Seek(-TagSize, SeekOrigin.End);
                var buffer = new byte[TagSize];
                int read = 0;
                while (read < TagSize)
                {
                    int n = stream.Read(buffer, read, TagSize - read);
                    if (n <= 0)
                    {
                        return false;
                    }
                    read += n;
                }

                if (buffer[0] != (byte)'T' || buffer[1] != (byte)'A' || buffer[2] != (byte)'G')
                {
                    return false;
                }

                title = Id3Text.DecodeLegacyText(buffer, 3, 30);
                artist = Id3Text.DecodeLegacyText(buffer, 33, 30);
                album = Id3Text.DecodeLegacyText(buffer, 63, 30);
                return true;
            }
            catch
            {
                return false;
            }
            finally
            {
                try
                {
                    stream.Position = position;
                }
                catch
                {
                    // 忽略还原失败
                }
            }
        }
    }
}
