using System;
using System.Collections.Generic;
using System.IO;

namespace NightPlayerNanoInfoScanner.Core.Formats
{
    /// <summary>
    /// 扩展名 → 标签读取器。v1 只注册 MP3 / WAV；后续加 OGG/FLAC/M4A/AAC
    /// 只需实现 IAudioTagReader 并在这里注册，扫描器和 UI 不用改。
    /// </summary>
    public sealed class TagReaderRegistry
    {
        private readonly Dictionary<string, IAudioTagReader> _readers =
            new Dictionary<string, IAudioTagReader>(StringComparer.OrdinalIgnoreCase);

        public static TagReaderRegistry CreateDefault()
        {
            var registry = new TagReaderRegistry();
            registry.Register(new Mp3TagReader());
            registry.Register(new WavTagReader());
            registry.Register(new OggTagReader());
            registry.Register(new FlacTagReader());
            registry.Register(new Mp4TagReader());
            registry.Register(new AacTagReader());
            return registry;
        }

        public void Register(IAudioTagReader reader)
        {
            if (reader == null || string.IsNullOrEmpty(reader.Extension))
            {
                return;
            }
            _readers[reader.Extension] = reader;
        }

        public IEnumerable<string> SupportedExtensions => _readers.Keys;

        public bool TryGetReader(string filePath, out IAudioTagReader reader)
        {
            reader = null;
            if (string.IsNullOrEmpty(filePath))
            {
                return false;
            }
            return _readers.TryGetValue(Path.GetExtension(filePath), out reader);
        }

        public bool IsSupported(string filePath)
        {
            return TryGetReader(filePath, out _);
        }
    }
}
