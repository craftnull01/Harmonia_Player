using System;
using System.IO;
using System.Text;

namespace NightPlayerNanoInfoScanner.Services
{
    /// <summary>
    /// 播放器的 WiFi 对时配置：<音乐库>\.ecov\wifi.txt，三行分别是
    /// WiFi 名称 / 密码 / NTP 服务器（NTP 可省略）。与旧工具完全一致。
    /// </summary>
    public static class PlayerConfigService
    {
        public static string GetWifiConfigPath(string libraryRoot)
        {
            return Path.Combine(libraryRoot, ".ecov", "wifi.txt");
        }

        public static void Load(string libraryRoot, out string ssid, out string password, out string ntpServer)
        {
            ssid = password = ntpServer = "";
            string path = GetWifiConfigPath(libraryRoot);
            if (!File.Exists(path))
            {
                return;
            }

            string[] lines = File.ReadAllLines(path);
            if (lines.Length >= 1) ssid = lines[0];
            if (lines.Length >= 2) password = lines[1];
            if (lines.Length >= 3) ntpServer = lines[2];
        }

        public static void Save(string libraryRoot, string ssid, string password, string ntpServer)
        {
            string path = GetWifiConfigPath(libraryRoot);
            string directory = Path.GetDirectoryName(path);
            if (!string.IsNullOrEmpty(directory))
            {
                Directory.CreateDirectory(directory);
            }

            string[] lines = string.IsNullOrWhiteSpace(ntpServer)
                ? new[] { ssid, password }
                : new[] { ssid, password, ntpServer };

            File.WriteAllLines(path, lines, new UTF8Encoding(false));
        }
    }
}
