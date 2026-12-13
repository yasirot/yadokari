using System.Collections.ObjectModel;
using System.ComponentModel;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace YdkLauncher;

public sealed class DistroVm : INotifyPropertyChanged
{
    public DistroInfo Info { get; private set; }
    public DistroVm(DistroInfo info) => Info = info;
    public string Name => Info.Name;
    public bool Running => Info.Running;
    /* 状態は色だけでなく、形 (アイコン) と文字でも見せる */
    public string StateGlyph => Running ? "" : ""; /* 再生 / 停止 */
    public string StateText => Running ? "動いています" : "止まっています";
    public Brush StateBrush => (Brush)(Application.Current.TryFindResource(
        Running ? "SystemFillColorSuccessBrush" : "TextFillColorSecondaryBrush") ?? SystemColors.ControlTextBrush);
    public Visibility DefaultVisibility => Info.IsDefault ? Visibility.Visible : Visibility.Collapsed;
    public string AccessibleName => $"{Name}、{StateText}{(Info.IsDefault ? "、既定" : "")}";

    public void Update(DistroInfo info)
    {
        Info = info;
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(null));
    }

    public event PropertyChangedEventHandler? PropertyChanged;
}

public sealed class AppVm
{
    public AppInfo Info { get; }
    public AppVm(AppInfo info) => Info = info;
    public string Name => Info.Name;
    public string Initial => Name.Length > 0 ? char.ToUpperInvariant(Name[0]).ToString() : "?";
    public string Kind => Info.Terminal ? "ターミナルで開きます" : FirstCategory(Info.Categories);
    public string Tooltip => $"{Name}\n{Info.Path}";
    public string AccessibleName => $"{Name} を起動";

    static string FirstCategory(string cats)
    {
        foreach (string c in cats.Split(';', StringSplitOptions.RemoveEmptyEntries))
            if (c is not ("GTK" or "Qt" or "KDE" or "GNOME" or "X-XFCE" or "XFCE"))
                return c;
        return "アプリ";
    }
}

public partial class MainWindow : Window
{
    readonly ObservableCollection<DistroVm> distros = new();
    readonly ObservableCollection<AppVm> apps = new();
    readonly ObservableCollection<string> chips = new();
    readonly Dictionary<string, List<AppInfo>> appCache = new(StringComparer.OrdinalIgnoreCase);
    readonly DispatcherTimer timer = new() { Interval = TimeSpan.FromSeconds(3) };
    readonly string? exe = Ydk.FindExe();
    bool busy;

    public MainWindow()
    {
        InitializeComponent();
        DistroList.ItemsSource = distros;
        AppList.ItemsSource = apps;
        ChipList.ItemsSource = chips;
        timer.Tick += (_, _) => RefreshList();
        Loaded += OnLoaded;
    }

    DistroVm? Selected => DistroList.SelectedItem as DistroVm;

    async void OnLoaded(object sender, RoutedEventArgs e)
    {
        RefreshList();
        if (App.SelectName is { } want && distros.FirstOrDefault(d => d.Name.Equals(want, StringComparison.OrdinalIgnoreCase)) is { } w)
            DistroList.SelectedItem = w;
        else if ((distros.FirstOrDefault(d => d.Info.IsDefault) ?? distros.FirstOrDefault()) is { } first)
            DistroList.SelectedItem = first;
        timer.Start();
        if (App.ScreenshotPath != null)
            await Screenshot(App.ScreenshotPath);
    }

    /* 一覧を読み直す (選んでいるものは残す) */
    void RefreshList()
    {
        var list = Ydk.List();
        ConfText.Text = $"設定: {Ydk.ConfPath}" + (exe == null ? "\nydk.exe が見つかりません (ランチャーと同じフォルダに置くか、PATH に入れてください)" : "");
        for (int i = distros.Count - 1; i >= 0; i--)
            if (!list.Any(d => d.Name.Equals(distros[i].Name, StringComparison.OrdinalIgnoreCase)))
                distros.RemoveAt(i);
        for (int i = 0; i < list.Count; i++)
        {
            var cur = distros.FirstOrDefault(d => d.Name.Equals(list[i].Name, StringComparison.OrdinalIgnoreCase));
            if (cur == null)
                distros.Insert(Math.Min(i, distros.Count), new DistroVm(list[i]));
            else if (cur.Info != list[i])
                cur.Update(list[i]);
        }
        if (distros.Count == 0)
        {
            EmptyPanel.Visibility = Visibility.Visible;
            DetailPanel.Visibility = Visibility.Collapsed;
            EmptyText.Text = File.Exists(Ydk.ConfPath)
                ? $"{Ydk.ConfPath} にディストリの節がありません。ydk --install か ydk --import でディストリを作ると、ここに出ます。"
                : $"{Ydk.ConfPath} がありません。ydk --install か ydk --import でディストリを作ると、ここに出ます。";
        }
        else
        {
            EmptyPanel.Visibility = Visibility.Collapsed;
            DetailPanel.Visibility = Visibility.Visible;
        }
        ShowDetail();
    }

