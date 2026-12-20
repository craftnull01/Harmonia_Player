// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Media;
using System.Windows.Threading;
using NightPlayerInstaller.Core;
using NightPlayerInstaller.Views;

namespace NightPlayerInstaller.ViewModels
{
    public enum InstallerPage
    {
        Welcome,
        Connect,
        Confirm,
        Install,
        Finish,
    }

    /// <summary>
    /// 安装流程状态机 + 所有页面绑定的数据。
    /// 页面切换：Welcome → Connect → Confirm → Install →（成功自动跳转）Finish。
    /// </summary>
    public sealed class MainViewModel : INotifyPropertyChanged
    {
        private readonly CommandLineOptions _options;
        private readonly Dispatcher _dispatcher;

        private FirmwarePackage _package;
        private EsptoolRunner _runner;
        private IDeviceSession _session;
        private string _esptoolError;
        private string _selectedChip = "";
        private CancellationTokenSource _watchCts;
        private CancellationTokenSource _installCts;

        /// <summary>品牌配置（窗口标题、设备名、文案、图标/图片），见 branding.json。</summary>
        private InstallerBranding _brand = InstallerBranding.CreateDefault();

        /// <summary>串口快照：用于判断「新增/减少」的端口。</summary>
        private readonly List<PortEntry> _snapshot = new List<PortEntry>();

        public MainViewModel(CommandLineOptions options)
        {
            _options = options;
            _dispatcher = Application.Current.Dispatcher;

            // 先用编进 exe 的 branding.json 把界面填满；固件包读出来后再用 manifest 覆盖，
            // 这样窗口刚显示时标题/品牌图就已经是对的，不会闪一下空白
            ApplyBranding(InstallerBranding.CreateDefault(), null);
        }

        // ====================================================================
        // 事件
        // ====================================================================
        public event PropertyChangedEventHandler PropertyChanged;

        private void Raise([CallerMemberName] string name = null)
        {
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
        }

        private bool Set<T>(ref T field, T value, [CallerMemberName] string name = null)
        {
            if (Equals(field, value)) return false;
            field = value;
            Raise(name);
            return true;
        }

        // ====================================================================
        // 页面
        // ====================================================================
        private InstallerPage _page = InstallerPage.Welcome;
        public InstallerPage Page
        {
            get => _page;
            private set
            {
                if (!Set(ref _page, value)) return;
                Raise(nameof(IsWelcomePage));
                Raise(nameof(IsConnectPage));
                Raise(nameof(IsConfirmPage));
                Raise(nameof(IsInstallPage));
                Raise(nameof(IsFinishPage));
            }
        }

        public bool IsWelcomePage => Page == InstallerPage.Welcome;
        public bool IsConnectPage => Page == InstallerPage.Connect;
        public bool IsConfirmPage => Page == InstallerPage.Confirm;
        public bool IsInstallPage => Page == InstallerPage.Install;
        public bool IsFinishPage => Page == InstallerPage.Finish;

        // ====================================================================
        // 固件包信息
        // ====================================================================
        private string _productName = "NightPlayer";
        public string ProductName
        {
            get => _productName;
            private set => Set(ref _productName, value);
        }

        private string _packageSummary = "";
        public string PackageSummary
        {
            get => _packageSummary;
            private set => Set(ref _packageSummary, value);
        }

        public string WindowTitle => _brand.Expand(_brand.WindowTitle) + (_options.Simulate ? "（模拟模式）" : "");

        // ====================================================================
        // 品牌配置（branding.json 打底 → manifest 的 installer 段覆盖）
        // ====================================================================
        /// <summary>目标设备名（如 FakePodNano Pro），确认页第三个勾选框用。</summary>
        public string DeviceName => _brand.TargetDeviceName;

