// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System.Windows;
using System.Windows.Controls;
using NightPlayerInstaller.ViewModels;

namespace NightPlayerInstaller.Views
{
    public partial class ConnectPage : UserControl
    {
        public ConnectPage()
        {
            InitializeComponent();
        }

        private MainViewModel Vm => DataContext as MainViewModel;

        private void OnCancel(object sender, RoutedEventArgs e) => Vm?.CancelAndExit();

        private async void OnNext(object sender, RoutedEventArgs e)
        {
            if (Vm != null) await Vm.NextFromConnectAsync();
        }

        private async void OnRefreshPorts(object sender, RoutedEventArgs e)
        {
            if (Vm != null) await Vm.RefreshPortsAsync();
        }

        private async void OnBrowseEsptool(object sender, RoutedEventArgs e)
        {
            var dialog = new Microsoft.Win32.OpenFileDialog
            {
                Title = "选择 esptool.exe",
                Filter = "esptool.exe|esptool.exe|可执行文件|*.exe|所有文件|*.*",
                CheckFileExists = true,
            };
            if (dialog.ShowDialog() == true && Vm != null)
            {
                await Vm.ApplyEsptoolPathAsync(dialog.FileName);
            }
        }
    }
}