    void OnRefresh(object sender, RoutedEventArgs e) => RefreshList();

    void OnDistroSelected(object sender, SelectionChangedEventArgs e)
    {
        ConfirmLeaveSettings(); /* 前のディストリの直しかけ */
        CloseInfo();
        SearchBox.Text = "";
        SaveStatus.Text = "";
        ShowDetail();
        ShowApps();
        BuildSettings();
    }

    protected override void OnClosing(CancelEventArgs e)
    {
        if (SettingsDirty)
        {
            var r = MessageBox.Show(this, $"{settingsFor} の設定の変更を保存しますか?", "yadokari",
                                    MessageBoxButton.YesNoCancel, MessageBoxImage.Question, MessageBoxResult.Yes);
            if (r == MessageBoxResult.Cancel || (r == MessageBoxResult.Yes && !SaveSettings()))
                e.Cancel = true;
        }
        base.OnClosing(e);
    }

    void ShowDetail()
    {
        var d = Selected;
        if (d == null)
            return;
        NameText.Text = d.Name;
        StateIcon.Text = d.StateGlyph;
        StateIcon.Foreground = d.StateBrush;
        StateText.Text = d.StateText;
        ImageText.Text = d.Info.Image ?? (d.Info.InConf ? "イメージ: ydk.conf に書いていません" : "ydk.conf に無い名前で動いています (ydkd serve)");
        var want = new List<string>();
        if (d.Info.IsDefault)
            want.Add("既定");
        foreach (string k in new[] { "gui", "desktop", "user" })
            if (d.Info.Keys.TryGetValue(k, out var v) && v.Length > 0)
                want.Add($"{k}: {v}");
        foreach (string k in new[] { "net", "kvm", "native_gpu", "gpu", "systemd" })
            if (d.Info.Keys.TryGetValue(k, out var v) && v.Equals("true", StringComparison.OrdinalIgnoreCase))
                want.Add(k);
        if (d.Info.Keys.TryGetValue("memory-max", out var mm))
            want.Add($"メモリ 〜{mm}");
        if (!chips.SequenceEqual(want))
        {
            chips.Clear();
            foreach (string c in want)
                chips.Add(c);
        }
        StartStopGlyph.Text = d.Running ? "" : "";
        StartStopText.Text = d.Running ? "止める" : "起動";
        AutomationPropertiesHelper.SetName(StartStopButton, d.Running ? $"{d.Name} を止める" : $"{d.Name} を起動");
        bool can = exe != null && !busy;
        StartStopButton.IsEnabled = can && (d.Info.InConf || d.Running);
        RestartButton.Visibility = d.Running && d.Info.InConf ? Visibility.Visible : Visibility.Collapsed;
        RestartButton.IsEnabled = can;
        UpdateSaveState();
        TerminalButton.IsEnabled = can;
        DesktopButton.IsEnabled = can;
        LoadAppsButton.IsEnabled = can && d.Running;
        Busy.Visibility = busy ? Visibility.Visible : Visibility.Collapsed;
        ShowAppsHint();
    }

    bool HasGui(DistroVm d) => d.Info.Keys.TryGetValue("gui", out var g) && g.Length > 0 && !g.Equals("false", StringComparison.OrdinalIgnoreCase);

