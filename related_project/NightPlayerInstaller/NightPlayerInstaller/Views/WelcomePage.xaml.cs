// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System.Windows;
using System.Windows.Controls;
using NightPlayerInstaller.ViewModels;

namespace NightPlayerInstaller.Views
{
    public partial class WelcomePage : UserControl
    {
        public WelcomePage()
        {
            InitializeComponent();
        }

        private MainViewModel Vm => DataContext as MainViewModel;

        private void OnCancel(object sender, RoutedEventArgs e) => Vm?.CancelAndExit();

        private async void OnNext(object sender, RoutedEventArgs e)
        {
            if (Vm != null) await Vm.NextFromWelcomeAsync();
        }
    }
}
