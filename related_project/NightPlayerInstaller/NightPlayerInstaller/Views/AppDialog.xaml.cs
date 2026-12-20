// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System.Windows;
using System.Windows.Media;

namespace NightPlayerInstaller.Views
{
    public enum AppDialogKind
    {
        Info,
        Warning,
        Error,
    }

    /// <summary>
    /// 自绘提示/确认框，替代系统 MessageBox：跟随主题、居中于主窗口，
    /// 与电脑版扫描工具的对话框保持一致。
    /// </summary>
    public partial class AppDialog : Window
    {
        private AppDialog()
        {
            InitializeComponent();
            // 跟随主窗口图标（图标来自品牌配置，可整体替换）
            Icon = Application.Current?.MainWindow?.Icon;
        }

        public static void Info(string message, string title = "提示")
            => ShowCore(message, title, AppDialogKind.Info, confirm: false);

        public static void Warning(string message, string title = "提示")
            => ShowCore(message, title, AppDialogKind.Warning, confirm: false);

        public static void Error(string message, string title = "出错了")
            => ShowCore(message, title, AppDialogKind.Error, confirm: false);

        /// <summary>确认框：确定返回 true，取消/关闭返回 false。</summary>
        public static bool Confirm(string message, string title = "确认", string okText = "确定")
            => ShowCore(message, title, AppDialogKind.Warning, confirm: true, okText: okText);

        /// <summary>--screenshots 用：建一个不弹出的对话框实例，便于渲染成图片核对样式。</summary>
        internal static AppDialog CreatePreview(string message, AppDialogKind kind)
        {
            var dialog = new AppDialog { Title = "提示" };
            ApplyContent(dialog, message, kind, confirm: true, okText: "确定");
            return dialog;
        }

        private static bool ShowCore(string message, string title, AppDialogKind kind,
            bool confirm, string okText = "确定")
        {
            var dialog = new AppDialog { Title = title };

            Window owner = Application.Current?.MainWindow;
            if (owner != null && owner.IsLoaded)
            {
                dialog.Owner = owner;
            }
            else
            {
                dialog.WindowStartupLocation = WindowStartupLocation.CenterScreen;
            }

            ApplyContent(dialog, message, kind, confirm, okText);
            return dialog.ShowDialog() == true;
        }

        private static void ApplyContent(AppDialog dialog, string message, AppDialogKind kind,
            bool confirm, string okText)
        {
            dialog.MessageText.Text = message ?? "";
            dialog.CancelButton.Visibility = confirm ? Visibility.Visible : Visibility.Collapsed;
            dialog.OkButton.Content = okText;

            switch (kind)
            {
                case AppDialogKind.Warning:
                    dialog.IconBox.Background = new SolidColorBrush(Color.FromRgb(0x9D, 0x5D, 0x00));
                    dialog.IconText.Text = "!";
                    break;
                case AppDialogKind.Error:
                    dialog.IconBox.Background = new SolidColorBrush(Color.FromRgb(0xC4, 0x2B, 0x1C));
                    dialog.IconText.Text = "×";
                    break;
                default:
                    dialog.IconBox.Background = new SolidColorBrush(Color.FromRgb(0x00, 0x67, 0xC0));
                    dialog.IconText.Text = "i";
                    break;
            }
        }

        private void OnOkClick(object sender, RoutedEventArgs e) => DialogResult = true;

        private void OnCancelClick(object sender, RoutedEventArgs e) => DialogResult = false;
    }
}
