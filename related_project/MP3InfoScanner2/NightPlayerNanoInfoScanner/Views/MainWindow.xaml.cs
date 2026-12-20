using System;
using System.Collections.Specialized;
using System.Windows;
using System.Windows.Threading;
using NightPlayerNanoInfoScanner.ViewModels;

namespace NightPlayerNanoInfoScanner.Views
{
    public partial class MainWindow : Window
    {
        public MainWindow()
        {
            InitializeComponent();
        }

        private void OnWindowLoaded(object sender, RoutedEventArgs e)
        {
            if (DataContext is MainViewModel viewModel)
            {
                viewModel.VisibleLog.CollectionChanged += OnVisibleLogChanged;
                ScrollLogToEnd();
            }
        }

        private void OnVisibleLogChanged(object sender, NotifyCollectionChangedEventArgs e)
        {
            if (e.Action == NotifyCollectionChangedAction.Add ||
                e.Action == NotifyCollectionChangedAction.Reset)
            {
                Dispatcher.BeginInvoke(new Action(ScrollLogToEnd), DispatcherPriority.Background);
            }
        }

        private void ScrollLogToEnd()
        {
            if (LogList != null && LogList.Items.Count > 0)
            {
                LogList.ScrollIntoView(LogList.Items[LogList.Items.Count - 1]);
            }
        }

        private void OnWindowDrop(object sender, DragEventArgs e)
        {
            if (!(DataContext is MainViewModel viewModel) || !e.Data.GetDataPresent(DataFormats.FileDrop))
            {
                return;
            }

            if (e.Data.GetData(DataFormats.FileDrop) is string[] paths && paths.Length > 0)
            {
                viewModel.SetLibraryFromDrop(paths[0]);
            }
        }
    }
}
