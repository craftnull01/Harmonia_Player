using System.Windows;
using System.Windows.Threading;

namespace NightPlayerNanoInfoScanner
{
    public partial class App : Application
    {
        protected override void OnStartup(StartupEventArgs e)
        {
            base.OnStartup(e);

            DispatcherUnhandledException += OnDispatcherUnhandledException;

            var viewModel = new ViewModels.MainViewModel();
            var window = new Views.MainWindow { DataContext = viewModel };
            MainWindow = window;
            viewModel.AttachWindow(window);
            window.Show();
        }

        private void OnDispatcherUnhandledException(object sender, DispatcherUnhandledExceptionEventArgs e)
        {
            // 界面线程异常不要让进程直接消失：用自绘对话框提示，尽量让用户保存现场
            string detail = e.Exception.Message;
            if (e.Exception.InnerException != null)
            {
                detail += "\r\n\r\n" + e.Exception.InnerException.Message;
            }

            Views.MessageDialog.Error(MainWindow,
                "程序遇到未处理的错误：\r\n\r\n" + detail +
                "\r\n\r\n如果正在扫描，已写入的 .npd 不受影响。");
            e.Handled = true;
        }
    }
}
