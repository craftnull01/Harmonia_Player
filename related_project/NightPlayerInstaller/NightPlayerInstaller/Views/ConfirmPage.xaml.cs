// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System.Windows;
using System.Windows.Controls;
using NightPlayerInstaller.ViewModels;

namespace NightPlayerInstaller.Views
{
    public partial class ConfirmPage : UserControl
    {
        public ConfirmPage()
        {
            InitializeComponent();
        }

        private MainViewModel Vm => DataContext as MainViewModel;

        private async void OnBack(object sender, RoutedEventArgs e)
        {
            if (Vm != null) await Vm.BackToConnectAsync();
        }

        private async void OnStart(object sender, RoutedEventArgs e)
        {
            if (Vm != null) await Vm.StartInstallAsync();
        }
    }
}
