using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using Microsoft.Win32;
using NightPlayerNanoInfoScanner.Core.Formats;
using NightPlayerNanoInfoScanner.Core.Models;
using NightPlayerNanoInfoScanner.Core.Scan;
using NightPlayerNanoInfoScanner.Services;
using NightPlayerNanoInfoScanner.Views;

namespace NightPlayerNanoInfoScanner.ViewModels
{
    public sealed class MainViewModel : ObservableObject
    {
        private readonly AppSettings _settings;
        private readonly TagReaderRegistry _registry = TagReaderRegistry.CreateDefault();
        private readonly List<LogItem> _allLog = new List<LogItem>();
        private Window _window;
        private CancellationTokenSource _cancellation;
        private Task _scanTask;
        private byte[] _lastCoverBytes;

        private string _libraryPath = "";
        private ScanMode _mode = ScanMode.ScanAndSave;
        private ModeOption _selectedMode;
        private bool _forceRescan;
        private bool _extractLyrics;
        private bool _isScanning;

        private double _progressValue;
        private string _progressText = "0 / 0";
        private string _percentText = "0%";
        private string _elapsedText = "—";
        private string _etaText = "";
        private string _statsText = "写入 0 · 歌词 0 · 跳过 0 · 警告 0 · 失败 0";
        private string _statusText = "选择一个音乐库开始";
        private long _lastCoverUpdateTicks;

        private string _currentTitle = "";
        private string _currentSubtitle = "";
        private string _currentGainText = "";
        private string _currentFormatText = "";
        private string _currentPath = "";
        private ImageSource _currentCover;
        private bool _hasCurrentCover;

        private string _totalText = "0";
        private string _writtenText = "0";
        private string _skippedText = "0";
        private string _warningText = "0";
        private string _errorText = "0";
        private string _logCountText = "0 条";
        private bool _isLogEmpty = true;
        private string _selectedFilter = "全部";

        public MainViewModel()
        {
            _settings = AppSettings.Load();

            // 便携用法：exe 放在 SD 卡根目录、且旁边已有 .ecov 时，直接把 exe 所在目录当作音乐库
            // （与旧工具 Release 版“扫描 exe 所在目录”一致）。
            string exeDirectory = (AppDomain.CurrentDomain.BaseDirectory ?? "").TrimEnd('\\', '/');
            if (!string.IsNullOrEmpty(exeDirectory) &&
                Directory.Exists(Path.Combine(exeDirectory, ".ecov")))
            {
                _libraryPath = exeDirectory;
            }
            else
            {
                _libraryPath = _settings.LibraryPath ?? "";
            }

            Modes = new[]
            {
                new ModeOption("扫描并保存", ScanMode.ScanAndSave),
                new ModeOption("仅体检", ScanMode.CheckOnly),
                new ModeOption("只提取歌词", ScanMode.LyricsOnly),
            };

            // 每次启动默认“扫描并保存”；模式不再从配置恢复，避免上次停在“仅体检”后误以为在写盘
            _mode = ScanMode.ScanAndSave;
            foreach (var option in Modes)
            {
                if (option.Value == _mode)
                {
                    _selectedMode = option;
                    break;
                }
            }
            if (_selectedMode == null)
            {
                _selectedMode = Modes[0];
            }

            _forceRescan = _settings.ForceRescan;
            _extractLyrics = _settings.ExtractLyrics;

            BrowseCommand = new RelayCommand(Browse, () => !IsScanning);
            StartCommand = new RelayCommand(StartScan, () => !IsScanning && !string.IsNullOrWhiteSpace(LibraryPath));
            CancelCommand = new RelayCommand(CancelScan, () => IsScanning);
            ClearLogCommand = new RelayCommand(ClearLog);
            SaveLogCommand = new RelayCommand(SaveLog, () => _allLog.Count > 0);
            OpenOutputCommand = new RelayCommand(OpenOutput, () => !string.IsNullOrEmpty(LibraryPath));
            WifiCommand = new RelayCommand(WriteWifiConfig, () => !string.IsNullOrEmpty(LibraryPath));

            UpdateIdleStatus();
        }

