using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.Primitives;
using Avalonia.Input;
using Avalonia.Interactivity;
using Avalonia.Styling;
using Avalonia.Threading;
using AirMirror.AirPlay;

namespace AirMirror;

public partial class MainWindow : Window {
    private readonly Settings _settings;
    private readonly AirPlayService _service = new();
    private readonly bool _isMacOS;
    private IntPtr _videoViewHandle;
    private IntPtr _windowHandle;

    public MainWindow() {
        InitializeComponent();

        _settings = Settings.Load();

        // 恢复持久化的设置
        GainSlider.Value = _settings.Gain;
        GainText.Text = $"{(int)(_settings.Gain * 100)}%";
        DeviceNameBox.Text = _settings.DeviceName;
        GuideDeviceNameText.Text = $"3. 选择「{_settings.DeviceName}」";
        PasswordBox.Text = _settings.Password;
        NotifySwitch.IsChecked = _settings.NotifyOnConnection;
        ThemeCombo.SelectedIndex = _settings.Theme switch { "Light" => 1, "Dark" => 2, _ => 0 };
        ApplySavedTheme();
        Topmost = _settings.Topmost;
        UpdatePinButton();

        // 平台适配：仅在 macOS 启用扩展标题栏(内容延伸到交通灯按钮区域)
        _isMacOS = RuntimeInformation.IsOSPlatform(OSPlatform.OSX);
        if (_isMacOS) {
            ExtendClientAreaToDecorationsHint = true;
            ExtendClientAreaTitleBarHeightHint = 28;
        }
        LocalNetworkButton.IsVisible = _isMacOS;

        // 悬浮层自动隐藏计时器:连接中鼠标静止一段时间后淡出
        _chromeTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(2.5) };
        _chromeTimer.Tick += (_, _) => {
            _chromeTimer.Stop();
            if (_mirroring && !_flyoutOpen) HideChrome();
        };

