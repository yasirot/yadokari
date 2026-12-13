using System.IO;
using System.Windows;
using System.Windows.Controls;

namespace YdkLauncher;

/*
 * ディストリの追加: インストール (ydk --install)、インポート (ydk --import)、既存のイメージの登録 (ydk.conf に [名前] と
 * image を書く)、空のディスクの作成 (ydk --new-disk。ディストリの disk に足すこともできる)。イメージの保存先は .img か
 * .vhdx のファイル名で渡す (ydk が拡張子で形を決める)。時間のかかるものは ydk の出力を下に流す
 */
public partial class AddWindow : Window
{
    readonly string exe;
    bool running;
    bool installPathEdited, importPathEdited, settingPath;

    /* できたディストリの名前 (一覧で選ぶため) */
    public string? CreatedName { get; private set; }

    static string DefaultDir => Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "ydk", "distros");

    public AddWindow(string exe, string? attachTo)
    {
        this.exe = exe;
        InitializeComponent();
        foreach (var d in Ydk.List().Where(d => d.InConf))
            AttachDistro.Items.Add(d.Name);
        if (attachTo != null)
            AttachDistro.SelectedItem = attachTo;
        else if (AttachDistro.Items.Count > 0)
            AttachDistro.SelectedIndex = 0;
        DiskPath.Text = Path.Combine(DefaultDir, "data.vhdx");
        Loaded += async (_, _) =>
        {
            var list = await Ydk.InstallListAsync(exe);
            foreach (var (name, desc) in list)
                CatalogBox.Items.Add(new ComboBoxItem { Content = $"{name} — {desc}", Tag = name });
            if (CatalogBox.Items.Count > 0)
                CatalogBox.SelectedIndex = 0;
        };
    }

    public void SelectMode(string mode)
    {
        Modes.SelectedItem = mode switch { "import" => ImportTab, "register" => RegisterTab, "disk" => DiskTab, _ => InstallTab };
    }

    void OnModeChanged(object sender, SelectionChangedEventArgs e)
    {
        if (e.OriginalSource != Modes || RunButton == null)
            return;
        RunButton.Content = Modes.SelectedItem == ImportTab ? "インポート"
                          : Modes.SelectedItem == RegisterTab ? "登録"
                          : Modes.SelectedItem == DiskTab ? "作成"
                          : "インストール";
    }

    void OnCatalogChanged(object sender, SelectionChangedEventArgs e)
    {
        if (CatalogBox.SelectedItem is ComboBoxItem ci)
            InstallName.Text = (string)ci.Tag;
    }

    /* 名前を変えたら、保存先 (自分で直していなければ) を 既定のフォルダ\名前.vhdx に */
    void OnNameChanged(object sender, TextChangedEventArgs e)
    {
        settingPath = true;
        if (sender == InstallName && !installPathEdited)
            InstallPath.Text = InstallName.Text.Length > 0 ? Path.Combine(DefaultDir, InstallName.Text + ".vhdx") : "";
        if (sender == ImportName && !importPathEdited)
            ImportPath.Text = ImportName.Text.Length > 0 ? Path.Combine(DefaultDir, ImportName.Text + ".vhdx") : "";
        settingPath = false;
    }

    void OnPathEdited(object sender, TextChangedEventArgs e)
    {
        if (settingPath)
            return;
        if (sender == InstallPath)
            installPathEdited = true;
        if (sender == ImportPath)
            importPathEdited = true;
    }

    void OnAttachChanged(object sender, RoutedEventArgs e) => AttachPanel.IsEnabled = DiskAttach.IsChecked == true;

    static string? SaveImage(Window owner, string current, string title)
    {
        var d = new Microsoft.Win32.SaveFileDialog
        {
            Title = title, Filter = "VHDX (使った分だけ) (*.vhdx)|*.vhdx|イメージ (*.img)|*.img", DefaultExt = ".vhdx",
            OverwritePrompt = false, FileName = Path.GetFileName(current),
            InitialDirectory = Directory.Exists(Path.GetDirectoryName(current)) ? Path.GetDirectoryName(current) : ""
        };
        return d.ShowDialog(owner) == true ? d.FileName : null;
    }

    void OnBrowseInstallPath(object sender, RoutedEventArgs e)
    {
        if (SaveImage(this, InstallPath.Text, "イメージの保存先") is { } p)
            InstallPath.Text = p;
    }

    void OnBrowseImportPath(object sender, RoutedEventArgs e)
    {
        if (SaveImage(this, ImportPath.Text, "イメージの保存先") is { } p)
            ImportPath.Text = p;
    }

    void OnBrowseDisk(object sender, RoutedEventArgs e)
    {
        if (SaveImage(this, DiskPath.Text, "ディスクの保存先") is { } p)
            DiskPath.Text = p;
    }

    void OnBrowseSource(object sender, RoutedEventArgs e)
    {
        var d = new Microsoft.Win32.OpenFileDialog
        {
            Title = "インポート元", Filter = "tar (*.tar;*.gz;*.tgz;*.xz;*.zst)|*.tar;*.gz;*.tgz;*.xz;*.zst|すべてのファイル (*.*)|*.*"
        };
        if (d.ShowDialog(this) == true)
        {
            ImportSource.Text = d.FileName;
            if (ImportName.Text.Length == 0)
            {
                string n = Path.GetFileName(d.FileName);
                n = n.Split('.')[0];
                ImportName.Text = new string(n.Where(c => char.IsAsciiLetterOrDigit(c) || c is '-' or '_').ToArray());
            }
        }
    }

    void OnBrowseRegister(object sender, RoutedEventArgs e)
    {
        var d = new Microsoft.Win32.OpenFileDialog { Title = "イメージ", Filter = "イメージ (*.img;*.vhdx)|*.img;*.vhdx|すべてのファイル (*.*)|*.*" };
        if (d.ShowDialog(this) == true)
        {
            RegPath.Text = d.FileName;
            if (RegName.Text.Length == 0)
                RegName.Text = new string(Path.GetFileNameWithoutExtension(d.FileName)
                    .Where(c => char.IsAsciiLetterOrDigit(c) || c is '-' or '_' or '.').ToArray());
        }
    }

    /* 保存先とサイズを確かめる。問題があれば理由 */
    static string? CheckImage(string path, string sizeText, out int gb)
    {
        gb = 0;
        if (path.Length == 0)
            return "保存先を入れてください。";
        if (!path.EndsWith(".vhdx", StringComparison.OrdinalIgnoreCase) && !path.EndsWith(".img", StringComparison.OrdinalIgnoreCase))
            return "保存先は .vhdx か .img で終わるファイル名にしてください。";
        if (!Path.IsPathFullyQualified(path))
            return "保存先は C:\\… のような完全なパスにしてください。";
        if (File.Exists(path))
            return $"{path} はもうあります。別の名前にしてください。";
        if (!int.TryParse(sizeText.Trim(), out gb) || gb < 1 || gb > 4096)
            return "サイズは 1 から 4096 (GB) の数にしてください。";
        return null;
    }

    async void OnRun(object sender, RoutedEventArgs e)
    {
        if (running)
            return;
        string? err;
        if (Modes.SelectedItem == RegisterTab)
        {
            Register();
            return;
        }
        List<string> args;
        string? name = null;
        if (Modes.SelectedItem == InstallTab)
        {
            name = InstallName.Text.Trim();
            if (CatalogBox.SelectedItem is not ComboBoxItem ci)
            {
                err = "ディストリを選んでください。";
                args = new();
            }
            else
            {
                err = Ydk.CheckName(name) ?? CheckImage(InstallPath.Text.Trim(), InstallSize.Text, out _);
                args = new() { "--install", (string)ci.Tag, "--name", name, "--location", InstallPath.Text.Trim(),
                               "--size", InstallSize.Text.Trim() };
            }
        }
        else if (Modes.SelectedItem == ImportTab)
        {
            name = ImportName.Text.Trim();
            string src = ImportSource.Text.Trim();
            err = src.Length == 0 ? "インポート元を入れてください。"
                : !(src.StartsWith("docker://") || src.StartsWith("https://") || src.StartsWith("http://") || File.Exists(src))
                    ? $"{src} が見つかりません。"
                    : Ydk.CheckName(name) ?? CheckImage(ImportPath.Text.Trim(), ImportSize.Text, out _);
            args = new() { "--import", name, ImportPath.Text.Trim(), src, "--size", ImportSize.Text.Trim() };
        }
        else
        {
            err = CheckImage(DiskPath.Text.Trim(), DiskSize.Text, out _);
            if (err == null && DiskAttach.IsChecked == true)
            {
                string m = AttachMount.Text.Trim();
                if (AttachDistro.SelectedItem == null)
                    err = "ディスクを足すディストリを選んでください。";
                else if (!m.StartsWith('/') || m.Contains(':') || m.Contains(' '))
                    err = "マウント先は /data のような Linux のパスにしてください (空白と : は使えません)。";
            }
            args = new() { "--new-disk", DiskPath.Text.Trim(), "--size", DiskSize.Text.Trim() };
        }
        if (err != null)
        {
            MessageBox.Show(this, err, Title, MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }

        running = true;
        RunButton.IsEnabled = Modes.IsEnabled = false;
        CloseButton.IsEnabled = false;
        Busy.Visibility = Visibility.Visible;
        Output.Visibility = Visibility.Visible;
        Output.Text = "";
        void line(string s) => Dispatcher.BeginInvoke(() =>
        {
            Output.AppendText(s + "\n");
            Output.ScrollToEnd();
        });
        line("> ydk " + string.Join(" ", args));
        int code;
        try { code = await Ydk.RunStreamAsync(exe, args, line); }
        catch (Exception ex) when (ex is System.ComponentModel.Win32Exception or InvalidOperationException)
        {
            line($"ydk を起動できませんでした: {ex.Message}");
            code = -1;
        }
        running = false;
        Busy.Visibility = Visibility.Collapsed;
        RunButton.IsEnabled = Modes.IsEnabled = true;
        CloseButton.IsEnabled = true;
        if (code != 0)
        {
            line($"失敗しました (終了コード {code})。上の出力を見てください。");
            return;
        }
        if (Modes.SelectedItem == DiskTab)
        {
            if (DiskAttach.IsChecked == true && AttachDistro.SelectedItem is string target)
            {
                try
                {
                    var conf = ConfFile.Load(Ydk.ConfPath);
                    var disks = ConfFile.Multi(conf.Section(target), "disk", 8);
                    disks.Add($"{DiskPath.Text.Trim()}:{AttachMount.Text.Trim()}");
                    conf.SetMulti(target, "disk", disks, 8);
                    conf.Save();
                    line($"{target} の追加ディスクにしました ({AttachMount.Text.Trim()})。次の起動から使えます。");
                }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                {
                    line($"ydk.conf に書けませんでした: {ex.Message}");
                }
            }
            line("できました。");
            return;
        }
        CreatedName = name;
        line("できました。「閉じる」で一覧に戻ります。");
    }

    void Register()
    {
        string path = RegPath.Text.Trim(), name = RegName.Text.Trim();
        string? err = path.Length == 0 ? "イメージを選んでください。"
                    : !File.Exists(path) && !Directory.Exists(path) ? $"{path} が見つかりません。"
                    : Ydk.CheckName(name);
        if (err != null)
        {
            MessageBox.Show(this, err, Title, MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }
        try
        {
            var conf = ConfFile.Load(Ydk.ConfPath);
            conf.Set(name, "image", path);
            conf.Save();
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            MessageBox.Show(this, $"ydk.conf に書けませんでした: {ex.Message}", Title, MessageBoxButton.OK, MessageBoxImage.Error);
            return;
        }
        CreatedName = name;
        DialogResult = true;
    }

    void OnClose(object sender, RoutedEventArgs e)
    {
        if (running)
            return;
        if (CreatedName != null)
            DialogResult = true;
        else
            Close();
    }

    protected override void OnClosing(System.ComponentModel.CancelEventArgs e)
    {
        if (running)
        {
            MessageBox.Show(this, "終わるまで待ってください。途中で止めると、作りかけのイメージが残ることがあります。", Title,
                            MessageBoxButton.OK, MessageBoxImage.Information);
            e.Cancel = true;
        }
        base.OnClosing(e);
    }
}