        public string LibraryPath
        {
            get => _libraryPath;
            set
            {
                if (SetProperty(ref _libraryPath, value))
                {
                    OnPropertyChanged(nameof(OutputPathText));
                    OnPropertyChanged(nameof(CanStart));
                    UpdateIdleStatus();
                    CommandManager.InvalidateRequerySuggested();
                }
            }
        }

        public string OutputPathText
        {
            get
            {
                if (string.IsNullOrWhiteSpace(LibraryPath))
                {
                    return "扫描结果写入 <音乐库>\\.ecov";
                }
                return "输出：" + Path.Combine(LibraryPath, ".ecov") + "（与固件 /sdcard/.ecov 对应）";
            }
        }

        public bool CanStart => !string.IsNullOrWhiteSpace(LibraryPath) && !IsScanning;

        public ModeOption[] Modes { get; }

        public ModeOption SelectedMode
        {
            get => _selectedMode;
            set
            {
                if (value == null || !SetProperty(ref _selectedMode, value))
                {
                    return;
                }
                _mode = value.Value;
                OnPropertyChanged(nameof(ModeDescription));
                UpdateIdleStatus();
            }
        }

        public string ModeDescription
        {
            get
            {
                switch (_mode)
                {
                    case ScanMode.CheckOnly:
                        return "只逐首检查标签/封面是否有效，不写任何文件。";
                    case ScanMode.Compare:
                        return "把解析结果与 .ecov 里的基线逐项对比，用于回归验证。";
                    case ScanMode.LyricsOnly:
                        return "只把标签里的内嵌歌词（USLT/SYLT、Vorbis LYRICS、MP4 ©lyr）写成 .ecov 下的 .lrc；不写 .npd、不解码封面。";
                    default:
                        return "增量写入 .ecov（.npd 已比源文件新则跳过），封面归一化为 460×460；勾选“提取歌词”时顺带写 .lrc。";
                }
            }
        }

        public bool ForceRescan
        {
            get => _forceRescan;
            set => SetProperty(ref _forceRescan, value);
        }

        /// <summary>
        /// “扫描并保存”时是否提取内嵌歌词。默认开；只在 .npd 需要生成/重写时检查歌词，
        /// 增量跳过的文件不会重复读取歌词。
        /// </summary>
        public bool ExtractLyrics
        {
            get => _extractLyrics;
            set => SetProperty(ref _extractLyrics, value);
        }

        public bool IsScanning
        {
            get => _isScanning;
            private set
            {
                if (SetProperty(ref _isScanning, value))
                {
                    OnPropertyChanged(nameof(CanStart));
                    OnPropertyChanged(nameof(IsIdle));
                    CommandManager.InvalidateRequerySuggested();
                }
            }
        }

        public bool IsIdle => !IsScanning;

        public double ProgressValue
        {
            get => _progressValue;
            private set => SetProperty(ref _progressValue, value);
        }

        public string ProgressText
        {
            get => _progressText;
            private set => SetProperty(ref _progressText, value);
        }

        public string PercentText
        {
            get => _percentText;
            private set => SetProperty(ref _percentText, value);
        }

        public string ElapsedText
        {
            get => _elapsedText;
            private set => SetProperty(ref _elapsedText, value);
        }

        public string EtaText
        {
            get => _etaText;
            private set => SetProperty(ref _etaText, value);
        }

        public string StatsText
        {
            get => _statsText;
            private set => SetProperty(ref _statsText, value);
        }

        public string StatusText
        {
            get => _statusText;
            private set => SetProperty(ref _statusText, value);
        }

        public string CurrentTitle
        {
            get => string.IsNullOrEmpty(_currentTitle) ? "等待扫描" : _currentTitle;
            private set
            {
                if (SetProperty(ref _currentTitle, value))
                {
                    OnPropertyChanged(nameof(CurrentTitle));
                }
            }
        }

        public string CurrentSubtitle
        {
            get => string.IsNullOrEmpty(_currentSubtitle) ? "封面与标签信息会显示在这里" : _currentSubtitle;
            private set
            {
                if (SetProperty(ref _currentSubtitle, value))
                {
                    OnPropertyChanged(nameof(CurrentSubtitle));
                }
            }
        }

        public string CurrentGainText
        {
            get => _currentGainText;
            private set => SetProperty(ref _currentGainText, value);
        }

