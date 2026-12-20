// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System.Windows;
using System.Windows.Controls;
using NightPlayerInstaller.ViewModels;

namespace NightPlayerInstaller.Views
{
    public partial class InstallPage : UserControl
    {
        public InstallPage()
        {
            InitializeComponent();
        }

        private MainViewModel Vm => DataContext as MainViewModel;

        /// <summary>日志框跟随最新一行滚动（安装日志只能往外长）。</summary>
        private void OnLogTextChanged(object sender, TextChangedEventArgs e)
        {
            LogBox.ScrollToEnd();
        }

        private async void OnRetry(object sender, RoutedEventArgs e)
        {
            if (Vm != null) await Vm.RetryAsync();
        }

        private void OnExit(object sender, RoutedEventArgs e)
        {
            if (Vm == null) return;
            if (!Vm.ConfirmClose()) return;
            Vm.CancelAndExit();
        }
    }
}