        // 实时统计:连接中每秒从原生计数器差分出帧率/码率
        _statsTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
        _statsTimer.Tick += (_, _) => UpdateStats();
    }

    protected override void OnOpened(EventArgs e) {
        base.OnOpened(e);
        _service.ServerEvent += OnAirPlayEvent;
        // 视频视图嵌入窗口视图层级的最底部(悬浮层之下),见 airplay_attach_video_view
        var platformHandle = TryGetPlatformHandle();
        if (_isMacOS && platformHandle is { HandleDescriptor: "NSWindow" }) {
            _windowHandle = platformHandle.Handle;
            _videoViewHandle = _service.AttachVideoView(_windowHandle);
        }
        if (SettingsButton.Flyout is Flyout flyout) {
            flyout.Opened += (_, _) => _flyoutOpen = true;
            flyout.Closed += (_, _) => _flyoutOpen = false;
        }
    }

    protected override void OnClosing(WindowClosingEventArgs e) {
        _service.ServerEvent -= OnAirPlayEvent;
        _service.Dispose();
        if (_videoViewHandle != IntPtr.Zero) {
            _service.DetachVideoView(_videoViewHandle);
            _videoViewHandle = IntPtr.Zero;
        }
        base.OnClosing(e);
    }

    // ---------- 悬浮层:自动隐藏/唤醒 ----------

    private readonly DispatcherTimer _chromeTimer;
    private bool _mirroring;   // 有设备连接时为 true,此时悬浮层才会自动隐藏
    private bool _flyoutOpen;  // 设置面板打开时不隐藏悬浮层
    // 光标是否在窗口内(进入/离开/移动事件维护)。初始 false:窗口出现时若光标本来就在
    // 副屏,未必触发过 Entered,默认 true 会把副屏上的光标误隐藏
    private bool _pointerInside;

    private void ShowChrome() {
        if (!_borderless) {
            TopBar.Opacity = 1;
            TopBar.IsHitTestVisible = true;
        }
        Toolbar.Opacity = 1;
        Toolbar.IsHitTestVisible = true;
    }

    private void HideChrome() {
        TopBar.Opacity = 0;
        TopBar.IsHitTestVisible = false;
        Toolbar.Opacity = 0;
        Toolbar.IsHitTestVisible = false;
        // 光标随悬浮层一起隐藏,鼠标一动自动恢复(macOS 原生行为);
        // 仅全屏 + 窗口激活 + 光标在窗口内时隐藏,避免切走应用或光标在副屏时误隐藏
        if (_isMacOS && WindowState == WindowState.FullScreen && IsActive && _pointerInside)
            _service.HideCursorUntilMouseMoves();
    }

    /// <summary>悬浮层在连接中即自动隐藏(全屏/窗口模式一致);光标隐藏是全屏专属,见 HideChrome。</summary>
    private bool ShouldAutoHideChrome => _mirroring;

    private void RefreshChromeVisibility() {
        _chromeTimer.Stop();
        ShowChrome();
        if (ShouldAutoHideChrome) _chromeTimer.Start();
    }

    // 进入全屏前的窗口位置尺寸,用于退出全屏时恢复(Avalonia 恢复的尺寸会少一截标题栏高度)
    private (Size size, PixelPoint pos)? _preFullscreenBounds;

    protected override void OnPropertyChanged(AvaloniaPropertyChangedEventArgs change) {
        base.OnPropertyChanged(change);
        if (change.Property != WindowStateProperty) return;
        var oldState = change.GetOldValue<WindowState>();
        var newState = change.GetNewValue<WindowState>();

        if (_isMacOS && newState == WindowState.FullScreen && oldState != WindowState.FullScreen)
            _preFullscreenBounds = (new Size(Width, Height), Position);

        // 退出全屏后 macOS 会把系统标题栏还给窗口;重新应用扩展标题栏设置,
        // 恢复窗口尺寸,并重置窗口为不透明 + 隐藏标题栏材质(见 airplay_window_chrome_fixup)
        if (_isMacOS && oldState == WindowState.FullScreen && newState != WindowState.FullScreen) {
            ExtendClientAreaToDecorationsHint = false;
            Dispatcher.UIThread.Post(() => {
                ExtendClientAreaToDecorationsHint = true;
                ExtendClientAreaTitleBarHeightHint = 28;
                if (_preFullscreenBounds is { } bounds) {
                    _preFullscreenBounds = null;
                    Position = bounds.pos;
                    Width = bounds.size.Width;
                    Height = bounds.size.Height;
                }
                if (_windowHandle != IntPtr.Zero)
                    _service.FixupWindowChrome(_windowHandle);
            }, DispatcherPriority.Loaded);
        }

        RefreshChromeVisibility();
    }

    protected override void OnPointerMoved(PointerEventArgs e) {
        base.OnPointerMoved(e);
        _pointerInside = true;
        if (!_mirroring) return;
        ShowChrome();
        _chromeTimer.Stop();
        if (ShouldAutoHideChrome) _chromeTimer.Start();
    }

    protected override void OnPointerEntered(PointerEventArgs e) {
        base.OnPointerEntered(e);
        _pointerInside = true;
    }

    protected override void OnPointerExited(PointerEventArgs e) {
        base.OnPointerExited(e);
        _pointerInside = false;
    }

    // ---------- iPhone 投屏 ----------

    // 顶部状态文字的组成部分
    private string _statusText = "AirMirror";
    private string _resolutionText = "";
    private string _statsText = "";
    private string? _connectedDevice;   // 当前连接的设备名,用于断开通知

    // 实时统计(原生累计计数器的差分)
    private readonly DispatcherTimer _statsTimer;
    private ulong _lastBytes;
    private ulong _lastRenderedFrames;

    private void UpdateStats() {
        var (_, bytes, _, renderedFrames) = _service.GetStats();
        ulong renderedFps = renderedFrames - _lastRenderedFrames;
        ulong bps = (bytes - _lastBytes) * 8;
        _lastBytes = bytes;
        _lastRenderedFrames = renderedFrames;
        _statsText = $"{renderedFps} fps · {bps / 1_000_000.0:F1} Mbps";
        RefreshStatus();
    }

    private void ResetStats() {
        _statsTimer.Stop();
        _statsText = "";
        _lastBytes = 0;
        _lastRenderedFrames = 0;
    }

    private void OnGainChanged(object? sender, RangeBaseValueChangedEventArgs e) {
        double v = e.NewValue;
        // 吸附:拖进 100% 附近时归位,否则滑杆上很难精确选中 100%
        if (Math.Abs(v - 1.0) < 0.05) {
            if (Math.Abs(GainSlider.Value - 1.0) > 0.0001) {
                GainSlider.Value = 1.0; // 再次触发本事件,走 v == 1.0 分支
                return;
            }
            v = 1.0;
        }
        GainText.Text = $"{(int)Math.Round(v * 100)}%";
        _service.SetGain(v);
        if (Math.Abs(_settings.Gain - v) > 0.001) {
            _settings.Gain = v;
            _settings.Save();
        }
    }

    private void OnMirrorToggleClicked(object? sender, RoutedEventArgs e) {
        var service = _service;
        if (service.IsRunning) {
            service.Stop();
            return;
        }
        try {
            service.Start(_settings.DeviceName);
            service.SetPassword(_settings.Password);   // 对新连接生效,无需重启
        } catch (Exception ex) {
            SetStatus($"启动失败:{ex.Message}");
        }
    }

    /// <summary>从 macOS 应用菜单打开现有设置面板。</summary>
    internal void OpenSettings() => SettingsButton.Flyout?.ShowAt(SettingsButton);

    private void OnApplySettings(object? sender, RoutedEventArgs e) {
        var name = DeviceNameBox.Text?.Trim();

        // 外观
        _settings.Theme = ThemeCombo.SelectedIndex switch { 1 => "Light", 2 => "Dark", _ => null };
        ApplySavedTheme();

        // 连接密码与通知:对新连接生效,接收中修改无需重启
        _settings.Password = PasswordBox.Text?.Trim() ?? "";
        if (_service.IsRunning) _service.SetPassword(_settings.Password);
        _settings.NotifyOnConnection = NotifySwitch.IsChecked ?? true;

        // 设备名称
        if (!string.IsNullOrEmpty(name) && name != _settings.DeviceName) {
            _settings.DeviceName = name;
            GuideDeviceNameText.Text = $"3. 选择「{name}」";

            // 接收中改名:重启接收使新名字生效
            var service = _service;
            if (service.IsRunning) {
                service.Stop();
                try {
                    service.Start(name);
                    service.SetPassword(_settings.Password);
                } catch (Exception ex) {
                    SetStatus($"启动失败:{ex.Message}");
                }
            }
        }

        _settings.Save();
        SettingsButton.Flyout?.Hide();
    }

    private void SetStatus(string text) => StatusText.Text = _statusText = text;

    private void RefreshStatus() {
        var text = _statusText;
        if (!string.IsNullOrEmpty(_resolutionText)) text += $" · {_resolutionText}";
        if (!string.IsNullOrEmpty(_statsText)) text += $" · {_statsText}";
        StatusText.Text = text;
    }

    private void OnAirPlayEvent(object? sender, AirPlayService.EventArgs e) {
        // 原生回调可能来自任意线程;先落盘诊断日志,再回 UI 线程
        LogAirPlayEvent(e);
        Dispatcher.UIThread.Post(() => ApplyAirPlayEvent(e));
    }

    private static readonly string AirPlayLogPath =
        System.IO.Path.Combine(System.IO.Path.GetTempPath(), "airmirror_airplay.log");
    private const int MaxAirPlayLogBytes = 2 * 1024 * 1024;
    private static readonly BlockingCollection<string> AirPlayLogQueue = new(2000);
    private static readonly object AirPlayThrottleLock = new();
    private static string? _lastRepeatedLog;
    private static long _lastRepeatedLogAt;
    private static int _repeatedLogCount;
    private static int _droppedLogLines;

    static MainWindow() {
        // The writer lives for the process lifetime. Producers only format and
        // enqueue, so native RTP/GLib threads never wait for filesystem I/O.
        Task.Run(WriteAirPlayLogs);
    }

    private static void EnqueueAirPlayLog(string line) {
        if (!AirPlayLogQueue.TryAdd(line)) {
            Interlocked.Increment(ref _droppedLogLines);
        }
    }

    private static void LogAirPlayEvent(AirPlayService.EventArgs e) {
        var now = Environment.TickCount64;
        if (e.Type == AirPlayService.EventType.Log) {
            lock (AirPlayThrottleLock) {
                // Collapse identical high-frequency native errors to one line
                // per second, then report how many duplicates were suppressed.
                if (e.Info == _lastRepeatedLog && now - _lastRepeatedLogAt < 1000) {
                    _repeatedLogCount++;
                    return;
                }
                if (_repeatedLogCount > 0) {
                    EnqueueAirPlayLog($"{DateTime.Now:HH:mm:ss.fff} [Log] previous message repeated {_repeatedLogCount} times\n");
                    _repeatedLogCount = 0;
                }
                _lastRepeatedLog = e.Info;
                _lastRepeatedLogAt = now;
            }
        }
        EnqueueAirPlayLog(
            $"{DateTime.Now:HH:mm:ss.fff} [{e.Type}] {e.Info ?? ""} {e.Width}x{e.Height}\n");
    }

    private static void WriteAirPlayLogs() {
        foreach (var first in AirPlayLogQueue.GetConsumingEnumerable()) {
            var batch = new List<string>(256) { first };
            while (batch.Count < 256 && AirPlayLogQueue.TryTake(out var line)) batch.Add(line);
            int dropped = Interlocked.Exchange(ref _droppedLogLines, 0);
            if (dropped > 0) {
                batch.Add($"{DateTime.Now:HH:mm:ss.fff} [Log] dropped {dropped} diagnostic lines because the log queue was full\n");
            }
            try {
                if (System.IO.File.Exists(AirPlayLogPath)
                    && new System.IO.FileInfo(AirPlayLogPath).Length >= MaxAirPlayLogBytes) {
                    System.IO.File.Copy(AirPlayLogPath, AirPlayLogPath + ".1", true);
                    System.IO.File.Delete(AirPlayLogPath);
                }
                System.IO.File.AppendAllText(AirPlayLogPath, string.Concat(batch));
            } catch { /* 日志失败不影响功能 */ }
        }
    }

    /// <summary>空态引导页:未连接时显示,已连接时隐藏。</summary>
    private void UpdateEmptyState(bool visible, string title) {
        EmptyState.IsVisible = visible;
        EmptyStateTitle.Text = title;
    }

    private void ApplyAirPlayEvent(AirPlayService.EventArgs e) {
        switch (e.Type) {
            case AirPlayService.EventType.Waiting:
                SetStatus("等待 iPhone 连接…");
                MirrorToggleButton.Content = "停止接收";
                _resolutionText = "";
                RefreshStatus();
                UpdateEmptyState(true, "正在等待 iPhone 连接…");
                break;
            case AirPlayService.EventType.Connected:
                _mirroring = true;
                _connectedDevice = e.Info;
                SetStatus($"已连接:{e.Info}");
                UpdateEmptyState(false, "");
                RefreshChromeVisibility();
                _lastBytes = 0;
                _lastRenderedFrames = 0;
                _statsTimer.Start();
                if (_settings.NotifyOnConnection)
                    _service.ShowNotification("设备已连接", $"{e.Info} 开始镜像");
                break;
            case AirPlayService.EventType.Disconnected:
                _mirroring = false;
                _chromeTimer.Stop();
                ShowChrome();
                SetStatus("等待 iPhone 连接…");
                _resolutionText = "";
                ResetStats();
                RefreshStatus();
                UpdateEmptyState(true, "正在等待 iPhone 连接…");
                if (_settings.NotifyOnConnection)
                    _service.ShowNotification("设备已断开", $"{_connectedDevice ?? "设备"} 结束镜像");
                _connectedDevice = null;
                break;
            case AirPlayService.EventType.VideoSize:
                _resolutionText = $"{e.Width} × {e.Height}";
                RefreshStatus();
                break;
            case AirPlayService.EventType.Error:
                SetStatus($"错误:{e.Info}");
                break;
            case AirPlayService.EventType.Stopped:
                _mirroring = false;
                _chromeTimer.Stop();
                ShowChrome();
                SetStatus("AirMirror");
                MirrorToggleButton.Content = "开始接收";
                _resolutionText = "";
                ResetStats();
                UpdateEmptyState(true, "尚未开始接收");
                break;
        }
    }

    // ---------- 窗口模式:置顶 / 全屏 / 无边框 ----------

    private bool _borderless;

    private void OnToggleTopmost(object? sender, RoutedEventArgs e) {
        Topmost = !Topmost;
        _settings.Topmost = Topmost;
        _settings.Save();
        UpdatePinButton();
    }

    private void UpdatePinButton() => PinButton.Opacity = Topmost ? 1.0 : 0.45;

    private void OnToggleFullscreen(object? sender, RoutedEventArgs e) {
        WindowState = WindowState == WindowState.FullScreen
            ? WindowState.Normal
            : WindowState.FullScreen;
    }

    private void OnBackgroundPointerPressed(object? sender, PointerPressedEventArgs e) {
        // 视频渲染在 Avalonia 之下的原生视图里,双击窗口任意位置都会到达这里
        if (e.ClickCount == 2) OnToggleFullscreen(sender, e);
    }

    private void OnEnterBorderless(object? sender, RoutedEventArgs e) => SetBorderless(true);

    /// <summary>无边框展示模式:隐藏顶部栏(悬浮工具栏仍随鼠标静止自动隐藏)。</summary>
    private void SetBorderless(bool on) {
        _borderless = on;
        TopBar.IsVisible = !on;
        if (!on) ShowChrome();
    }

    protected override void OnKeyDown(KeyEventArgs e) {
        base.OnKeyDown(e);
        if (e.Key != Key.Escape) return;
        // ESC 逐层退出:先退出全屏,再退出无边框
        if (WindowState == WindowState.FullScreen) {
            WindowState = WindowState.Normal;
            e.Handled = true;
        } else if (_borderless) {
            SetBorderless(false);
            e.Handled = true;
        }
    }

    // ---------- 主题 ----------

    private void ApplySavedTheme() {
        var app = Application.Current!;
        app.RequestedThemeVariant = _settings.Theme switch {
            "Dark" => ThemeVariant.Dark,
            "Light" => ThemeVariant.Light,
            _ => ThemeVariant.Default,
        };
    }

    private void OnTitleBarPointerPressed(object? sender, PointerPressedEventArgs e) {
        // 双击最大化/还原
        if (e.ClickCount == 2) {
            WindowState = WindowState == WindowState.Maximized
                ? WindowState.Normal
                : WindowState.Maximized;
            return;
        }

        // 拖拽移动窗口
        if (e.GetCurrentPoint(this).Properties.IsLeftButtonPressed) {
            BeginMoveDrag(e);
        }
    }

    // ---------- 本地网络权限 ----------

    private void OnOpenLocalNetworkSettings(object? sender, RoutedEventArgs e) {
        // 直接跳到 系统设置 → 隐私与安全性 → 本地网络 的授权列表
        try {
            Process.Start(new ProcessStartInfo {
                FileName = "open",
                Arguments = "x-apple.systempreferences:com.apple.preference.security?Privacy_LocalNetwork",
                UseShellExecute = false,
            });
        } catch { /* 打开失败时引导文案仍在 */ }
    }
}
