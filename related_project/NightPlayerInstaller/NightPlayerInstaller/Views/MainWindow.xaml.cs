// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System.ComponentModel;
using System.Windows;
using NightPlayerInstaller.ViewModels;

namespace NightPlayerInstaller.Views
{
    public partial class MainWindow : Window
    {
        public MainWindow()
        {
            InitializeComponent();
        }

        private MainViewModel Vm => DataContext as MainViewModel;

        private void OnWindowClosing(object sender, CancelEventArgs e)
        {
            if (Vm != null && !Vm.ConfirmClose())
            {
                e.Cancel = true;
            }
        }
    }
}
