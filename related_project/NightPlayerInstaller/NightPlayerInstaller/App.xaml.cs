// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Windows;
using NightPlayerInstaller.Core;
using NightPlayerInstaller.ViewModels;
using NightPlayerInstaller.Views;

namespace NightPlayerInstaller
{
    /// <summary>
    /// 应用入口。命令行参数：
    ///   --simulate          模拟模式：不碰串口/esptool，用假设备走完整流程（界面验收用）
    ///   --selftest          无界面自检：校验固件包并按模拟模式跑一遍流程，退出码 0/1
    ///   --manifest &lt;path&gt; 指定 manifest.json（开发调试）
    ///   --esptool &lt;path&gt;   指定 esptool.exe（开发调试）
    /// </summary>
    public partial class App : Application
    {
        protected override void OnStartup(StartupEventArgs e)
        {
            base.OnStartup(e);

            var options = CommandLineOptions.Parse(e.Args);

            if (options.SelfTest)
            {
                // 自检模式不开窗口：用控制台输出结果，进程退出码表示成败
                int exitCode = SelfTest.Run(options);
                Shutdown(exitCode);
                return;
            }

            if (options.ListPorts)
            {
                // 串口枚举诊断（等待页识别不到设备时先跑这个）
                int exitCode = Diagnostics.ListPorts();
                Shutdown(exitCode);
                return;
            }

            if (!string.IsNullOrEmpty(options.ProbePort))
            {
                // 设备诊断：只跑一次真实探测，把 esptool 原始输出写进日志
                int exitCode = Diagnostics.Probe(options.ManifestPath, options.EsptoolPath, options.ProbePort);
                Shutdown(exitCode);
                return;
            }

            if (!string.IsNullOrEmpty(options.FlashPort))
            {
                // 无界面刷写（开发期回归/脚本化测试）
                int exitCode = Diagnostics.Flash(options.ManifestPath, options.EsptoolPath,
                    options.FlashPort, options.FlashEraseNvs);
                Shutdown(exitCode);
                return;
            }

            if (!string.IsNullOrEmpty(options.ScreenshotDir))
            {
                // 界面截图（文档配图 / 布局核对），不进入交互流程
                int exitCode = ScreenshotMode.Run(options.ScreenshotDir, options);
                Shutdown(exitCode);
                return;
            }

            var vm = new MainViewModel(options);
            var window = new MainWindow { DataContext = vm };
            MainWindow = window;
            window.Show();

            // 启动后立刻定位固件包；找不到会弹提示（对应设计稿第一页之前的检查）
            window.Dispatcher.BeginInvoke(new Action(async () => await vm.InitializeAsync()));
        }
    }
}
