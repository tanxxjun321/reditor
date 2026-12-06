using System;
using System.Runtime.InteropServices;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.ApplicationLifetimes;
using Avalonia.Markup.Xaml;

namespace AirMirror;

public partial class App : Application {
    public override void Initialize() {
        AvaloniaXamlLoader.Load(this);
    }

    public override void OnFrameworkInitializationCompleted() {
        if (ApplicationLifetime is IClassicDesktopStyleApplicationLifetime desktop) {
            desktop.MainWindow = new MainWindow();
        }

        base.OnFrameworkInitializationCompleted();
    }

    private void OnAboutClicked(object? sender, EventArgs e) => MacApplication.ShowAbout();

    private void OnSettingsClicked(object? sender, EventArgs e) {
        if (ApplicationLifetime is IClassicDesktopStyleApplicationLifetime { MainWindow: MainWindow window }) {
            if (window.WindowState == WindowState.Minimized)
                window.WindowState = WindowState.Normal;
            window.Activate();
            window.OpenSettings();
        }
    }

    private void OnHideClicked(object? sender, EventArgs e) => MacApplication.Hide();
    private void OnHideOthersClicked(object? sender, EventArgs e) => MacApplication.HideOthers();
    private void OnShowAllClicked(object? sender, EventArgs e) => MacApplication.ShowAll();

    private void OnQuitClicked(object? sender, EventArgs e) {
        if (ApplicationLifetime is IClassicDesktopStyleApplicationLifetime desktop)
            desktop.TryShutdown();
    }

    /// <summary>调用 NSApplication 的标准行为,避免依赖 Avalonia 内部的菜单命令接口。</summary>
    private static class MacApplication {
        private static IntPtr SharedApplication =>
            Send(GetClass("NSApplication"), GetSelector("sharedApplication"));

        internal static void ShowAbout() => airplay_show_about();

        internal static void Hide() =>
            Send(SharedApplication, GetSelector("hide:"));

        internal static void HideOthers() =>
            Send(SharedApplication, GetSelector("hideOtherApplications:"));

        internal static void ShowAll() =>
            Send(SharedApplication, GetSelector("unhideAllApplications:"));

        private static IntPtr GetClass(string name) => objc_getClass(name);
        private static IntPtr GetSelector(string name) => sel_registerName(name);

        [DllImport("/usr/lib/libobjc.A.dylib")]
        private static extern IntPtr objc_getClass(string name);

        [DllImport("/usr/lib/libobjc.A.dylib")]
        private static extern IntPtr sel_registerName(string name);

        [DllImport("/usr/lib/libobjc.A.dylib", EntryPoint = "objc_msgSend")]
        private static extern IntPtr Send(IntPtr receiver, IntPtr selector);

        [DllImport("airplaybridge", CallingConvention = CallingConvention.Cdecl)]
        private static extern void airplay_show_about();
    }
}