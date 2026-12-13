using System.Diagnostics;
using System.Windows;
using System.Windows.Automation;
using System.Windows.Controls;
using System.Windows.Media;

namespace YdkLauncher;

/*
 * 設定のタブ: 選んだディストリの ydk.conf の節を、Settings.All の項目ごとのカードで見せて直す。保存は ConfFile で、
 * 変えたキーの行だけを書き換える。既定の値にしたキーは行を消す (書かない)
 */
public partial class MainWindow
{
    sealed class Field
    {
        public required SettingDef Def;
        public required Func<string> Get;
        public required Action<string> Put;
        public required FrameworkElement Focus;
        public string Original = "";
    }

    readonly List<Field> fields = new();
    string? settingsFor;
    CheckBox? defaultBox;
    bool defaultOriginal;
    bool loadingSettings;

    bool SettingsDirty => settingsFor != null &&
        (fields.Any(f => f.Get() != f.Original) || (defaultBox != null && defaultBox.IsChecked == true) != defaultOriginal);

    static string Norm(SettingDef d, string? v)
    {
        v = (v ?? "").Trim();
        if (d.Kind == SettingKind.Bool)
            return (v.Length == 0 ? d.Default : v).Equals("true", StringComparison.OrdinalIgnoreCase) ? "true" : "false";
        if (d.Kind == SettingKind.Multi)
            return string.Join("\n", v.Replace("\r", "").Split('\n').Select(s => s.Trim()).Where(s => s.Length > 0));
        return v;
    }

    void BuildSettings()
    {
        var d = Selected;
        loadingSettings = true;
        SettingsHost.Children.Clear();
        fields.Clear();
        defaultBox = null;
        settingsFor = null;
        try
        {
            if (d == null)
                return;
            if (!d.Info.InConf)
            {
                SettingsHost.Children.Add(new TextBlock
                {
                    Text = $"{d.Name} は ydk.conf に無い名前で動いています (ydkd serve で起動したもの)。設定はコマンドラインで決まっています。",
                    TextWrapping = TextWrapping.Wrap
                });
                return;
            }
            settingsFor = d.Name;
            var conf = ConfFile.Load(Ydk.ConfPath);
            var sec = conf.Section(d.Name);

            /* 既定のディストリ ([ydk] default) */
            defaultOriginal = d.Info.IsDefault;
            defaultBox = new CheckBox { IsChecked = defaultOriginal, VerticalAlignment = VerticalAlignment.Center };
            AutomationProperties.SetName(defaultBox, "既定のディストリにする");
            defaultBox.Click += (_, _) => OnSettingChanged();
            SettingsHost.Children.Add(Card("既定のディストリにする",
                "ydk で -n を省いたときに使うディストリです。", defaultBox, "[ydk] default"));

            string? group = null;
            foreach (var def in Settings.All)
            {
                if (def.Group != group)
                {
                    group = def.Group;
                    SettingsHost.Children.Add(new TextBlock { Text = group, Style = (Style)FindResource("SectionTitle"), Margin = new Thickness(0, 20, 0, 8) });
                }
                string raw = def.Kind == SettingKind.Multi
                    ? string.Join("\n", ConfFile.Multi(sec, def.Key, def.Max))
                    : sec.GetValueOrDefault(def.Key, "");
                var f = MakeField(def);
                f.Put(def.Kind == SettingKind.Bool ? Norm(def, raw) : raw);
                f.Original = f.Get();
                fields.Add(f);
                SettingsHost.Children.Add(Card(def.Label, def.Help, f.Focus.Parent as FrameworkElement ?? f.Focus, def.Key));
            }

            var open = new Button { Content = "ydk.conf をメモ帳で開く", Padding = new Thickness(12, 6, 12, 6), HorizontalAlignment = HorizontalAlignment.Left, Margin = new Thickness(0, 20, 0, 0) };
            open.Click += (_, _) => Try(() => Process.Start(new ProcessStartInfo("notepad.exe", Ydk.ConfPath) { UseShellExecute = false })?.Dispose());
            SettingsHost.Children.Add(open);
            SettingsHost.Children.Add(new TextBlock
            {
                Text = $"ここに無い設定 (desktop-scale、vcxsrv など) は、ファイルを直接編集してください。保存する前の内容は {System.IO.Path.GetFileName(Ydk.ConfPath)}.bak に残します。",
                Style = (Style)FindResource("Caption"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 8, 0, 0)
            });
        }
        finally
        {
            loadingSettings = false;
            UpdateSaveState();
        }
    }

