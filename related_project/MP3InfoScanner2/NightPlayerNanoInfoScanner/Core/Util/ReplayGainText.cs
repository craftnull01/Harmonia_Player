using System;
using System.Globalization;
using System.Text;

namespace NightPlayerNanoInfoScanner.Core.Util
{
    /// <summary>
    /// ReplayGain 文本 → dB。兼容 "−8.84 dB"、"-8.84dB"、"8.84"、逗号小数点等写法。
    /// ID3 TXXX、Vorbis comment、MP4 freeform 共用。
    /// </summary>
    public static class ReplayGainText
    {
        public static bool TryParseDb(string text, out double value)
        {
            value = 0;
            if (string.IsNullOrEmpty(text))
            {
                return false;
            }

            var sb = new StringBuilder(text.Length);
            foreach (char c in text)
            {
                if (c == '\u2212' || c == '\u2013' || c == '\u2014' || c == '\uFF0D')
                {
                    sb.Append('-');
                }
                else if (c == ',')
                {
                    sb.Append('.');
                }
                else
                {
                    sb.Append(c);
                }
            }

            string normalized = sb.ToString();
            int i = 0;
            while (i < normalized.Length &&
                   !(char.IsDigit(normalized[i]) || normalized[i] == '-' || normalized[i] == '+' || normalized[i] == '.'))
            {
                i++;
            }

            int start = i;
            while (i < normalized.Length &&
                   (char.IsDigit(normalized[i]) || normalized[i] == '-' || normalized[i] == '+' || normalized[i] == '.'))
            {
                i++;
            }

            if (i <= start)
            {
                return false;
            }

            string number = normalized.Substring(start, i - start);
            return double.TryParse(number, NumberStyles.Float, CultureInfo.InvariantCulture, out value);
        }
    }
}