    void ShowAppsHint()
    {
        var d = Selected;
        if (d == null)
            return;
        string hint = "";
        if (!d.Running)
            hint = "ディストリを起動すると、Linux のアプリの一覧を読めます。";
        else if (!appCache.ContainsKey(d.Name))
            hint = "「一覧を読む」で、ディストリの中のアプリ (.desktop) を並べます。";
        else if (apps.Count == 0)
            hint = SearchBox.Text.Length > 0 ? "合うアプリがありません。" : "アプリ (.desktop) が見つかりませんでした。";
        if (d.Running && !HasGui(d))
            hint += (hint.Length > 0 ? "\n" : "") +
                    $"ydk.conf の [{d.Name}] で GUI モード (gui) を設定していないので、GUI アプリのウィンドウは出ません。「設定」の GUI モードで win32-rail などを選んでください。ターミナルのアプリは使えます。";
        AppsHint.Text = hint;
        AppsHint.Visibility = hint.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    void ShowApps()
    {
        apps.Clear();
        var d = Selected;
        if (d != null && appCache.TryGetValue(d.Name, out var list))
        {
            string q = SearchBox.Text.Trim();
            foreach (var a in list)
                if (q.Length == 0 || a.Name.Contains(q, StringComparison.CurrentCultureIgnoreCase))
                    apps.Add(new AppVm(a));
        }
        ShowAppsHint();
    }

    void OnSearch(object sender, TextChangedEventArgs e) => ShowApps();

    async Task RunBusy(Func<Task> work)
    {
        busy = true;
        ShowDetail();
        try { await work(); }
        finally
        {
            busy = false;
            RefreshList();
        }
    }

    bool ConfirmStop(string name, bool restart) =>
        MessageBox.Show(this,
            $"{name} を{(restart ? "止めてから起動し直します" : "止めます")}。中で動いているプログラムには SIGTERM を送り、5 秒たっても残っていれば SIGKILL で終わらせます。よろしいですか?",
            "yadokari", MessageBoxButton.OKCancel, MessageBoxImage.Question, MessageBoxResult.Cancel) == MessageBoxResult.OK;

    /* 止める。止まったら true */
    async Task<bool> StopAsync(string name)
    {
        var r = await Ydk.RunAsync(exe!, new[] { "-n", name, "--shutdown" }, TimeSpan.FromSeconds(30));
        for (int i = 0; i < 30 && Ydk.IsRunning(name); i++)
            await Task.Delay(500);
        appCache.Remove(name);
        if (!Ydk.IsRunning(name))
            return true;
        Info(true, $"{name} がまだ止まっていません。Waydroid のように中で動き続けるものがあると、--shutdown では止まらないことがあります。先にそれを止めてください。" +
                   Tail(r.Stderr));
        return false;
    }

    /* 起動する。ydk は ydkd が動いていなければ ydk.conf の設定で起動する。コマンドは何もしないもの */
    async Task<bool> StartAsync(string name)
    {
        var r = await Ydk.RunAsync(exe!, new[] { "-n", name, "--no-tty", "true" }, TimeSpan.FromSeconds(180));
        if (r.TimedOut)
            Info(true, $"{name} の起動が 3 分で終わりませんでした。ydkd のログを見てください。");
        else if (r.ExitCode != 0)
            Info(true, $"{name} を起動できませんでした (終了コード {r.ExitCode})。" + Tail(r.Stderr));
        return !r.TimedOut && r.ExitCode == 0;
    }

    async void OnStartStop(object sender, RoutedEventArgs e)
    {
        var d = Selected;
        if (d == null || exe == null || !ConfirmLeaveSettings())
            return;
        string name = d.Name;
        if (d.Running)
        {
            if (!ConfirmStop(name, false))
                return;
            await RunBusy(async () =>
            {
                if (await StopAsync(name))
                    Info(false, $"{name} を止めました。");
            });
        }
        else
        {
            await RunBusy(async () =>
            {
                if (await StartAsync(name))
                    Info(false, $"{name} を起動しました。");
            });
        }
    }

    async void OnRestart(object sender, RoutedEventArgs e)
    {
        var d = Selected;
        if (d == null || exe == null || !d.Running || !ConfirmLeaveSettings() || !ConfirmStop(d.Name, true))
            return;
        string name = d.Name;
        await RunBusy(async () =>
        {
            if (await StopAsync(name) && await StartAsync(name))
                Info(false, $"{name} を起動し直しました。");
        });
    }

    void OnTerminal(object sender, RoutedEventArgs e)
    {
        if (Selected is { } d && exe != null)
            Try(() => Ydk.OpenTerminal(exe, d.Name));
    }

    void OnDesktop(object sender, RoutedEventArgs e)
    {
        if (Selected is { } d && exe != null)
            Try(() => Ydk.Launch(exe, new[] { "-n", d.Name, "--desktop" }, false));
    }

    async void OnLoadApps(object sender, RoutedEventArgs e)
    {
        var d = Selected;
        if (d == null || exe == null || !d.Running)
            return;
        string name = d.Name;
        await RunBusy(async () =>
        {
            var (list, err) = await Ydk.ListAppsAsync(exe, name);
            if (err != null)
            {
                Info(true, err);
                return;
            }
            appCache[name] = list;
        });
        ShowApps();
    }

    async void OnAppClick(object sender, RoutedEventArgs e)
    {
        if ((sender as FrameworkElement)?.DataContext is not AppVm a || Selected is not { } d || exe == null)
            return;
        string name = d.Name;
        if (a.Info.Terminal)
        {
            Try(() => Ydk.OpenTerminal(exe, name, a.Info.Path));
            return;
        }
        await RunBusy(async () =>
        {
            var r = await Ydk.LaunchAppAsync(exe, name, a.Info);
            if (r.TimedOut)
                Info(true, $"{a.Name} の起動が返りませんでした。");
            else if (r.ExitCode != 0)
                Info(true, $"{a.Name} がすぐに終わりました (終了コード {r.ExitCode})。" + Tail(r.Stderr));
            else
                Info(false, $"{a.Name} を起動しました。ウィンドウが出るまで少しかかることがあります。");
        });
    }

    static string Tail(string s)
    {
        s = s.Trim();
        if (s.Length == 0)
            return "";
        var lines = s.Split('\n');
        return "\n" + string.Join("\n", lines.Skip(Math.Max(0, lines.Length - 12)));
    }

    void Try(Action a)
    {
        try { a(); }
        catch (Exception ex) when (ex is System.ComponentModel.Win32Exception or InvalidOperationException)
        {
            Info(true, $"起動できませんでした: {ex.Message}");
        }
    }

    void Info(bool error, string text)
    {
        InfoBar.Visibility = Visibility.Visible;
        InfoIcon.Text = error ? "" : ""; /* エラー / 情報 */
        InfoIcon.Foreground = Res(error ? "SystemFillColorCriticalBrush" : "AccentTextFillColorPrimaryBrush");
        InfoBar.Background = Res(error ? "SystemFillColorCriticalBackgroundBrush" : "SystemFillColorAttentionBackgroundBrush");
        InfoBar.BorderBrush = Res("CardStrokeColorDefaultBrush");
        InfoText.Text = text;
    }

    Brush? Res(string key) => TryFindResource(key) as Brush;

    void CloseInfo() => InfoBar.Visibility = Visibility.Collapsed;

    void OnCloseInfo(object sender, RoutedEventArgs e) => CloseInfo();

    /* 試すとき用: 窓を描いて PNG にして終わる (--screenshot) */
    async Task Screenshot(string path)
    {
        await Task.Delay(800);
        await Dispatcher.InvokeAsync(() => { }, DispatcherPriority.ApplicationIdle);
        var bg = Res("SolidBackgroundFillColorBaseBrush") ?? Brushes.White;
        var root = (FrameworkElement)Content;
        var size = new Size(root.ActualWidth, root.ActualHeight);
        var dpi = VisualTreeHelper.GetDpi(this);
        var rtb = new RenderTargetBitmap((int)(size.Width * dpi.DpiScaleX), (int)(size.Height * dpi.DpiScaleY),
                                         dpi.PixelsPerInchX, dpi.PixelsPerInchY, PixelFormats.Pbgra32);
        var dv = new DrawingVisual();
        using (var dc = dv.RenderOpen())
            dc.DrawRectangle(bg, null, new Rect(size));
        rtb.Render(dv);  /* 背景 (Mica の窓は透けるので、テーマの地の色) */
        rtb.Render(root); /* その上に中身 */
        var enc = new PngBitmapEncoder();
        enc.Frames.Add(BitmapFrame.Create(rtb));
        using (var f = File.Create(path))
            enc.Save(f);
        Application.Current.Shutdown();
    }
}

static class AutomationPropertiesHelper
{
    public static void SetName(DependencyObject o, string name) =>
        System.Windows.Automation.AutomationProperties.SetName(o, name);
}