        public string WelcomeTitle => _brand.Expand(_brand.WelcomeTitle);
        public string WelcomeBody => _brand.Expand(_brand.WelcomeBody);
        public string ConnectTitle => _brand.Expand(_brand.ConnectTitle);
        public string ConnectionGuide => _brand.Expand(_brand.ConnectionGuide);
        public string ConfirmTitle => _brand.Expand(_brand.ConfirmTitle);
        public string AckSettingsText => _brand.Expand(_brand.AckSettings);
        public string AckDeviceText => _brand.Expand(_brand.AckDevice);
        public string EraseNvsText => _brand.Expand(_brand.EraseNvs);
        public string FinishTitle => _brand.Expand(_brand.FinishTitle);
        public string FinishBody => _brand.Expand(_brand.FinishBody);

        /// <summary>左侧品牌图（默认编进 exe，也可用包内文件替换）。</summary>
        public ImageSource BannerImage { get; private set; }

        /// <summary>连接页示意图（默认编进 exe，也可用包内文件替换）。</summary>
        public ImageSource ConnectionGuideImage { get; private set; }

        /// <summary>窗口图标（默认编进 exe 的 icon，也可用包内文件替换）。</summary>
        public ImageSource WindowIcon { get; private set; }

        /// <summary>应用一层品牌配置并重新加载图片素材。</summary>
        private void ApplyBranding(InstallerBranding brand, string assetBaseDir)
        {
            _brand = brand;

            // 素材解析不到就留空：窗口退化成 exe 自带图标、页面不显示图片，流程不受影响
            BannerImage = AssetLoader.Load(brand.BannerImage, assetBaseDir);
            ConnectionGuideImage = AssetLoader.Load(brand.ConnectionGuideImage, assetBaseDir);
            WindowIcon = AssetLoader.Load(brand.Icon, assetBaseDir);

            Raise(nameof(WindowTitle));
            Raise(nameof(DeviceName));
            Raise(nameof(WelcomeTitle));
            Raise(nameof(WelcomeBody));
            Raise(nameof(ConnectTitle));
            Raise(nameof(ConnectionGuide));
            Raise(nameof(ConfirmTitle));
            Raise(nameof(AckSettingsText));
            Raise(nameof(AckDeviceText));
            Raise(nameof(EraseNvsText));
            Raise(nameof(FinishTitle));
            Raise(nameof(FinishBody));
            Raise(nameof(BannerImage));
            Raise(nameof(ConnectionGuideImage));
            Raise(nameof(WindowIcon));
        }

        // ====================================================================
        // 等待设备页
        // ====================================================================
        public ObservableCollection<PortEntry> Ports { get; } = new ObservableCollection<PortEntry>();

        /// <summary>手动选择设备（勾选后停止自动检测，显示串口下拉框 + 刷新）。</summary>
        private bool _manualSelect;
        public bool ManualSelect
        {
            get => _manualSelect;
            set
            {
                if (!Set(ref _manualSelect, value)) return;
                if (_manualSelect) EnterManualMode();
                else _ = StartWatchingAsync(probeIfAlreadyConnected: false);
            }
        }

        /// <summary>手动模式下选中的串口。</summary>
        private PortEntry _selectedPort;
        public PortEntry SelectedPort
        {
            get => _selectedPort;
            set
            {
                if (!Set(ref _selectedPort, value)) return;
                Raise(nameof(CanGoNextFromConnect));
            }
        }

        /// <summary>自动模式检测到的、命中搜索规则（Espressif VID 303A）的设备。</summary>
        private PortEntry _detectedPort;
        public PortEntry DetectedPort
        {
            get => _detectedPort;
            private set
            {
                if (!Set(ref _detectedPort, value)) return;
                Raise(nameof(CanGoNextFromConnect));
            }
        }

        private string _connectStatus = "正在等待设备…";
        public string ConnectStatus
        {
            get => _connectStatus;
            private set => Set(ref _connectStatus, value);
        }

        private string _connectErrorText = "";
        public string ConnectErrorText
        {
            get => _connectErrorText;
            private set => Set(ref _connectErrorText, value);
        }

