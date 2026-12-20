using System;
using NightPlayerNanoInfoScanner.Core.Imaging;
using NightPlayerNanoInfoScanner.Core.Scan;

namespace NightPlayerNanoInfoScanner.Core.Npd
{
    /// <summary>新扫描结果与基线 .npd 的逐项对比。</summary>
    public static class NpdComparer
    {
        public static NpdComparison Compare(NpdFile baseline, FileScanResult scan, byte[] newCoverJpeg, bool verifyPixels)
        {
            var result = new NpdComparison
            {
                BaselineTitle = baseline.Title,
                BaselineSubtitle = baseline.Subtitle,
                BaselineGain = baseline.GainQ16,
                BaselineCoverLength = baseline.HasCover ? baseline.Jpeg.Length : 0,
            };

            result.TitleEqual = string.Equals(baseline.Title, scan.Title, StringComparison.Ordinal);
            result.SubtitleEqual = string.Equals(baseline.Subtitle, scan.Subtitle, StringComparison.Ordinal);
            result.GainEqual = baseline.GainQ16 == scan.GainQ16;
            result.GainDelta = (int)((long)scan.GainQ16 - baseline.GainQ16);

            bool baselineHasCover = baseline.HasCover;
            bool newHasCover = newCoverJpeg != null && newCoverJpeg.Length > 0;
            result.CoverPresenceEqual = baselineHasCover == newHasCover;
            result.CoverBytesEqual = BytesEqual(baseline.Jpeg, newCoverJpeg);

            if (!result.SubtitleEqual &&
                string.IsNullOrWhiteSpace(baseline.Subtitle) &&
                !string.IsNullOrWhiteSpace(scan.Subtitle))
            {
                // 旧工具在“只有艺术家 / 只有专辑”时会把副标题写成空串（三目运算符反了）。
                result.SubtitleExpectedOldBugFix = true;
            }

            if (result.CoverPresenceEqual && baselineHasCover && !result.CoverBytesEqual && verifyPixels)
            {
                try
                {
                    result.CoverPixelMae = CoverProcessor.ComputePixelMae(baseline.Jpeg, newCoverJpeg);
                }
                catch
                {
                    result.CoverPixelMae = double.NaN;
                }
            }

            return result;
        }

        private static bool BytesEqual(byte[] a, byte[] b)
        {
            if (a == null || a.Length == 0)
            {
                return b == null || b.Length == 0;
            }
            if (b == null || a.Length != b.Length)
            {
                return false;
            }
            for (int i = 0; i < a.Length; i++)
            {
                if (a[i] != b[i])
                {
                    return false;
                }
            }
            return true;
        }
    }
}