        public string CurrentFormatText
        {
            get => _currentFormatText;
            private set => SetProperty(ref _currentFormatText, value);
        }

        public string CurrentPath
        {
            get => _currentPath;
            private set => SetProperty(ref _currentPath, value);
        }

        public ImageSource CurrentCover
        {
            get => _currentCover;
            private set => SetProperty(ref _currentCover, value);
        }

        public bool HasCurrentCover
        {
            get => _hasCurrentCover;
            private set => SetProperty(ref _hasCurrentCover, value);
        }

        public string TotalText
        {
            get => _totalText;
            private set => SetProperty(ref _totalText, value);
        }

        public string WrittenText
        {
            get => _writtenText;
            private set => SetProperty(ref _writtenText, value);
        }

        public string SkippedText
        {
            get => _skippedText;
            private set => SetProperty(ref _skippedText, value);
        }

        public string WarningText
        {
            get => _warningText;
            private set => SetProperty(ref _warningText, value);
        }

        public string ErrorText
        {
            get => _errorText;
            private set => SetProperty(ref _errorText, value);
        }

        public string LogCountText
        {
            get => _logCountText;
            private set => SetProperty(ref _logCountText, value);
        }

        public bool IsLogEmpty
        {
            get => _isLogEmpty;
            private set => SetProperty(ref _isLogEmpty, value);
        }

        public ObservableCollection<LogItem> VisibleLog { get; } = new ObservableCollection<LogItem>();

        public string[] FilterOptions { get; } = { "全部", "只看警告", "只看错误" };

        public string SelectedFilter
        {
            get => _selectedFilter;
            set
            {
                if (SetProperty(ref _selectedFilter, value))
                {
                    RebuildLog();
                }
            }
        }

        public ICommand BrowseCommand { get; }
        public ICommand StartCommand { get; }
        public ICommand CancelCommand { get; }
        public ICommand ClearLogCommand { get; }
        public ICommand SaveLogCommand { get; }
        public ICommand OpenOutputCommand { get; }
        public ICommand WifiCommand { get; }

        public void AttachWindow(Window window)
        {
            _window = window;
            window.Closing += OnWindowClosing;
            UpdateIdleStatus();
        }

        /// <summary>拖拽文件夹到窗口时调用。</summary>
        public void SetLibraryFromDrop(string path)
        {
            if (Directory.Exists(path) && !IsScanning)
            {
                LibraryPath = path;
            }
        }

        private void Browse()
        {
            IntPtr owner = _window != null ? new WindowInteropHelper(_window).Handle : IntPtr.Zero;
            string picked = FolderPicker.PickFolder(owner, "选择音乐库根目录", LibraryPath);
            if (!string.IsNullOrEmpty(picked))
            {
                LibraryPath = picked;
            }
        }

        private void StartScan()
        {
            if (IsScanning)
            {
                return;
            }

            string library = (LibraryPath ?? "").Trim().TrimEnd('\\', '/');
            if (!Directory.Exists(library))
            {
                MessageDialog.Warning(_window, "音乐库目录不存在：" + library, "无法开始");
                return;
            }

            ResetRunState();

            var options = new ScanOptions
            {
                LibraryRoot = library,
                OutputRoot = Path.Combine(library, ".ecov"),
                BaselineRoot = Path.Combine(library, ".ecov"),
                Mode = _mode,
                Force = _forceRescan,
                // “只提取歌词”模式永远提取；其它模式跟随勾选框
                ExtractLyrics = _mode == ScanMode.LyricsOnly || _extractLyrics,
                VerboseLog = false,
                VerifyCoverPixels = true,
                // 按用户要求：与原版一致，逐目录递归、串行扫描（减少随机 I/O 与封面预览刷新）
                MaxDegreeOfParallelism = 1,
            };
            // 直接跟随注册表，新增格式读取器时 UI 不用再改
            options.Extensions = new HashSet<string>(_registry.SupportedExtensions, StringComparer.OrdinalIgnoreCase);

            _settings.LibraryPath = library;
            _settings.ForceRescan = _forceRescan;
            _settings.ExtractLyrics = _extractLyrics;
            _settings.Save();

            _cancellation = new CancellationTokenSource();
            IsScanning = true;
            StatusText = "正在扫描…";
            ElapsedText = "0:00";
            EtaText = "";

            var scanner = new LibraryScanner(_registry);
            scanner.Log += entry => Dispatch(() => AppendLog(new LogItem(entry)));
            scanner.Progress += snapshot => Dispatch(() => ApplyProgress(snapshot));

            var token = _cancellation.Token;
            _scanTask = Task.Run(() =>
            {
                try
                {
                    var result = scanner.Run(options, token);
                    Dispatch(() => OnScanFinished(result));
                }
                catch (OperationCanceledException)
                {
                    Dispatch(OnScanCancelled);
                }
                catch (Exception ex)
                {
                    Dispatch(() => OnScanFailed(ex));
                }
            });
        }

