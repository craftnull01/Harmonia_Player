using System;
using System.IO;

namespace NightPlayerNanoInfoScanner.Services
{
    /// <summary>记住上次选择的曲库和“全量重扫”开关，写在 %APPDATA%，不污染曲库目录。</summary>
    public sealed class AppSettings
    {
        public string LibraryPath = "";
        public bool ForceRescan;

        /// <summary>“扫描并保存”时是否提取内嵌歌词（默认开）。</summary>
        public bool ExtractLyrics = true;

        private static string SettingsPath
        {
            get
            {
                string directory = Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
                    "NightPlayerNanoInfoScanner");
                return Path.Combine(directory, "settings.ini");
            }
        }

        public static AppSettings Load()
        {
            var settings = new AppSettings();
            try
            {
                if (!File.Exists(SettingsPath))
                {
                    return settings;
                }

                foreach (string rawLine in File.ReadAllLines(SettingsPath))
                {
                    string line = rawLine.Trim();
                    if (line.Length == 0 || line.StartsWith("#", StringComparison.Ordinal))
                    {
                        continue;
                    }
                    int index = line.IndexOf('=');
                    if (index <= 0)
                    {
                        continue;
                    }
                    string key = line.Substring(0, index).Trim();
                    string value = line.Substring(index + 1).Trim();
                    switch (key.ToLowerInvariant())
                    {
                        case "library":
                            settings.LibraryPath = value;
                            break;
                        case "force":
                            settings.ForceRescan = value == "1";
                            break;
                        case "lyrics":
                            settings.ExtractLyrics = value == "1";
                            break;
                    }
                }
            }
            catch
            {
                // 配置读取失败不影响使用
            }
            return settings;
        }

        public void Save()
        {
            try
            {
                string directory = Path.GetDirectoryName(SettingsPath);
                if (!string.IsNullOrEmpty(directory))
                {
                    Directory.CreateDirectory(directory);
                }
                File.WriteAllLines(SettingsPath, new[]
                {
                    "library=" + (LibraryPath ?? ""),
                    "force=" + (ForceRescan ? "1" : "0"),
                    "lyrics=" + (ExtractLyrics ? "1" : "0"),
                });
            }
            catch
            {
                // 配置保存失败忽略
            }
        }
    }
}
