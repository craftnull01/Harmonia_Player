using System;
using System.IO;

namespace NightPlayerNanoInfoScanner.Core.Util
{
    public static class PathUtil
    {
        /// <summary>把根目录规范化为不带尾部斜杠的绝对路径。</summary>
        public static string NormalizeRoot(string path)
        {
            if (string.IsNullOrWhiteSpace(path))
            {
                return "";
            }
            return Path.GetFullPath(path).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        }

        /// <summary>相对路径（与旧工具一致：去掉根目录前缀和开头的斜杠）。</summary>
        public static string GetRelativePath(string root, string fullPath)
        {
            string normalizedRoot = NormalizeRoot(root);
            string normalizedFull = Path.GetFullPath(fullPath);
            if (normalizedFull.StartsWith(normalizedRoot + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase))
            {
                return normalizedFull.Substring(normalizedRoot.Length + 1);
            }
            return normalizedFull.Substring(normalizedRoot.Length).TrimStart('\\', '/');
        }

        /// <summary>旧工具的过滤规则：路径中任何一段以 '.' 开头（如 .ecov/.git）就跳过。</summary>
        public static bool HasHiddenSegment(string relativePath)
        {
            if (string.IsNullOrEmpty(relativePath))
            {
                return false;
            }

            foreach (string segment in relativePath.Split(new[] { '\\', '/' }, StringSplitOptions.RemoveEmptyEntries))
            {
                if (segment.Length > 0 && segment[0] == '.')
                {
                    return true;
                }
            }
            return false;
        }
    }
}
