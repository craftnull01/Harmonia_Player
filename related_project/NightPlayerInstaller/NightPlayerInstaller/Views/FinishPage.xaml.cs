// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System.Windows;
using System.Windows.Controls;
using NightPlayerInstaller.ViewModels;

namespace NightPlayerInstaller.Views
{
    public partial class FinishPage : UserControl
    {
        public FinishPage()
        {
            InitializeComponent();
        }

        private void OnExit(object sender, RoutedEventArgs e)
        {
            (DataContext as MainViewModel)?.CancelAndExit();
        }
    }
}