        private void CancelScan()
        {
            if (_cancellation == null)
            {
                return;
            }
            try
            {
                _cancellation.Cancel();
                StatusText = "正在停止（等待当前文件处理完）…";
            }
            catch
            {
                // 忽略
            }
        }

        private void ResetRunState()
        {
            ProgressValue = 0;
            ProgressText = "0 / 0";
            PercentText = "0%";
            ElapsedText = "0:00";
            EtaText = "";
            TotalText = "0";
            WrittenText = "0";
            SkippedText = "0";
            WarningText = "0";
            ErrorText = "0";
            StatsText = "写入 0 · 歌词 0 · 跳过 0 · 警告 0 · 失败 0";
            CurrentTitle = "";
            CurrentSubtitle = "";
            CurrentGainText = "";
            CurrentFormatText = "";
            CurrentPath = "";
            CurrentCover = null;
            HasCurrentCover = false;
            _lastCoverBytes = null;
        }

        private void ApplyProgress(ScanProgressSnapshot snapshot)
        {
            int total = snapshot.Total;
            int completed = snapshot.Completed;
            double percent = total <= 0 ? 0 : completed * 100.0 / total;

            ProgressValue = percent;
            PercentText = percent.ToString("0.0") + "%";
            ProgressText = completed + " / " + total;
            TotalText = total.ToString(CultureInfo.InvariantCulture);
            WrittenText = snapshot.Written.ToString(CultureInfo.InvariantCulture);
            SkippedText = snapshot.Skipped.ToString(CultureInfo.InvariantCulture);
            WarningText = snapshot.Warnings.ToString(CultureInfo.InvariantCulture);
            ErrorText = snapshot.Errors.ToString(CultureInfo.InvariantCulture);
            StatsText = string.Format("写入 {0} · 歌词 {1} · 跳过 {2} · 警告 {3} · 失败 {4}",
                snapshot.Written, snapshot.Lyrics, snapshot.Skipped, snapshot.Warnings, snapshot.Errors);
            ElapsedText = FormatDuration(snapshot.Elapsed.TotalSeconds);

            if (completed > 0 && total > completed && snapshot.Elapsed.TotalSeconds > 0.5)
            {
                double remaining = snapshot.Elapsed.TotalSeconds / completed * (total - completed);
                EtaText = "剩余约 " + FormatDuration(remaining);
            }
            else
            {
                EtaText = "";
            }

            if (!string.IsNullOrEmpty(snapshot.CurrentPath))
            {
                CurrentTitle = snapshot.CurrentTitle;
                CurrentSubtitle = snapshot.CurrentSubtitle;
                CurrentGainText = "回放增益 " + snapshot.CurrentGainDb.ToString("0.00") + " dB";
                CurrentFormatText = snapshot.CurrentFormat;
                CurrentPath = snapshot.CurrentPath;
            }

            // 封面预览解码较贵：串行扫描时按 ~350ms 节流，不再每首歌都刷新
            long now = Stopwatch.GetTimestamp();
            bool coverDue = completed >= total ||
                            now - _lastCoverUpdateTicks > Stopwatch.Frequency / 3;

            if (!snapshot.CurrentHasCover)
            {
                // 当前曲目没有封面：清掉上一首的预览，避免“张冠李戴”
                if (HasCurrentCover)
                {
                    CurrentCover = null;
                    HasCurrentCover = false;
                }
                _lastCoverBytes = null;
                _lastCoverUpdateTicks = 0;
            }
            else if (coverDue && snapshot.CurrentCoverJpeg != null &&
                     !ReferenceEquals(snapshot.CurrentCoverJpeg, _lastCoverBytes))
            {
                _lastCoverUpdateTicks = now;
                _lastCoverBytes = snapshot.CurrentCoverJpeg;
                var image = DecodeImage(snapshot.CurrentCoverJpeg);
                if (image != null)
                {
                    CurrentCover = image;
                    HasCurrentCover = true;
                }
            }
        }