    /* 1 項目のカード: 左に名前 (と ydk.conf のキー名) と説明、右に入力 */
    FrameworkElement Card(string label, string help, FrameworkElement control, string key)
    {
        var g = new Grid { Margin = new Thickness(0, 0, 0, 6) };
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star), MinWidth = 220 });
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var left = new StackPanel { Margin = new Thickness(0, 0, 16, 0), VerticalAlignment = VerticalAlignment.Center };
        var title = new TextBlock { FontSize = 14, TextWrapping = TextWrapping.Wrap };
        title.Inlines.Add(new System.Windows.Documents.Run(label));
        var k = new System.Windows.Documents.Run("   " + key) { FontFamily = new FontFamily("Cascadia Mono, Consolas"), FontSize = 12 };
        k.SetResourceReference(System.Windows.Documents.TextElement.ForegroundProperty, "TextFillColorSecondaryBrush");
        title.Inlines.Add(k);
        left.Children.Add(title);
        left.Children.Add(new TextBlock { Text = help, Style = (Style)FindResource("Caption"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 2, 0, 0) });
        g.Children.Add(left);
        control.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(control, 1);
        g.Children.Add(control);
        var b = new Border
        {
            Child = g, Padding = new Thickness(16, 12, 16, 12), CornerRadius = new CornerRadius(6), BorderThickness = new Thickness(1),
            Margin = new Thickness(0, 0, 0, 4)
        };
        b.SetResourceReference(Border.BackgroundProperty, "CardBackgroundFillColorDefaultBrush");
        b.SetResourceReference(Border.BorderBrushProperty, "CardStrokeColorDefaultBrush");
        return b;
    }

    Field MakeField(SettingDef def)
    {
        switch (def.Kind)
        {
            case SettingKind.Bool:
            {
                var c = new CheckBox();
                AutomationProperties.SetName(c, def.Label);
                c.Click += (_, _) => OnSettingChanged();
                return new Field { Def = def, Focus = c, Get = () => c.IsChecked == true ? "true" : "false", Put = v => c.IsChecked = v == "true" };
            }
            case SettingKind.Choice:
            case SettingKind.Size:
            {
                string[] items = def.Kind == SettingKind.Size ? new[] { "", "512M", "1G", "2G", "4G", "8G", "16G" } : def.Choices ?? Array.Empty<string>();
                bool editable = def.Kind == SettingKind.Size || def.Key == "gui-scale";
                var cb = new ComboBox { Width = 220, IsEditable = editable };
                foreach (string it in items)
                    cb.Items.Add(new ComboBoxItem { Content = it.Length == 0 ? "(書かない)" : it, Tag = it });
                AutomationProperties.SetName(cb, def.Label);
                cb.SelectionChanged += (_, _) => OnSettingChanged();
                if (editable)
                    cb.AddHandler(System.Windows.Controls.Primitives.TextBoxBase.TextChangedEvent, new TextChangedEventHandler((_, _) => OnSettingChanged()));
                string get()
                {
                    if (cb.SelectedItem is ComboBoxItem ci && (!editable || (string)ci.Content == cb.Text))
                        return (string)ci.Tag;
                    string t = (cb.Text ?? "").Trim();
                    return t == "(書かない)" ? "" : t;
                }
                void put(string v)
                {
                    var hit = cb.Items.Cast<ComboBoxItem>().FirstOrDefault(i => ((string)i.Tag).Equals(v, StringComparison.OrdinalIgnoreCase));
                    if (hit != null)
                        cb.SelectedItem = hit;
                    else if (editable)
                    {
                        cb.SelectedItem = null;
                        cb.Text = v;
                    }
                    else
                    {
                        var extra = new ComboBoxItem { Content = v, Tag = v };
                        cb.Items.Add(extra);
                        cb.SelectedItem = extra;
                    }
                }
                return new Field { Def = def, Focus = cb, Get = get, Put = put };
            }
            case SettingKind.Multi:
            {
                var tb = new TextBox { Width = 420, AcceptsReturn = true, TextWrapping = TextWrapping.NoWrap, MinLines = 2, MaxLines = 8, VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
                AutomationProperties.SetName(tb, def.Label);
                tb.TextChanged += (_, _) => OnSettingChanged();
                return new Field { Def = def, Focus = tb, Get = () => Norm(def, tb.Text), Put = v => tb.Text = v };
            }
            default: /* Text、File、Folder */
            {
                var tb = new TextBox { Width = def.Kind == SettingKind.Text ? 320 : 360 };
                AutomationProperties.SetName(tb, def.Label);
                tb.TextChanged += (_, _) => OnSettingChanged();
                var f = new Field { Def = def, Focus = tb, Get = () => tb.Text.Trim(), Put = v => tb.Text = v };
                if (def.Kind == SettingKind.Text)
                    return f;
                var browse = new Button { Content = "参照…", Padding = new Thickness(10, 5, 10, 5), Margin = new Thickness(6, 0, 0, 0) };
                AutomationProperties.SetName(browse, $"{def.Label} を選ぶ");
                browse.Click += (_, _) => Browse(def, tb);
                var row = new StackPanel { Orientation = Orientation.Horizontal };
                row.Children.Add(tb);
                row.Children.Add(browse);
                return f;
            }
        }
    }

    void Browse(SettingDef def, TextBox tb)
    {
        string cur = tb.Text.Trim();
        string? dir = null;
        try { dir = cur.Length > 0 ? System.IO.Path.GetDirectoryName(cur) : null; } catch (ArgumentException) { }
        if (def.Kind == SettingKind.Folder)
        {
            var d = new Microsoft.Win32.OpenFolderDialog { Title = def.Label, InitialDirectory = cur.Length > 0 ? cur : "" };
            if (d.ShowDialog(this) == true)
                tb.Text = d.FolderName;
            return;
        }
        var o = new Microsoft.Win32.OpenFileDialog
        {
            Title = def.Label, Filter = def.FileFilter ?? "すべてのファイル (*.*)|*.*", CheckFileExists = def.Key != "log",
            InitialDirectory = dir ?? ""
        };
        if (o.ShowDialog(this) == true)
            tb.Text = o.FileName;
    }

    void OnSettingChanged()
    {
        if (!loadingSettings)
            UpdateSaveState();
    }

    void UpdateSaveState()
    {
        bool dirty = SettingsDirty;
        SaveButton.IsEnabled = dirty && !busy;
        RevertButton.IsEnabled = dirty;
        if (dirty)
            SaveStatus.Text = "変更があります。保存すると ydk.conf に書きます。";
        else if (SaveStatus.Text.StartsWith("変更があります", StringComparison.Ordinal))
            SaveStatus.Text = "";
    }

    void OnRevert(object sender, RoutedEventArgs e)
    {
        BuildSettings();
        SaveStatus.Text = "";
    }

    /* 保存。変えたものだけを書く。書けたら true */
    bool SaveSettings()
    {
        if (settingsFor == null || !SettingsDirty)
            return true;
        foreach (var f in fields)
        {
            string v = f.Get();
            if (f.Def.Kind != SettingKind.Multi && f.Def.Validate(v) is { } err)
            {
                Tabs.SelectedItem = SettingsTab;
                Info(true, err);
                f.Focus.Focus();
                return false;
            }
        }
        string name = settingsFor;
        bool restart = false;
        try
        {
            var conf = ConfFile.Load(Ydk.ConfPath);
            foreach (var f in fields)
            {
                string v = f.Get();
                if (v == f.Original)
                    continue;
                restart |= f.Def.Restart;
                if (f.Def.Kind == SettingKind.Multi)
                    conf.SetMulti(name, f.Def.Key, v.Length == 0 ? Array.Empty<string>() : v.Split('\n'), f.Def.Max);
                else
                    conf.Set(name, f.Def.Key, v.Length == 0 || (f.Def.Default.Length > 0 && v == f.Def.Default) ? null : v);
            }
            bool def = defaultBox?.IsChecked == true;
            if (def != defaultOriginal)
                conf.Set("ydk", "default", def ? name : null);
            conf.Save();
        }
        catch (Exception ex) when (ex is System.IO.IOException or UnauthorizedAccessException)
        {
            Info(true, $"ydk.conf に書けませんでした: {ex.Message}");
            return false;
        }
        bool running = Ydk.IsRunning(name);
        RefreshList();
        BuildSettings();
        SaveStatus.Text = "保存しました。";
        if (running && restart)
            Info(false, $"保存しました。動いている {name} には、止めて起動し直すと効きます (「再起動」)。");
        else
            CloseInfo();
        return true;
    }

    void OnSave(object sender, RoutedEventArgs e) => SaveSettings();

    /* ほかのディストリに移る前に、直しかけの設定をどうするか聞く */
    bool ConfirmLeaveSettings()
    {
        if (!SettingsDirty)
            return true;
        var r = MessageBox.Show(this, $"{settingsFor} の設定の変更を保存しますか?", "yadokari",
                                MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.Yes);
        return r != MessageBoxResult.Yes || SaveSettings();
    }

    void OnTabChanged(object sender, SelectionChangedEventArgs e)
    {
        if (e.OriginalSource == Tabs && Tabs.SelectedItem == SettingsTab && settingsFor != Selected?.Name)
            BuildSettings();
    }
}