        private string _connectHintText = "";
        public string ConnectHintText
        {
            get => _connectHintText;
            private set => Set(ref _connectHintText, value);
        }

        private bool _busy;
        public bool Busy
        {
            get => _busy;
            private set
            {
                if (!Set(ref _busy, value)) return;
                Raise(nameof(CanGoNextFromConnect));
                Raise(nameof(CanStartInstall));
            }
        }

        private bool _esptoolMissing;
        public bool EsptoolMissing
        {
            get => _esptoolMissing;
            private set => Set(ref _esptoolMissing, value);
        }

        /// <summary>下一步：自动模式下要有「检测到的设备」，手动模式下要有「选中的串口」。</summary>
        public bool CanGoNextFromConnect =>
            !Busy && string.IsNullOrEmpty(_esptoolError) &&
            (ManualSelect ? SelectedPort != null : DetectedPort != null);

        // ====================================================================
        // 确认页
        // ====================================================================
        private string _portText = "";
        public string PortText
        {
            get => _portText;
            private set => Set(ref _portText, value);
        }

        private string _usbPathText = "";
        public string UsbPathText
        {
            get => _usbPathText;
            private set => Set(ref _usbPathText, value);
        }

        private string _chipText = "";
        public string ChipText
        {
            get => _chipText;
            private set => Set(ref _chipText, value);
        }

        private bool _ackDanger;
        public bool AckDanger
        {
            get => _ackDanger;
            set
            {
                if (!Set(ref _ackDanger, value)) return;
                Raise(nameof(CanStartInstall));
            }
        }

        /// <summary>「我确认连接的设备是 xxx」：和风险确认一样必须手动勾选。</summary>
        private bool _ackDevice;
        public bool AckDevice
        {
            get => _ackDevice;
            set
            {
                if (!Set(ref _ackDevice, value)) return;
                Raise(nameof(CanStartInstall));
            }
        }

        private bool _eraseNvs;
        public bool EraseNvs
        {
            get => _eraseNvs;
            set
            {
                if (!Set(ref _eraseNvs, value)) return;
                Raise(nameof(InstallPlanText));
            }
        }

        private string _confirmErrorText = "";
        public string ConfirmErrorText
        {
            get => _confirmErrorText;
            private set => Set(ref _confirmErrorText, value);
        }

        public bool CanStartInstall => !Busy && AckDanger && AckDevice && !string.IsNullOrEmpty(_selectedChip);

        public string InstallPlanText
        {
            get
            {
                if (_package == null) return "";
                int count = _package.Steps.Count + (EraseNvs ? _package.FactoryResetSteps.Count : 0);
                long bytes = _package.TotalBytes + (EraseNvs ? _package.FactoryResetSteps.Sum(s => s.Size) : 0);
                string reset = EraseNvs ? "，并清空 NVS 设置分区" : "";
                return $"将写入 {count} 段数据（约 {FormatBytes(bytes)}）{reset}。";
            }
        }

        // ====================================================================
        // 安装页
        // ====================================================================
        private string _stepText = "准备安装…";
        public string StepText
        {
            get => _stepText;
            private set => Set(ref _stepText, value);
        }

        private double _progress;
        public double Progress
        {
            get => _progress;
            private set => Set(ref _progress, value);
        }

        private string _logText = "";
        public string LogText
        {
            get => _logText;
            private set => Set(ref _logText, value);
        }

        private bool _isRunning;
        public bool IsRunning
        {
            get => _isRunning;
            private set
            {
                if (!Set(ref _isRunning, value)) return;
                Raise(nameof(ShowRetryButtons));
            }
        }

        private bool _isDone;
        public bool IsDone
        {
            get => _isDone;
            private set => Set(ref _isDone, value);
        }

        private bool _hasFailed;
        public bool HasFailed
        {
            get => _hasFailed;
            private set
            {
                if (!Set(ref _hasFailed, value)) return;
                Raise(nameof(ShowRetryButtons));
            }
        }

