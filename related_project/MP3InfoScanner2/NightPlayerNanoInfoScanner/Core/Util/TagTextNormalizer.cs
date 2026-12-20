using System;
using System.Text;

namespace NightPlayerNanoInfoScanner.Core.Util
{
    /// <summary>
    /// 标签文本的显示归一化。
    ///
    /// 旧工具用 BASS 读标签，BASS 会把标题/艺术家首尾的双引号去掉，
    /// 并把艺术家里的 "/" 变成 "; "（多艺术家分隔）。为了让新工具在
    /// 同一曲库上产出与既有 .npd 一致的结果（用户界面文案不变），
    /// 这里复刻这两条无害的归一化；旧工具“副标题只取到空串”的 bug 不复刻。
    /// </summary>
    public static class TagTextNormalizer
    {
        /// <summary>标题：BASS 会去掉首尾双引号（实测曲库里 2 首带引号标题）。</summary>
        public static string NormalizeTitle(string text)
        {
            if (string.IsNullOrEmpty(text))
            {
                return "";
            }

            string value = text.Trim();
            if (value.IndexOf('"') >= 0)
            {
                value = value.Trim('"').Trim();
            }
            return value;
        }

        /// <summary>艺术家：只做 Trim + BASS 的 "/" → "; "；艺术家名里的引号要保留（如 Studio "Syrup Comfiture"）。</summary>
        public static string NormalizeArtist(string artist)
        {
            if (string.IsNullOrEmpty(artist))
            {
                return "";
            }

            string value = artist.Trim();
            return value.IndexOf('/') >= 0 ? value.Replace("/", "; ") : value;
        }

        /// <summary>专辑：只做 Trim，绝不去引号（专辑名里带引号很常见）。</summary>
        public static string NormalizeAlbum(string album)
        {
            return string.IsNullOrEmpty(album) ? "" : album.Trim();
        }

        /// <summary>兼容旧调用：默认按标题处理。</summary>
        public static string Normalize(string text)
        {
            return NormalizeTitle(text);
        }

        /// <summary>按 UTF-8 字节数截断，不切断半个字符（固件端文本上限 512 字节）。</summary>
        public static string TruncateUtf8(string text, int maxBytes)
        {
            if (string.IsNullOrEmpty(text))
            {
                return "";
            }

            byte[] bytes = Encoding.UTF8.GetBytes(text);
            if (bytes.Length <= maxBytes)
            {
                return text;
            }

            int length = maxBytes;
            // 退到一个 UTF-8 字符边界（续字节形如 10xxxxxx）
            while (length > 0 && (bytes[length] & 0xC0) == 0x80)
            {
                length--;
            }
            return Encoding.UTF8.GetString(bytes, 0, length).TrimEnd();
        }
    }
}
