using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;

namespace YdkLauncher;

/* ディストリの追加と、「その他」のメニュー (ログ、イメージの場所、オーバーレイ、登録の解除) */
public partial class MainWindow
{
    void OpenAdd(string mode)
    {
        if (exe == null || !ConfirmLeaveSettings())
            return;
        var w = new AddWindow(exe, Selected?.Name) { Owner = this };
        w.SelectMode(mode);
        w.ShowDialog();
        RefreshList();
        if (w.CreatedName is { } n && distros.FirstOrDefault(d => d.Name.Equals(n, StringComparison.OrdinalIgnoreCase)) is { } created)
        {
            DistroList.SelectedItem = created;
            Info(false, $"{n} を追加しました。「起動」かターミナルで使えます。");
        }
        else
        {
            BuildSettings(); /* 追加ディスクを足したとき */
        }
    }

    void OnAdd(object sender, RoutedEventArgs e) => OpenAdd("install");

    void OnMore(object sender, RoutedEventArgs e)
    {
        var d = Selected;
        if (d == null)
            return;
        var menu = new ContextMenu { PlacementTarget = MoreButton, Placement = System.Windows.Controls.Primitives.PlacementMode.Bottom };
        MenuItem item(string text, string glyph, bool enabled, Action act)
        {
            var mi = new MenuItem
            {
                Header = text, IsEnabled = enabled,
                Icon = new TextBlock { Text = glyph, FontFamily = (System.Windows.Media.FontFamily)FindResource("IconFont"), FontSize = 14 }
            };
            mi.Click += (_, _) => act();
            menu.Items.Add(mi);
            return mi;
        }
        string? log = Ydk.LogPath(d.Info);
        item("ログを開く", "", log != null && File.Exists(log), () =>
            Try(() => Process.Start(new ProcessStartInfo("notepad.exe", log!) { UseShellExecute = false })?.Dispose()));
        item("イメージの場所を開く", "", d.Info.Image != null && (File.Exists(d.Info.Image) || Directory.Exists(d.Info.Image)), () =>
            Try(() => Process.Start(new ProcessStartInfo("explorer.exe", $"/select,\"{d.Info.Image}\"") { UseShellExecute = false })?.Dispose()));
        item("空のディスクを作って追加…", "", d.Info.InConf && exe != null, () => OpenAdd("disk"));
        menu.Items.Add(new Separator());
        bool upper = d.Info.Keys.TryGetValue("upper", out var up) && up.Length > 0;
        item("オーバーレイをリセット…", "", upper && !d.Running && exe != null, () => UpperOp(d.Name, false));
        item("オーバーレイの変更をイメージに書き込む…", "", upper && !d.Running && exe != null, () => UpperOp(d.Name, true));
        menu.Items.Add(new Separator());
        item("登録を解除…", "", d.Info.InConf && exe != null, () => Unregister(d));
        menu.IsOpen = true;
    }

    /* オーバーレイ (upper) を空にするか、中身をイメージに書き込む (ydk --reset-upper / --commit-upper。止まっているときだけ) */
    async void UpperOp(string name, bool commit)
    {
        string q = commit
            ? $"{name} のオーバーレイの変更を、元のイメージに書き込んでから空にします。元には戻せません。よろしいですか?"
            : $"{name} のオーバーレイの中身を消して、元のイメージの状態に戻します。オーバーレイに入れたもの (パッケージ、ホームのファイルなど) は消えます。元には戻せません。よろしいですか?";
        if (MessageBox.Show(this, q, "yadokari", MessageBoxButton.OKCancel, MessageBoxImage.Warning, MessageBoxResult.Cancel) != MessageBoxResult.OK)
            return;
        await RunBusy(async () =>
        {
            var r = await Ydk.RunAsync(exe!, new[] { "-n", name, commit ? "--commit-upper" : "--reset-upper", "--yes" }, TimeSpan.FromMinutes(30));
            if (r.ExitCode == 0)
                Info(false, commit ? $"{name} のオーバーレイの変更をイメージに書き込みました。" : $"{name} のオーバーレイを空にしました。");
            else
                Info(true, $"できませんでした (終了コード {r.ExitCode})。" + Tail(r.Stderr + r.Stdout));
        });
    }

    /* 登録の解除 (ydk --unregister --yes)。イメージのファイルも消える (フォルダの rootfs は消さない) */
    async void Unregister(DistroVm d)
    {
        string name = d.Name;
        bool file = d.Info.Image != null && File.Exists(d.Info.Image);
        string q = file
            ? $"{name} を止めて登録を解除し、イメージのファイルも削除します。\n\n{d.Info.Image}\n\n中のファイルはすべて消え、元には戻せません。よろしいですか?"
            : $"{name} を止めて、ydk.conf から登録を解除します。{(d.Info.Image != null && Directory.Exists(d.Info.Image) ? "フォルダの rootfs は削除しません。" : "")}よろしいですか?";
        if (MessageBox.Show(this, q, "yadokari", MessageBoxButton.OKCancel, MessageBoxImage.Warning, MessageBoxResult.Cancel) != MessageBoxResult.OK)
            return;
        await RunBusy(async () =>
        {
            var r = await Ydk.RunAsync(exe!, new[] { "--unregister", name, "--yes" }, TimeSpan.FromSeconds(60));
            appCache.Remove(name);
            if (r.ExitCode == 0)
                Info(false, $"{name} の登録を解除しました。");
            else
                Info(true, $"登録を解除できませんでした (終了コード {r.ExitCode})。" + Tail(r.Stderr + r.Stdout));
        });
    }
}