        private string _failureText = "";
        public string FailureText
        {
            get => _failureText;
            private set => Set(ref _failureText, value);
        }

        private string _failureHint = "";
        public string FailureHint
        {
            get => _failureHint;
            private set => Set(ref _failureHint, value);
        }

        public bool ShowRetryButtons => HasFailed && !IsRunning;

        // ====================================================================
        // 安装页日志缓冲
        // ====================================================================
        private readonly List<string> _logLines = new List<string>();
        private string _transientLogLine;
        private DateTime _lastLogFlush = DateTime.MinValue;
        private DateTime _lastProgressFlush = DateTime.MinValue;

        // ====================================================================
        // 生命周期
        // ====================================================================
        public async Task InitializeAsync()
        {
            _package = FirmwarePackage.Locate(_options.ManifestPath, out string error);
            if (_package == null)
            {
                AppDialog.Error(
                    "未找到固件数据，无法开始安装。\n\n" +
                    "请先把整个安装包（压缩包）完整解压，再双击根目录里的\n" +
                    "「" + ExeDisplayName() + "」。\n\n" +
                    "详情：" + (error ?? ""),
                    "无法开始安装");
                Application.Current.Shutdown(1);
                return;
            }

            ProductName = _package.Product;
            PackageSummary = $"固件版本 {_package.DisplayVersion} · 目标芯片 " +
                             $"{InstallerBranding.ChipDisplayName(_package.Chip)} · " +
                             $"{_package.Steps.Count} 个分区 · 约 {FormatBytes(_package.TotalBytes)}";

            // 固件包里的 installer 段会覆盖 branding.json 的默认值（窗口标题/设备名/文案/素材）
            ApplyBranding(InstallerBranding.Load(_package), _package.RootDir);

            if (_options.Simulate)
            {
                _session = new SimulatedDeviceSession(_package);
            }
            else
            {
                SetupRealSession(_options.EsptoolPath);
            }

            HookSession(_session);
            Page = InstallerPage.Welcome;
            await Task.CompletedTask;
        }

        /// <summary>（重新）建立真机会话：定位 esptool，失败时把错误留在等待页并允许手动指定。</summary>
        private void SetupRealSession(string esptoolPath)
        {
            _esptoolError = null;
            EsptoolMissing = false;
            ConnectErrorText = "";
            ConnectHintText = "";

            _runner = new EsptoolRunner(esptoolPath);
            if (!_runner.Locate(_package, out string error))
            {
                _esptoolError = error;
                EsptoolMissing = true;
                ConnectErrorText = "缺少 esptool.exe，无法读取/写入设备。";
                ConnectHintText = error;
            }
            _session = new RealDeviceSession(_package, _runner, _brand);
        }

        /// <summary>用户在等待页手动指定了 esptool.exe。</summary>
        public Task ApplyEsptoolPathAsync(string path)
        {
            if (_options.Simulate || string.IsNullOrEmpty(path)) return Task.CompletedTask;
            SetupRealSession(path);
            HookSession(_session);
            ConnectStatus = "已指定 esptool.exe，正在等待设备…";
            Raise(nameof(CanGoNextFromConnect));
            if (!ManualSelect) _ = StartWatchingAsync(probeIfAlreadyConnected: false);
            return Task.CompletedTask;
        }

        private void HookSession(IDeviceSession session)
        {
            session.LogLine += line => OnUi(() => AppendLog(line));
            session.ProgressChanged += progress => OnUi(() => ApplyProgress(progress));
            session.StatusChanged += text => OnUi(() => StepText = text);
        }

        private void OnUi(Action action)
        {
            if (_dispatcher.CheckAccess()) action();
            else _dispatcher.BeginInvoke(action);
        }

        // ====================================================================
        // 页面动作
        // ====================================================================
        public async Task NextFromWelcomeAsync()
        {
            Page = InstallerPage.Connect;
            await StartWatchingAsync(probeIfAlreadyConnected: true);
        }

