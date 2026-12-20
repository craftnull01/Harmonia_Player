// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.Linq;
using System.Management;
using System.Text.RegularExpressions;

namespace NightPlayerInstaller.Core
{
    /// <summary>一个串口设备（WMI Win32_PnPEntity 的一行）。</summary>
    public sealed class PortEntry
    {
        public string Port;        // "COM11"
        public string Name;        // "USB 串行设备 (COM11)"
        public string DeviceId;    // "USB\VID_303A&PID_1001&MI_00\8&..."
        public string Vid;         // "303A"（大写十六进制，拿不到为空）
        public string Pid;

        /// <summary>ESP32-S31 的 USB-Serial/JTAG 固定是 Espressif VID 303A。</summary>
        public bool IsEspressif =>
            string.Equals(Vid, "303A", StringComparison.OrdinalIgnoreCase) ||
            (DeviceId ?? "").IndexOf("VID_303A", StringComparison.OrdinalIgnoreCase) >= 0;

        /// <summary>下拉框里显示的文字。</summary>
        public string Display => string.IsNullOrWhiteSpace(Name) ? Port : $"{Port} · {Name}";

        public int PortNumber =>
            int.TryParse(new string(Port.Where(char.IsDigit).ToArray()), out int n) ? n : 999;
    }

    /// <summary>
    /// 枚举当前串口设备。做法与 idfc 的 ComHelper 一致：查 Win32_PnPEntity 里带 COM 的名字，
    /// 再从 DeviceID 里抠出 VID/PID（USB 路径原样展示在确认页）。
    /// </summary>
    public static class SerialPorts
    {
        private static readonly Regex ComRegex = new Regex(@"\(COM(\d+)\)", RegexOptions.Compiled);
        private static readonly Regex VidRegex = new Regex(@"VID_([0-9A-Fa-f]{4})", RegexOptions.Compiled);
        private static readonly Regex PidRegex = new Regex(@"PID_([0-9A-Fa-f]{4})", RegexOptions.Compiled);

        /// <summary>枚举失败（WMI 异常）时返回空表，不抛给 UI。</summary>
        public static List<PortEntry> List()
        {
            var result = new List<PortEntry>();
            try
            {
                using (var searcher = new ManagementObjectSearcher(
                    "select DeviceID,Name from Win32_PnPEntity where Name like '%(COM%'"))
                using (ManagementObjectCollection collection = searcher.Get())
                {
                    foreach (ManagementObject item in collection)
                    {
                        string name = Convert.ToString(item["Name"]);
                        string deviceId = Convert.ToString(item["DeviceID"]);
                        Match m = ComRegex.Match(name ?? "");
                        if (!m.Success) continue;

                        var entry = new PortEntry
                        {
                            Port = "COM" + m.Groups[1].Value,
                            Name = name,
                            DeviceId = deviceId ?? "",
                        };
                        Match vid = VidRegex.Match(entry.DeviceId);
                        if (vid.Success) entry.Vid = vid.Groups[1].Value.ToUpperInvariant();
                        Match pid = PidRegex.Match(entry.DeviceId);
                        if (pid.Success) entry.Pid = pid.Groups[1].Value.ToUpperInvariant();
                        result.Add(entry);
                    }
                }
            }
            catch
            {
                // WMI 服务异常时静默返回空表，UI 会继续轮询
            }

            if (result.Count == 0)
            {
                // WMI 不可用（被策略/安全软件挡住、或 WMI 服务异常）时退到注册表枚举：
                // 拿不到设备名/VID/PID，但至少能手动选串口继续刷写。
                try
                {
                    foreach (string name in System.IO.Ports.SerialPort.GetPortNames())
                    {
                        string port = name.Trim();
                        if (port.Length == 0) continue;
                        result.Add(new PortEntry { Port = port, Name = port, DeviceId = "" });
                    }
                }
                catch
                {
                    // 连 SerialPort 都拿不到就返回空表，让 UI 继续轮询
                }
            }

            return result.OrderBy(p => p.PortNumber).ToList();
        }
    }
}