        private void OnScanFinished(ScanRunResult result)
        {
            IsScanning = false;
            ProgressValue = 100;
            PercentText = "100%";
            if (result.Statistics.Total > 0)
            {
                ProgressText = result.Statistics.Total + " / " + result.Statistics.Total;
            }
            ElapsedText = FormatDuration(result.Elapsed.TotalSeconds);
            EtaText = "";
            TotalText = result.Statistics.Total.ToString(CultureInfo.InvariantCulture);
            WrittenText = result.Statistics.Written.ToString(CultureInfo.InvariantCulture);
            SkippedText = result.Statistics.Skipped.ToString(CultureInfo.InvariantCulture);
            WarningText = result.Statistics.Warnings.ToString(CultureInfo.InvariantCulture);
            ErrorText = result.Statistics.Errors.ToString(CultureInfo.InvariantCulture);
            StatsText = string.Format("写入 {0} · 歌词 {1} · 跳过 {2} · 警告 {3} · 失败 {4}",
                result.Statistics.Written, result.Statistics.LyricsWritten, result.Statistics.Skipped,
                result.Statistics.Warnings, result.Statistics.Errors);

            if (result.Cancelled)
            {
                StatusText = "已停止：处理 " + result.Statistics.Completed + " / " + result.Statistics.Total;
                return;
            }

            StatusText = string.Format("完成：{0} 个文件，写入 {1}，歌词 {2}，跳过 {3}，警告 {4}，失败 {5}",
                result.Statistics.Total, result.Statistics.Written, result.Statistics.LyricsWritten,
                result.Statistics.Skipped, result.Statistics.Warnings, result.Statistics.Errors);
        }

        private void OnScanCancelled()
        {
            IsScanning = false;
            StatusText = "扫描已取消";
        }

        private void OnScanFailed(Exception ex)
        {
            IsScanning = false;
            StatusText = "扫描失败：" + ex.Message;
            AppendLog(new LogItem(LogLevel.Error, "扫描失败：" + ex, DateTime.Now));
            MessageDialog.Error(_window, "扫描失败：\r\n" + ex.Message);
        }

        private void AppendLog(LogItem item)
        {
            _allLog.Add(item);
            if (_allLog.Count > 5000)
            {
                _allLog.RemoveRange(0, 500);
            }

            if (MatchesFilter(item))
            {
                VisibleLog.Add(item);
                if (VisibleLog.Count > 3000)
                {
                    VisibleLog.RemoveAt(0);
                }
            }

            IsLogEmpty = VisibleLog.Count == 0;
            LogCountText = _allLog.Count + " 条";
            CommandManager.InvalidateRequerySuggested();
        }

        private bool MatchesFilter(LogItem item)
        {
            switch (SelectedFilter)
            {
                case "只看警告":
                    return item.Level == LogLevel.Warning;
                case "只看错误":
                    return item.Level == LogLevel.Error;
                default:
                    return true;
            }
        }

        private void RebuildLog()
        {
            VisibleLog.Clear();
            foreach (var item in _allLog)
            {
                if (MatchesFilter(item))
                {
                    VisibleLog.Add(item);
                }
            }
            IsLogEmpty = VisibleLog.Count == 0;
        }

        private void ClearLog()
        {
            _allLog.Clear();
            VisibleLog.Clear();
            IsLogEmpty = true;
            LogCountText = "0 条";
            CommandManager.InvalidateRequerySuggested();
        }

