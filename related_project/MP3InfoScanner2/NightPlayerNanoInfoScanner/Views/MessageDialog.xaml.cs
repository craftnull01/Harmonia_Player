using System.Windows;
using System.Windows.Media;

namespace NightPlayerNanoInfoScanner.Views
{
    public enum MessageDialogKind
    {
        Info,
        Warning,
        Error,
    }

    /// <summary>
    /// 自绘提示框：替代系统 MessageBox，跟随 WPF 主题、居中于父窗口，
    /// 避免 Win32 MessageBox 的经典样式与主界面不一致。
    /// </summary>
    public partial class MessageDialog : Window
    {
        private MessageDialog()
        {
            InitializeComponent();
        }

        public static void Info(Window owner, string message, string title = "提示")
        {
            ShowCore(owner, message, title, MessageDialogKind.Info, confirm: false);
        }

        public static void Warning(Window owner, string message, string title = "提示")
        {
            ShowCore(owner, message, title, MessageDialogKind.Warning, confirm: false);
        }

        public static void Error(Window owner, string message, string title = "出错了")
        {
            ShowCore(owner, message, title, MessageDialogKind.Error, confirm: false);
        }

        /// <summary>确认框：确定返回 true，取消/关闭返回 false。</summary>
        public static bool Confirm(Window owner, string message, string title = "确认")
        {
            return ShowCore(owner, message, title, MessageDialogKind.Warning, confirm: true);
        }

        private static bool ShowCore(Window owner, string message, string title,
            MessageDialogKind kind, bool confirm)
        {
            var dialog = new MessageDialog
            {
                Title = title,
            };
            if (owner != null && owner.IsLoaded)
            {
                dialog.Owner = owner;
            }
            else
            {
                dialog.WindowStartupLocation = WindowStartupLocation.CenterScreen;
            }

            dialog.MessageText.Text = message ?? "";
            dialog.CancelButton.Visibility = confirm ? Visibility.Visible : Visibility.Collapsed;
            dialog.OkButton.Content = "确定";

            switch (kind)
            {
                case MessageDialogKind.Warning:
                    dialog.IconBox.Background = new SolidColorBrush(Color.FromRgb(0x9D, 0x5D, 0x00));
                    dialog.IconText.Text = "!";
                    break;
                case MessageDialogKind.Error:
                    dialog.IconBox.Background = new SolidColorBrush(Color.FromRgb(0xC4, 0x2B, 0x1C));
                    dialog.IconText.Text = "×";
                    break;
                default:
                    dialog.IconBox.Background = new SolidColorBrush(Color.FromRgb(0x00, 0x67, 0xC0));
                    dialog.IconText.Text = "i";
                    break;
            }

            return dialog.ShowDialog() == true;
        }

        private void OnOkClick(object sender, RoutedEventArgs e)
        {
            DialogResult = true;
        }

        private void OnCancelClick(object sender, RoutedEventArgs e)
        {
            DialogResult = false;
        }
    }
}
