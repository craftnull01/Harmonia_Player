using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    public interface IAudioTagReader
    {
        /// <summary>可读的扩展名（含点，小写）。</summary>
        string Extension { get; }

        /// <summary>显示用格式名，例如 "MP3" / "WAV"。</summary>
        string FormatName { get; }

        AudioTagInfo Read(string filePath);
    }
}