        public async Task BackToConnectAsync()
        {
            Page = InstallerPage.Connect;
            await StartWatchingAsync(probeIfAlreadyConnected: false);
        }

        /// <summary>
        /// 等待页的自动检测：进入时先做端口快照，之后每 700 ms 刷新。
        /// · 端口减少 → 快照同步减少；
        /// · 端口增加且命中规则（Espressif VID 303A）→ 记下来、点亮「下一步」（不自动跳页）；
        /// · 检测到的设备又拔掉 → 取消选中、按钮变灰。
        /// </summary>
        private async Task StartWatchingAsync(bool probeIfAlreadyConnected)
        {
            StopWatching();
            Ports.Clear();
            SelectedPort = null;
            DetectedPort = null;
            _snapshot.Clear();
            ConnectErrorText = "";
            ConnectHintText = "";
            ConnectStatus = _brand.Expand(_brand.ConnectWaiting);

            List<PortEntry> current = await Task.Run(() => SerialPorts.List()).ConfigureAwait(true);
            foreach (PortEntry port in current)
            {
                Ports.Add(port);
                _snapshot.Add(port);
            }

            if (_options.Simulate)
            {
                await Task.Delay(500);
                var fake = new PortEntry
                {
                    Port = "COM11",
                    Name = "USB 串行设备 (COM11)【模拟】",
                    DeviceId = @"USB\VID_303A&PID_1001&MI_00\8&89366AD&0&0000",
                    Vid = "303A",
                    Pid = "1001",
                };
                Ports.Add(fake);
                _snapshot.Add(fake);
                DetectedPort = fake;
                SelectedPort = fake;
                ConnectStatus = "已检测到 COM11（模拟），请点「下一步」继续";
                return;
            }

            if (!string.IsNullOrEmpty(_esptoolError))
            {
                ConnectStatus = "缺少 esptool.exe，无法继续";
                return;
            }

            PortEntry existing = current.FirstOrDefault(p => p.IsEspressif);
            if (probeIfAlreadyConnected && existing != null)
            {
                DetectedPort = existing;
                SelectedPort = existing;
                ConnectStatus = $"已检测到 {existing.Port}，请点「下一步」继续";
                return;
            }

            if (existing != null)
            {
                // 从确认页退回来：把刚才那个设备重新指出来，不重新跑轮询
                DetectedPort = existing;
                SelectedPort = existing;
                ConnectStatus = $"已检测到 {existing.Port}，请点「下一步」继续";
                return;
            }

            _watchCts = new CancellationTokenSource();
            CancellationToken ct = _watchCts.Token;
            try
            {
                while (!ct.IsCancellationRequested)
                {
                    await Task.Delay(700, ct).ConfigureAwait(true);
                    if (ManualSelect) break;

                    List<PortEntry> now = await Task.Run(() => SerialPorts.List(), ct).ConfigureAwait(true);
                    UpdateSnapshot(now);
                }
            }
            catch (OperationCanceledException)
            {
                // 离开页面/切到手动模式的正常结束
            }
        }

        /// <summary>用最新端口列表更新快照，并处理「新增 / 减少」。</summary>
        private void UpdateSnapshot(List<PortEntry> current)
        {
            // 减少的从快照和下拉框里去掉
            for (int i = _snapshot.Count - 1; i >= 0; i--)
            {
                if (current.All(p => p.Port != _snapshot[i].Port))
                {
                    PortEntry gone = _snapshot[i];
                    _snapshot.RemoveAt(i);
                    PortEntry inList = Ports.FirstOrDefault(p => p.Port == gone.Port);
                    if (inList != null && !ReferenceEquals(inList, SelectedPort)) Ports.Remove(inList);
                    if (DetectedPort != null && DetectedPort.Port == gone.Port)
                    {
                        DetectedPort = null;
                        SelectedPort = null;
                        ConnectStatus = $"设备 {gone.Port} 已断开，请重新插入";
                    }
                }
            }

            // 新增的进快照，命中规则就选中
            foreach (PortEntry port in current)
            {
                if (_snapshot.Any(p => p.Port == port.Port)) continue;
                _snapshot.Add(port);
                if (Ports.All(p => p.Port != port.Port)) Ports.Add(port);
                if (port.IsEspressif && DetectedPort == null)
                {
                    DetectedPort = port;
                    SelectedPort = port;
                    ConnectStatus = $"已检测到 {port.Port}，请点「下一步」继续";
                }
            }
        }

