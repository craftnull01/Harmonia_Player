// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.IO;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Resources;

namespace NightPlayerInstaller.Core
{
    /// <summary>
    /// 品牌素材加载。配置里的路径可以写：
    ///   · "/Assets/xxx.png" 或 "pack://..." → 编进 exe 的资源（默认素材）；
    ///   · 相对/绝对文件路径（相对包根目录）→ 包里的文件（换素材不用重新编译）。
    /// 解析失败一律返回 fallback，保证界面不缺图、不抛异常。
    /// </summary>
    public static class AssetLoader
    {
        /// <summary>最近一次加载失败的原因（诊断用；成功时清空）。</summary>
        public static string LastError { get; private set; }

        public static ImageSource Load(string spec, string baseDir, ImageSource fallback = null)
        {
            LastError = null;
            try
            {
                if (string.IsNullOrWhiteSpace(spec)) return fallback;
                spec = spec.Trim();

                string logicalPath = null;   // 资源逻辑路径，如 "Assets/icon.ico"
                if (spec.StartsWith("pack:", StringComparison.OrdinalIgnoreCase))
                {
                    logicalPath = new Uri(spec, UriKind.Absolute).AbsolutePath.TrimStart('/');
                }
                else if (spec.StartsWith("/", StringComparison.Ordinal))
                {
                    logicalPath = spec.TrimStart('/');
                }

                byte[] data;
                string name;
                if (logicalPath != null)
                {
                    // GetResourceStream 返回的流不一定可 seek，先整块读进内存再解码
                    StreamResourceInfo response =
                        Application.GetResourceStream(new Uri(logicalPath, UriKind.Relative));
                    if (response == null)
                    {
                        LastError = "资源不存在：" + logicalPath;
                        return fallback;
                    }
                    using (Stream resourceStream = response.Stream)
                    {
                        data = ReadAll(resourceStream);
                    }
                    name = logicalPath;
                }
                else
                {
                    string path = Path.IsPathRooted(spec) || string.IsNullOrEmpty(baseDir)
                        ? spec
                        : Path.Combine(baseDir, spec);
                    if (!File.Exists(path))
                    {
                        LastError = "文件不存在：" + path;
                        return fallback;
                    }
                    using (FileStream stream = File.OpenRead(path)) data = ReadAll(stream);
                    name = path;
                }

                using (var stream = new MemoryStream(data, false))
                {
                    return Decode(stream, name);
                }
            }
            catch (Exception ex)
            {
                LastError = ex.Message;
                return fallback;
            }
        }

        private static byte[] ReadAll(Stream stream)
        {
            using (var buffer = new MemoryStream())
            {
                stream.CopyTo(buffer);
                return buffer.ToArray();
            }
        }

        /// <summary>
        /// 解码成已加载的位图（不锁文件，可跨线程绑定）。
        /// .ico 取最大的一帧：窗口图标要同时供标题栏/任务栏/Alt-Tab 缩放使用，
        /// 用最小帧放大会糊，用最大帧缩小更稳。
        /// </summary>
        private static ImageSource Decode(Stream stream, string sourceName)
        {
            bool isIcon = sourceName.EndsWith(".ico", StringComparison.OrdinalIgnoreCase);
            if (isIcon)
            {
                var decoder = new IconBitmapDecoder(stream,
                    BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad);
                BitmapFrame best = decoder.Frames[0];
                foreach (BitmapFrame frame in decoder.Frames)
                {
                    if (frame.PixelWidth > best.PixelWidth) best = frame;
                }
                if (best.CanFreeze) best.Freeze();
                return best;
            }

            var image = new BitmapImage();
            image.BeginInit();
            image.CacheOption = BitmapCacheOption.OnLoad;
            // 数据已经读进内存，不需要 IgnoreImageCache（它对 StreamSource 不适用，
            // 会抛 "键不能为 null"）
            image.CreateOptions = BitmapCreateOptions.None;
            image.StreamSource = stream;
            image.EndInit();
            image.Freeze();
            return image;
        }
    }
}
