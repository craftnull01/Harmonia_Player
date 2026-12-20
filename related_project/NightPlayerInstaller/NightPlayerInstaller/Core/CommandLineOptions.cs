// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.IO;

namespace NightPlayerInstaller.Core
{
    /// <summary>命令行选项（见 App.xaml.cs 顶部注释）。</summary>
    public sealed class CommandLineOptions
    {
        /// <summary>模拟模式：不访问串口、不启动 esptool，用假设备走完整流程。</summary>
        public bool Simulate { get; private set; }

        /// <summary>无界面自检模式，退出码表示成败。</summary>
        public bool SelfTest { get; private set; }

        /// <summary>显式指定的 manifest.json 路径（开发调试用）。</summary>
        public string ManifestPath { get; private set; }

        /// <summary>显式指定的 esptool.exe 路径（开发调试用）。</summary>
        public string EsptoolPath { get; private set; }

        /// <summary>设备诊断：对指定串口跑一次真实探测并把 esptool 输出写到日志（--probe COMx）。</summary>
        public string ProbePort { get; private set; }

        /// <summary>无界面刷写（开发者诊断用）：--flash COMx。</summary>
        public string FlashPort { get; private set; }

        /// <summary>无界面刷写时是否清空 NVS。</summary>
        public bool FlashEraseNvs { get; private set; }

        /// <summary>界面截图输出目录（--screenshots &lt;dir&gt;，文档/布局核对用）。</summary>
        public string ScreenshotDir { get; private set; }

        /// <summary>列出串口并标注 VID/PID（--ports，排查等待页识别不到设备用）。</summary>
        public bool ListPorts { get; private set; }

        public static CommandLineOptions Parse(string[] args)
        {
            var opt = new CommandLineOptions();
            for (int i = 0; i < args.Length; i++)
            {
                string a = args[i];
                switch (a)
                {
                    case "--simulate":
                    case "-s":
                        opt.Simulate = true;
                        break;
                    case "--selftest":
                        opt.SelfTest = true;
                        break;
                    case "--manifest":
                        opt.ManifestPath = NextValue(args, ref i, a);
                        break;
                    case "--esptool":
                        opt.EsptoolPath = NextValue(args, ref i, a);
                        break;
                    case "--probe":
                        opt.ProbePort = NextValue(args, ref i, a);
                        break;
                    case "--flash":
                        opt.FlashPort = NextValue(args, ref i, a);
                        break;
                    case "--erase-nvs":
                        opt.FlashEraseNvs = true;
                        break;
                    case "--screenshots":
                        opt.ScreenshotDir = NextValue(args, ref i, a);
                        break;
                    case "--ports":
                        opt.ListPorts = true;
                        break;
                }
            }

            if (!string.IsNullOrEmpty(opt.ManifestPath))
            {
                opt.ManifestPath = Path.GetFullPath(opt.ManifestPath);
            }
            if (!string.IsNullOrEmpty(opt.EsptoolPath))
            {
                opt.EsptoolPath = Path.GetFullPath(opt.EsptoolPath);
            }
            return opt;
        }

        private static string NextValue(string[] args, ref int i, string name)
        {
            if (i + 1 >= args.Length)
            {
                throw new ArgumentException($"参数 {name} 缺少取值");
            }
            return args[++i];
        }
    }
}