        private void StopWatching()
        {
            try { _watchCts?.Cancel(); } catch { /* 已释放 */ }
            _watchCts?.Dispose();
            _watchCts = null;
        }

        /// <summary>勾选「手动选择设备」：停掉自动检测，列出当前串口。</summary>
        private void EnterManualMode()
        {
            StopWatching();
            DetectedPort = null;
            _ = RefreshPortsAsync();
            ConnectStatus = Ports.Count == 0 ? "没有检测到任何串口" : "请选择设备后点「下一步」";
        }

        public async Task RefreshPortsAsync()
        {
            List<PortEntry> current = await Task.Run(() => SerialPorts.List()).ConfigureAwait(true);

            _snapshot.Clear();
            _snapshot.AddRange(current);

            Ports.Clear();
            foreach (PortEntry port in current) Ports.Add(port);

            if (SelectedPort == null || current.All(p => p.Port != SelectedPort.Port))
            {
                SelectedPort = current.FirstOrDefault(p => p.IsEspressif);
            }
            if (Ports.Count == 0)
            {
                ConnectStatus = "没有检测到任何串口";
            }
            else if (ManualSelect && SelectedPort == null)
            {
                ConnectStatus = "请选择设备后点「下一步」";
            }
        }

        /// <summary>等待页「下一步」：先确认（会重启设备），再读取芯片信息。</summary>
        public async Task NextFromConnectAsync()
        {
            PortEntry port = ManualSelect ? SelectedPort : DetectedPort;
            if (port == null || Busy) return;

            bool go = AppDialog.Confirm(
                _brand.Expand(_brand.ProbeConfirm, port.Port),
                "继续下一步", "继续");
            if (!go) return;

            await ProbeAndContinueAsync(port);
        }

        private async Task ProbeAndContinueAsync(PortEntry port)
        {
            if (Busy) return;
            StopWatching();
            Busy = true;
            ConnectErrorText = "";
            ConnectHintText = "";
            ConnectStatus = $"正在读取 {port.Port} 的芯片信息…（设备会重启一次）";

            try
            {
                ProbeOutcome outcome = await RunProbeOnUiAsync(port);
                if (!outcome.Ok)
                {
                    ConnectErrorText = outcome.Error;
                    ConnectHintText = outcome.Hint;
                    ConnectStatus = "未连接成功";
                    return;
                }

                _selectedChip = outcome.ChipDescription;
                PortText = port.Port;
                UsbPathText = string.IsNullOrEmpty(port.DeviceId) ? "（未知）" : port.DeviceId;
                ChipText = outcome.ChipDescription;
                ConfirmErrorText = "";
                AckDanger = false;
                AckDevice = false;
                Page = InstallerPage.Confirm;
            }
            finally
            {
                Busy = false;
            }
        }

        /// <summary>探测放到后台线程执行，避免 UI 卡住；异常也转成失败提示。</summary>
        private async Task<ProbeOutcome> RunProbeOnUiAsync(PortEntry port)
        {
            try
            {
                _installCts = new CancellationTokenSource();
                return await Task.Run(() => _session.ProbeAsync(port.Port, _installCts.Token)).ConfigureAwait(true);
            }
            catch (Exception ex)
            {
                return new ProbeOutcome { Ok = false, Error = "读取芯片信息失败。", Hint = ex.Message };
            }
            finally
            {
                _installCts?.Dispose();
                _installCts = null;
            }
        }