        private void SaveLog()
        {
            var dialog = new SaveFileDialog
            {
                Title = "保存运行日志",
                FileName = "scanlog.txt",
                Filter = "文本文件 (*.txt)|*.txt|所有文件 (*.*)|*.*",
                InitialDirectory = string.IsNullOrEmpty(LibraryPath) ? null : Path.Combine(LibraryPath, ".ecov"),
            };
            if (dialog.ShowDialog(_window) != true)
            {
                return;
            }

            try
            {
                var builder = new StringBuilder();
                foreach (var item in _allLog)
                {
                    builder.Append(item.TimeText).Append(" [").Append(LevelName(item.Level)).Append("] ")
                        .AppendLine(item.Message);
                }
                File.WriteAllText(dialog.FileName, builder.ToString(), new UTF8Encoding(false));
                StatusText = "日志已保存：" + dialog.FileName;
            }
            catch (Exception ex)
            {
                MessageDialog.Error(_window, "保存失败：" + ex.Message);
            }
        }

        private void OpenOutput()
        {
            string path = Path.Combine(LibraryPath, ".ecov");
            if (!Directory.Exists(path))
            {
                MessageDialog.Info(_window, "还没有生成 .ecov 目录。先扫描一次吧。");
                return;
            }
            try
            {
                Process.Start("explorer.exe", "\"" + path + "\"");
            }
            catch (Exception ex)
            {
                MessageDialog.Warning(_window, "打开失败：" + ex.Message);
            }
        }

        private void WriteWifiConfig()
        {
            if (string.IsNullOrWhiteSpace(LibraryPath) || !Directory.Exists(LibraryPath))
            {
                MessageDialog.Info(_window, "请先选择一个音乐库目录。");
                return;
            }

            var dialog = new WifiConfigWindow(LibraryPath) { Owner = _window };
            dialog.ShowDialog();
        }

        private void OnWindowClosing(object sender, System.ComponentModel.CancelEventArgs e)
        {
            if (IsScanning)
            {
                bool exit = MessageDialog.Confirm(_window,
                    "扫描仍在进行。现在退出会中断本次扫描（已写入的 .npd 不受影响）。\r\n确定退出吗？",
                    "确认退出");
                if (!exit)
                {
                    e.Cancel = true;
                    return;
                }
                try
                {
                    _cancellation?.Cancel();
                }
                catch
                {
                    // 忽略
                }
            }

            _settings.LibraryPath = LibraryPath;
            _settings.ForceRescan = ForceRescan;
            _settings.ExtractLyrics = ExtractLyrics;
            _settings.Save();
        }

        private void UpdateIdleStatus()
        {
            if (IsScanning)
            {
                return;
            }

            if (string.IsNullOrWhiteSpace(LibraryPath))
            {
                StatusText = "选择一个音乐库开始";
            }
            else if (Directory.Exists(LibraryPath))
            {
                StatusText = "就绪 · " + LibraryPath;
            }
            else
            {
                StatusText = "目录不存在：" + LibraryPath;
            }
        }

        private void Dispatch(Action action)
        {
            if (_window == null)
            {
                action();
                return;
            }

            var dispatcher = _window.Dispatcher;
            if (dispatcher.CheckAccess())
            {
                action();
            }
            else
            {
                dispatcher.BeginInvoke(DispatcherPriority.Background, action);
            }
        }

        private static ImageSource DecodeImage(byte[] bytes)
        {
            if (bytes == null || bytes.Length == 0)
            {
                return null;
            }

            try
            {
                var image = new BitmapImage();
                using (var stream = new MemoryStream(bytes, writable: false))
                {
                    image.BeginInit();
                    image.CacheOption = BitmapCacheOption.OnLoad;
                    image.StreamSource = stream;
                    image.EndInit();
                }
                image.Freeze();
                return image;
            }
            catch
            {
                return null;
            }
        }

        private static string FormatDuration(double seconds)
        {
            if (double.IsNaN(seconds) || double.IsInfinity(seconds) || seconds < 0)
            {
                return "—";
            }
            var span = TimeSpan.FromSeconds(seconds);
            return span.TotalHours >= 1
                ? string.Format("{0}:{1:00}:{2:00}", (int)span.TotalHours, span.Minutes, span.Seconds)
                : string.Format("{0}:{1:00}", span.Minutes, span.Seconds);
        }

        private static string LevelName(LogLevel level)
        {
            switch (level)
            {
                case LogLevel.Success: return "完成";
                case LogLevel.Warning: return "警告";
                case LogLevel.Error: return "错误";
                default: return "信息";
            }
        }
    }
}
