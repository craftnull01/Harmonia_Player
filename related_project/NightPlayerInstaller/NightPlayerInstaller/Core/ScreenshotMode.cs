// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using NightPlayerInstaller.ViewModels;
using NightPlayerInstaller.Views;

namespace NightPlayerInstaller.Core
{
    /// <summary>
    /// 界面截图模式（--screenshots &lt;目录&gt;）：把五个页面依次渲染成 PNG。
    /// 用途：文档配图、以及无设备时核对布局（不需要真的插播放器）。
    /// </summary>
    public static class ScreenshotMode
    {
        public static int Run(string outputDir, CommandLineOptions options)
        {
            ConsoleIo.Attach();
            var log = new StringBuilder();
            try
            {
                Directory.CreateDirectory(outputDir);

                string manifest = options.ManifestPath;
                if (string.IsNullOrEmpty(manifest) || !File.Exists(manifest))
                {
                    manifest = SelfTest.CreateSyntheticPackage();
                    log.AppendLine("使用临时假固件包：" + manifest);
                }

                var previewOptions = CommandLineOptions.Parse(new[] { "--simulate", "--manifest", manifest });
                var vm = new MainViewModel(previewOptions);
                vm.InitializeAsync().GetAwaiter().GetResult();

                var window = new MainWindow
                {
                    DataContext = vm,
                    WindowStartupLocation = WindowStartupLocation.Manual,
                    Left = 40,
                    Top = 40,
                    ShowInTaskbar = false,
                };
                window.Show();
                window.UpdateLayout();
                log.AppendLine($"窗口图标：{window.Icon?.Width}x{window.Icon?.Height}（来自品牌配置）");

                foreach (InstallerPage page in new[]
                         {
                             InstallerPage.Welcome, InstallerPage.Connect, InstallerPage.Confirm,
                             InstallerPage.Install, InstallerPage.Finish,
                         })
                {
                    vm.PreviewFill(page);
                    window.UpdateLayout();
                    // 让绑定/布局都跑完再截图
                    window.Dispatcher.Invoke(() => { }, System.Windows.Threading.DispatcherPriority.ApplicationIdle);
                    window.UpdateLayout();

                    string path = Path.Combine(outputDir, $"ui-{PageName(page)}.png");
                    // 渲染窗口内容而不是 Window 本身：Window 的尺寸含标题栏，
                    // 直接渲染会在底部留一条白边
                    SaveVisual((FrameworkElement)window.Content, path);
                    log.AppendLine("已保存 " + path);
                }

                // 顺便渲染一下自绘对话框（确认框），核对样式，文案与真实运行时同源
                InstallerBranding previewBrand = InstallerBranding.CreateDefault();
                AppDialog dialog = AppDialog.CreatePreview(
                    previewBrand.Expand(previewBrand.ProbeConfirm, "COM11"),
                    AppDialogKind.Warning);
                dialog.WindowStartupLocation = WindowStartupLocation.Manual;
                dialog.Left = 80;
                dialog.Top = 80;
                dialog.Show();
                dialog.UpdateLayout();
                dialog.Dispatcher.Invoke(() => { }, System.Windows.Threading.DispatcherPriority.ApplicationIdle);
                dialog.UpdateLayout();
                string dialogPath = Path.Combine(outputDir, "ui-dialog.png");
                SaveVisual((FrameworkElement)dialog.Content, dialogPath);
                log.AppendLine("已保存 " + dialogPath);
                dialog.Close();

                window.Close();
                return 0;
            }
            catch (Exception ex)
            {
                log.AppendLine("[FAIL] 截图失败：" + ex);
                return 1;
            }
            finally
            {
                string logPath = Path.Combine(Path.GetTempPath(), "NightPlayerInstaller_screenshots.log");
                try { File.WriteAllText(logPath, log.ToString(), new UTF8Encoding(false)); } catch { }
                Console.Write(log.ToString());
                Console.Out.Flush();
            }
        }

        private static string PageName(InstallerPage page)
        {
            switch (page)
            {
                case InstallerPage.Welcome: return "welcome";
                case InstallerPage.Connect: return "connect";
                case InstallerPage.Confirm: return "confirm";
                case InstallerPage.Install: return "install";
                default: return "finish";
            }
        }

        /// <summary>把视觉树渲染成 PNG（WPF 自身渲染，不依赖屏幕截图权限）。</summary>
        private static void SaveVisual(FrameworkElement element, string path)
        {
            double dpi = 96;
            int width = (int)Math.Ceiling(element.ActualWidth * dpi / 96.0);
            int height = (int)Math.Ceiling(element.ActualHeight * dpi / 96.0);
            if (width <= 0 || height <= 0) throw new InvalidOperationException("窗口尺寸为 0，无法截图");

            var bitmap = new RenderTargetBitmap(width, height, dpi, dpi, PixelFormats.Pbgra32);
            bitmap.Render(element);
            var encoder = new PngBitmapEncoder();
            encoder.Frames.Add(BitmapFrame.Create(bitmap));
            using (var stream = File.Create(path))
            {
                encoder.Save(stream);
            }
        }
    }
}