        // ====================================================================
        // 开始安装
        // ====================================================================
        public async Task StartInstallAsync()
        {
            if (!CanStartInstall || _package == null) return;

            var steps = new List<InstallStep>(_package.Steps);
            if (EraseNvs) steps.AddRange(_package.FactoryResetSteps);

            Page = InstallerPage.Install;
            ResetInstallUi();
            IsRunning = true;

            string port = (ManualSelect ? SelectedPort : DetectedPort)?.Port ?? "COM1";
            _installCts = new CancellationTokenSource();
            try
            {
                FlashOutcome outcome = await Task.Run(
                    () => _session.FlashAsync(port, steps, _installCts.Token)).ConfigureAwait(true);

                if (!outcome.Ok)
                {
                    HasFailed = true;
                    FailureText = string.IsNullOrEmpty(outcome.Error) ? "安装失败。" : outcome.Error;
                    FailureHint = outcome.Hint;
                    FlushLog(true);
                    return;
                }

                IsDone = true;
                Progress = 100;
                StepText = "安装完成，设备正在重启…";
                AppendLog("");
                AppendLog("安装完成，设备已重启到新固件。");
                FlushLog(true);

                // 稍等一下让用户看到 100%，然后自动进入「安装完成」页
                await Task.Delay(1400).ConfigureAwait(true);
                Page = InstallerPage.Finish;
            }
            catch (OperationCanceledException)
            {
                HasFailed = true;
                FailureText = "安装已取消。";
            }
            catch (Exception ex)
            {
                HasFailed = true;
                FailureText = "安装过程中出现异常。";
                FailureHint = ex.Message;
            }
            finally
            {
                IsRunning = false;
                _installCts?.Dispose();
                _installCts = null;
            }
        }

        private void ResetInstallUi()
        {
            _logLines.Clear();
            _transientLogLine = null;
            LogText = "";
            Progress = 0;
            HasFailed = false;
            IsDone = false;
            FailureText = "";
            FailureHint = "";
            StepText = "正在准备…";
            AppendLog("正在准备安装…");
        }

        public async Task RetryAsync()
        {
            HasFailed = false;
            Page = InstallerPage.Confirm;
            await Task.CompletedTask;
        }

        // ====================================================================
        // 进度 / 日志
        // ====================================================================
        private void ApplyProgress(InstallProgress progress)
        {
            DateTime now = DateTime.UtcNow;
            // 进度更新节流到 ~12 次/秒，避免刷爆 UI 线程
            if ((now - _lastProgressFlush).TotalMilliseconds < 80 && progress.Percent < 100)
            {
                return;
            }
            _lastProgressFlush = now;

            Progress = Math.Max(0, Math.Min(100, progress.Percent));
            if (progress.StepCount > 0 && !IsDone)
            {
                StepText = $"正在安装 （{progress.StepIndex}/{progress.StepCount}） {progress.StepTitle}";
            }

            if (progress.Address > 0)
            {
                _transientLogLine = $"Writing 0x{progress.Address:X8}…";
                FlushLog(false);
            }
        }

        private void AppendLog(string line)
        {
            if (line == null) return;
            if (_logLines.Count > 0 && _logLines[_logLines.Count - 1] == line) return;
            _logLines.Add(line);
            // 只保留最近 400 行，长时间安装也不会把界面拖慢
            if (_logLines.Count > 400) _logLines.RemoveRange(0, _logLines.Count - 400);
            FlushLog(false);
        }

        private void FlushLog(bool force)
        {
            DateTime now = DateTime.UtcNow;
            if (!force && (now - _lastLogFlush).TotalMilliseconds < 120) return;
            _lastLogFlush = now;

            var text = string.Join("\n", _logLines);
            if (!string.IsNullOrEmpty(_transientLogLine))
            {
                text += (text.Length > 0 ? "\n" : "") + _transientLogLine;
            }
            LogText = text;
        }

