using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Core.Imaging
{
    /// <summary>
    /// 封面归一化：任意内嵌图片 → 460×460 JPEG（与播放器屏幕同分辨率）。
    /// 规则沿用旧工具：正方形（宽高差 ≤10px）直接铺满；否则等比缩放 + 黑底居中。
    /// </summary>
    public static class CoverProcessor
    {
        public const int CoverSize = 460;
        public const int MaxJpegBytes = 256 * 1024; // 固件 song_meta 的上限
        private const int SquareTolerance = 10;

        /// <summary>
        /// 依次尝试候选图片，返回第一张能成功解码并归一化的 JPEG。
        /// 失败原因写入 notes，便于日志定位。
        /// </summary>
        public static byte[] TryCreateCover(IEnumerable<CoverCandidate> candidates, out string usedMime,
            out string error, List<string> notes = null)
        {
            usedMime = "";
            error = "";

            if (candidates == null)
            {
                return null;
            }

            foreach (var candidate in candidates)
            {
                if (candidate?.Data == null || candidate.Data.Length == 0)
                {
                    continue;
                }

                try
                {
                    byte[] jpeg = ConvertToCover(candidate.Data);
                    if (jpeg != null && jpeg.Length > 0)
                    {
                        usedMime = candidate.Mime;
                        return jpeg;
                    }
                }
                catch (Exception ex)
                {
                    error = ex.Message;
                    notes?.Add("封面解码失败：" + ex.Message);
                }
            }

            return null;
        }

        /// <summary>把任意图片字节转成 460×460 JPEG（调用方负责线程安全，GDI+ 可并发）。</summary>
        public static byte[] ConvertToCover(byte[] imageBytes)
        {
            using (var sourceStream = new MemoryStream(imageBytes, writable: false))
            using (var source = Image.FromStream(sourceStream, useEmbeddedColorManagement: false, validateImageData: false))
            {
                // 与旧工具完全一致：默认 Bitmap（32bppArgb）+ 默认插值 + 默认 JPEG 质量
                using (var canvas = new Bitmap(CoverSize, CoverSize))
                {
                    using (var graphics = Graphics.FromImage(canvas))
                    {
                        graphics.SmoothingMode = SmoothingMode.HighQuality;
                        graphics.CompositingQuality = CompositingQuality.HighQuality;
                        graphics.Clear(Color.Black);

                        int width = source.Width;
                        int height = source.Height;
                        if (Math.Abs(width - height) > SquareTolerance)
                        {
                            float scale = CoverSize / (float)Math.Max(width, height);
                            int renderWidth = (int)Math.Round(width * scale);
                            int renderHeight = (int)Math.Round(height * scale);
                            graphics.DrawImage(source,
                                CoverSize / 2 - renderWidth / 2,
                                CoverSize / 2 - renderHeight / 2,
                                renderWidth,
                                renderHeight);
                        }
                        else
                        {
                            graphics.DrawImage(source, 0, 0, CoverSize, CoverSize);
                        }
                    }

                    return EncodeJpeg(canvas);
                }
            }
        }

        private static byte[] EncodeJpeg(Bitmap bitmap)
        {
            // 与旧工具完全一致：ImageFormat.Jpeg 的默认质量（GDI+ 内部约 90 左右，
            // 不是 75；显式传 75 会让产物从 ~72KB 掉到 ~44KB，和既有 .npd 对不上）。
            byte[] data;
            using (var stream = new MemoryStream())
            {
                bitmap.Save(stream, ImageFormat.Jpeg);
                data = stream.ToArray();
            }

            if (data.Length <= MaxJpegBytes)
            {
                return data;
            }

            // 极端情况下（噪点封面）逐级降质量，保证固件 256KB 上限
            foreach (long quality in new long[] { 85, 75, 65, 55, 45 })
            {
                data = EncodeJpegWithQuality(bitmap, quality);
                if (data.Length <= MaxJpegBytes)
                {
                    return data;
                }
            }
            return data;
        }

        private static byte[] EncodeJpegWithQuality(Bitmap bitmap, long quality)
        {
            using (var stream = new MemoryStream())
            {
                var encoder = FindEncoder(ImageFormat.Jpeg);
                if (encoder == null)
                {
                    bitmap.Save(stream, ImageFormat.Jpeg);
                }
                else
                {
                    using (var parameters = new EncoderParameters(1))
                    using (var parameter = new EncoderParameter(System.Drawing.Imaging.Encoder.Quality, quality))
                    {
                        parameters.Param[0] = parameter;
                        bitmap.Save(stream, encoder, parameters);
                    }
                }
                return stream.ToArray();
            }
        }

        private static ImageCodecInfo FindEncoder(ImageFormat format)
        {
            foreach (var codec in ImageCodecInfo.GetImageEncoders())
            {
                if (codec.FormatID == format.Guid)
                {
                    return codec;
                }
            }
            return null;
        }

        /// <summary>
        /// 两张 JPEG 的像素平均绝对误差（0~255，按 8 像素步长采样）。
        /// 用于对比模式判断“封面是不是同一张图”，而不是逐字节比较（JPEG 编码器版本可能不同）。
        /// </summary>
        public static double ComputePixelMae(byte[] jpegA, byte[] jpegB)
        {
            if (jpegA == null || jpegB == null)
            {
                return double.NaN;
            }

            using (var streamA = new MemoryStream(jpegA, false))
            using (var streamB = new MemoryStream(jpegB, false))
            using (var a = new Bitmap(streamA))
            using (var b = new Bitmap(streamB))
            {
                if (a.Width != b.Width || a.Height != b.Height)
                {
                    return double.NaN;
                }

                const int step = 8;
                long sum = 0;
                long count = 0;
                for (int y = 0; y < a.Height; y += step)
                {
                    for (int x = 0; x < a.Width; x += step)
                    {
                        Color ca = a.GetPixel(x, y);
                        Color cb = b.GetPixel(x, y);
                        sum += Math.Abs(ca.R - cb.R) + Math.Abs(ca.G - cb.G) + Math.Abs(ca.B - cb.B);
                        count += 3;
                    }
                }
                return count == 0 ? 0 : sum / (double)count;
            }
        }
    }
}