        // ====================================================================
        // 工具
        // ====================================================================
        /// <summary>当前 exe 的文件名（打包后会改成「XX安装工具.exe」），用于提示文案。</summary>
        private static string ExeDisplayName()
        {
            try
            {
                string path = Assembly.GetEntryAssembly()?.Location;
                if (!string.IsNullOrEmpty(path)) return Path.GetFileName(path);
            }
            catch
            {
                // 取不到就用通用名
            }
            return "安装工具.exe";
        }

        public static string FormatBytes(long bytes)
        {
            if (bytes >= 1024L * 1024) return (bytes / 1024.0 / 1024.0).ToString("0.0") + " MB";
            if (bytes >= 1024) return (bytes / 1024.0).ToString("0.0") + " KB";
            return bytes + " B";
        }

        public void CancelAndExit()
        {
            StopWatching();
            Application.Current.Shutdown(0);
        }

        /// <summary>关窗前确认：安装中不允许直接关。</summary>
        public bool ConfirmClose()
        {
            if (IsRunning)
            {
                AppDialog.Warning("正在安装固件，请不要关闭窗口。\n如果必须中断，请等本次写入结束后再试。");
                return false;
            }
            if (Page == InstallerPage.Install && HasFailed)
            {
                return AppDialog.Confirm("安装尚未完成，确定要退出吗？", "退出安装工具", "退出");
            }
            return true;
        }

        // ====================================================================
        // 仅 --screenshots 用：给每个页面填一份示例数据，方便截图核对布局
        // ====================================================================
        internal void PreviewFill(InstallerPage page)
        {
            var fakePort = new PortEntry
            {
                Port = "COM11",
                Name = "USB 串行设备 (COM11)",
                DeviceId = @"USB\VID_303A&PID_1001&MI_00\9&89366AD&0&0000",
                Vid = "303A",
                Pid = "1001",
            };

            switch (page)
            {
                case InstallerPage.Welcome:
                    Page = InstallerPage.Welcome;
                    break;

                case InstallerPage.Connect:
                    Page = InstallerPage.Connect;
                    Ports.Clear();
                    Ports.Add(fakePort);
                    SelectedPort = fakePort;
                    DetectedPort = fakePort;
                    ConnectErrorText = "";
                    ConnectHintText = "";
                    ConnectStatus = "已检测到 COM11，请点「下一步」继续";
                    break;

                case InstallerPage.Confirm:
                    Page = InstallerPage.Confirm;
                    PortText = "COM11";
                    UsbPathText = @"USB\VID_303A&PID_1001&MI_00\9&89366AD&0&0000";
                    ChipText = "ESP32-S31 (revision v0.0)";
                    _selectedChip = ChipText;
                    // 第三个勾选框故意勾上：截图里同时能看到「已勾/未勾」两种样式
                    AckDevice = true;
                    AckDanger = false;
                    EraseNvs = false;
                    break;

                case InstallerPage.Install:
                    Page = InstallerPage.Install;
                    ResetInstallUi();
                    IsRunning = true;
                    StepText = "正在安装 （3/5） 电脑版工具";
                    Progress = 46;
                    AppendLog("esptool v5.6.0");
                    AppendLog("Chip type:          ESP32-S31 (revision v0.0)");
                    AppendLog("Stub flasher running.");
                    AppendLog("Flash will be erased from 0x00010000 to 0x0034ffff...");
                    AppendLog("Wrote 3406768 bytes (2018308 compressed) at 0x00010000 in 37.2 seconds (733.1 kbit/s).");
                    AppendLog("Hash of data verified.");
                    FlushLog(true);
                    break;

                case InstallerPage.Finish:
                    // 截图预览时把安装状态收干净，否则关窗会弹「正在安装，请勿关闭」的确认框
                    IsRunning = false;
                    HasFailed = false;
                    IsDone = true;
                    Page = InstallerPage.Finish;
                    break;
            }
        }
    }
}
