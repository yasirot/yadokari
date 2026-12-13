using System.Diagnostics;
using System.IO;
using System.Text;

namespace YdkLauncher;

/* ydk.conf の 1 節 (ディストリ) */
public sealed record DistroInfo(string Name, string? Image, bool IsDefault, bool Running, bool InConf,
                                IReadOnlyDictionary<string, string> Keys);

/* Linux のアプリ (.desktop) */
public sealed record AppInfo(string Path, string Name, bool Terminal, string Categories);

public sealed record RunResult(int ExitCode, string Stdout, string Stderr, bool TimedOut);

/*
 * ydk.exe とホストの ydk.conf の扱い。一覧は ydk --list と同じ形で、ydk.conf の節と、待ち受けている名前付きパイプ
 * (\\.\pipe\ydkd-<名前>) から作る (src/ydk/main.c の list)。パイプを開いて確かめることはしない (ydkd の待ち受けの
 * インスタンスを使ってしまう)。ydk.conf は UTF-8 で、注釈は行の先頭の # か ;、節とキーは小文字 (internal/usage.md)
 */
public static class Ydk
{
    public static string ConfPath =>
        Environment.GetEnvironmentVariable("YDK_CONFIG") is { Length: > 0 } p
            ? p
            : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".ydk.conf");

    /* ydk.exe: ランチャーと同じフォルダ、環境変数 YDK_EXE、PATH の順 */
    public static string? FindExe()
    {
        string here = Path.Combine(AppContext.BaseDirectory, "ydk.exe");
        if (File.Exists(here))
            return here;
        if (Environment.GetEnvironmentVariable("YDK_EXE") is { Length: > 0 } e && File.Exists(e))
            return e;
        foreach (string dir in (Environment.GetEnvironmentVariable("PATH") ?? "").Split(';'))
        {
            try
            {
                string c = Path.Combine(dir.Trim(), "ydk.exe");
                if (dir.Length > 0 && File.Exists(c))
                    return c;
            }
            catch (ArgumentException) { }
        }
        return null;
    }

    static Dictionary<string, Dictionary<string, string>> ReadConf(out List<string> order)
    {
        var secs = new Dictionary<string, Dictionary<string, string>>(StringComparer.OrdinalIgnoreCase);
        order = new List<string>();
        string text;
        try { text = File.ReadAllText(ConfPath, Encoding.UTF8); }
        catch (IOException) { return secs; }
        catch (UnauthorizedAccessException) { return secs; }
        Dictionary<string, string>? cur = null;
        foreach (string raw in text.Split('\n'))
        {
            string line = raw.Trim();
            if (line.Length == 0 || line[0] == '#' || line[0] == ';')
                continue;
            if (line[0] == '[' && line.EndsWith(']'))
            {
                string name = line[1..^1].Trim();
                if (!secs.TryGetValue(name, out cur))
                {
                    cur = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
                    secs[name] = cur;
                    order.Add(name);
                }
                continue;
            }
            int eq = line.IndexOf('=');
            if (cur != null && eq > 0)
                cur[line[..eq].Trim()] = ConfFile.Unquote(line[(eq + 1)..]);
        }
        return secs;
    }

    static HashSet<string> RunningNames()
    {
        var set = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        try
        {
            foreach (string p in Directory.GetFiles(@"\\.\pipe\"))
            {
                string n = Path.GetFileName(p);
                if (n.StartsWith("ydkd-", StringComparison.OrdinalIgnoreCase))
                    set.Add(n[5..]);
            }
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
        return set;
    }

    public static List<DistroInfo> List()
    {
        var secs = ReadConf(out var order);
        var running = RunningNames();
        string def = secs.TryGetValue("ydk", out var y) && y.TryGetValue("default", out var d) ? d : "default";
        var list = new List<DistroInfo>();
        foreach (string name in order)
        {
            if (name.Equals("ydk", StringComparison.OrdinalIgnoreCase))
                continue;
            var keys = secs[name];
            list.Add(new DistroInfo(name, keys.GetValueOrDefault("image"), name.Equals(def, StringComparison.OrdinalIgnoreCase),
                                    running.Contains(name), true, keys));
            running.Remove(name);
        }
        /* ydk.conf に無い名前で動いているもの (ydkd serve で起動したもの) */
        foreach (string name in running.Order())
            list.Add(new DistroInfo(name, null, name.Equals(def, StringComparison.OrdinalIgnoreCase), true, false,
                                    new Dictionary<string, string>()));
        return list;
    }

    public static bool IsRunning(string name) => RunningNames().Contains(name);

    static ProcessStartInfo Psi(string exe, IEnumerable<string> args)
    {
        var psi = new ProcessStartInfo(exe) { UseShellExecute = false };
        foreach (string a in args)
            psi.ArgumentList.Add(a);
        return psi;
    }

    /*
     * 窓なしで動かして出力を受け取る。--no-tty を付ける (窓の無い ydk が端末に書くと止まることがあった)。ydk が自分で
     * 起動する ydkd はハンドルを引き継がない (src/ydk/main.c) が、出力の終わりは待たずに終わりを時間で待つ
     */
    public static async Task<RunResult> RunAsync(string exe, IEnumerable<string> args, TimeSpan timeout)
    {
        var psi = Psi(exe, args);
        psi.CreateNoWindow = true;
        psi.RedirectStandardOutput = true;
        psi.RedirectStandardError = true;
        psi.RedirectStandardInput = true;
        psi.StandardOutputEncoding = Encoding.UTF8;
        psi.StandardErrorEncoding = Encoding.UTF8;
        using var p = new Process { StartInfo = psi };
        var o = new StringBuilder();
        var e = new StringBuilder();
        p.OutputDataReceived += (_, ev) => { if (ev.Data != null) lock (o) o.AppendLine(ev.Data); };
        p.ErrorDataReceived += (_, ev) => { if (ev.Data != null) lock (e) e.AppendLine(ev.Data); };
        p.Start();
        p.StandardInput.Close();
        p.BeginOutputReadLine();
        p.BeginErrorReadLine();
        using var cts = new CancellationTokenSource(timeout);
        bool timedOut = false;
        try { await p.WaitForExitAsync(cts.Token); }
        catch (OperationCanceledException)
        {
            timedOut = true;
            try { p.Kill(); } catch (InvalidOperationException) { }
        }
        await Task.Delay(50); /* 残りの行を受け取る */
        lock (o) lock (e)
            return new RunResult(timedOut ? -1 : p.ExitCode, o.ToString(), e.ToString(), timedOut);
    }

    /*
     * 時間のかかるもの (インストール、インポート、ディスクの作成): 出力を 1 行ずつ渡しながら終わりを待つ。終了コードを返す。
     * 確かめの問い ([y/N]) には答えない (標準入力は閉じる。消すものは --yes を付けて呼ぶ)
     */
    public static async Task<int> RunStreamAsync(string exe, IEnumerable<string> args, Action<string> onLine)
    {
        var psi = Psi(exe, args);
        psi.CreateNoWindow = true;
        psi.RedirectStandardOutput = true;
        psi.RedirectStandardError = true;
        psi.RedirectStandardInput = true;
        psi.StandardOutputEncoding = Encoding.UTF8;
        psi.StandardErrorEncoding = Encoding.UTF8;
        using var p = new Process { StartInfo = psi };
        p.OutputDataReceived += (_, ev) => { if (ev.Data != null) onLine(ev.Data); };
        p.ErrorDataReceived += (_, ev) => { if (ev.Data != null) onLine(ev.Data); };
        p.Start();
        p.StandardInput.Close();
        p.BeginOutputReadLine();
        p.BeginErrorReadLine();
        await p.WaitForExitAsync();
        await Task.Delay(100);
        return p.ExitCode;
    }

    /* ydk --install --list: 「  名前  説明  (元)」の行 */
    public static async Task<List<(string Name, string Desc)>> InstallListAsync(string exe)
    {
        var r = await RunAsync(exe, new[] { "--install", "--list" }, TimeSpan.FromSeconds(20));
        var list = new List<(string, string)>();
        foreach (string raw in r.Stdout.Split('\n'))
        {
            string line = raw.TrimEnd('\r');
            if (!line.StartsWith("  "))
                continue;
            string t = line.Trim();
            int sp = t.IndexOf(' ');
            if (sp <= 0)
                continue;
            list.Add((t[..sp], t[sp..].Trim()));
        }
        return list;
    }

    /* ydk.conf の節の名前に使えるか (src/ydk/distro.c の valid_name と同じ) */
    public static string? CheckName(string name)
    {
        if (name.Length == 0)
            return "名前を入れてください。";
        if (name.Length > 64 || name.Equals("ydk", StringComparison.OrdinalIgnoreCase) ||
            !name.All(c => c is >= 'a' and <= 'z' or >= 'A' and <= 'Z' or >= '0' and <= '9' or '-' or '_' or '.'))
            return "名前に使えるのは英数字と - _ . です (64 文字まで。ydk は使えません)。";
        if (List().Any(d => d.InConf && d.Name.Equals(name, StringComparison.OrdinalIgnoreCase)))
            return $"{name} はもうあります。";
        return null;
    }

    /* ydkd のログ: ydk.conf の log か、イメージと同じ場所の .log (src/ydk/main.c) */
    public static string? LogPath(DistroInfo d) =>
        d.Keys.TryGetValue("log", out var l) && l.Length > 0 ? l : d.Image is { Length: > 0 } i ? i + ".log" : null;

    /* 窓を開いたまま (ターミナル、デスクトップ)。終わりは待たない */
    public static void Launch(string exe, IEnumerable<string> args, bool newConsole)
    {
        var psi = Psi(exe, args);
        if (newConsole)
        {
            psi.UseShellExecute = true; /* 新しいコンソール */
        }
        else
        {
            psi.CreateNoWindow = true;
        }
        Process.Start(psi)?.Dispose();
    }

    /* 端末のアプリ (Terminal=true): Exec をディストリの中で読み、前面で動かす */
    const string TermScript = """
        ex=$(awk '/^\[/ { s = $0; next } s == "[Desktop Entry]" && /^Exec=/ { print substr($0, 6); exit }' "$1" |
             sed -e 's/%[fFuUdDnNickvm]//g' -e 's/%%/%/g')
        exec sh -c "exec $ex"
        """;

    /* ターミナル: Windows Terminal があればそのタブで、無ければ新しいコンソールで。desktop があればそのアプリ、無ければ
     * ydk のログインシェル */
    public static void OpenTerminal(string exe, string name, string? desktop = null)
    {
        var args = new List<string> { "-n", name };
        if (desktop != null)
            args.AddRange(new[] { "sh", "-c", TermScript, "sh", desktop });
        string? wt = FindOnPath("wt.exe");
        if (wt != null)
            Launch(wt, new[] { "new-tab", "--title", name, exe }.Concat(args), false);
        else
            Launch(exe, args, true);
    }

    static string? FindOnPath(string file)
    {
        string apps = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                                   "Microsoft", "WindowsApps", file);
        if (File.Exists(apps))
            return apps;
        foreach (string dir in (Environment.GetEnvironmentVariable("PATH") ?? "").Split(';'))
        {
            try
            {
                string c = Path.Combine(dir.Trim(), file);
                if (dir.Length > 0 && File.Exists(c))
                    return c;
            }
            catch (ArgumentException) { }
        }
        return null;
    }

    /*
     * ディストリの中で .desktop を並べる (動いているときだけ呼ぶ。動いていなければ ydk が起動してしまう)。
     * 1 行に「パス TAB 名前 TAB 端末か TAB 分類」。NoDisplay、Hidden、Type が Application でないもの、Exec の無いものは
     * 出さない。名前は Name[ja] があればそれ
     */
    const string ListScript = """
        for f in /usr/share/applications/*.desktop /usr/local/share/applications/*.desktop "$HOME"/.local/share/applications/*.desktop; do
          [ -f "$f" ] || continue
          awk -v f="$f" '
            /^\[/ { sec = $0; next }
            sec != "[Desktop Entry]" { next }
            /^Name=/ && n == "" { n = substr($0, 6) }
            /^Name\[ja\]=/ { nj = substr($0, 10) }
            /^NoDisplay=true/ || /^Hidden=true/ { hide = 1 }
            /^Type=/ { t = substr($0, 6) }
            /^Terminal=true/ { term = 1 }
            /^Exec=/ { ex = 1 }
            /^Categories=/ { cat = substr($0, 12) }
            END { if (!hide && ex && (t == "" || t == "Application")) printf "%s\t%s\t%d\t%s\n", f, (nj != "" ? nj : n), term, cat }
          ' "$f"
        done
        """;

    public static async Task<(List<AppInfo> Apps, string? Error)> ListAppsAsync(string exe, string name)
    {
        var r = await RunAsync(exe, new[] { "-n", name, "--no-tty", "sh", "-c", ListScript }, TimeSpan.FromSeconds(30));
        if (r.TimedOut)
            return (new List<AppInfo>(), "アプリの一覧が 30 秒で返りませんでした。");
        if (r.ExitCode != 0)
            return (new List<AppInfo>(), $"アプリの一覧を取れませんでした (終了コード {r.ExitCode})。{r.Stderr.Trim()}");
        var apps = new List<AppInfo>();
        var seen = new HashSet<string>();
        foreach (string line in r.Stdout.Split('\n', StringSplitOptions.RemoveEmptyEntries))
        {
            string[] c = line.TrimEnd('\r').Split('\t');
            if (c.Length < 4 || c[1].Length == 0 || !seen.Add(c[1] + "\0" + c[0][(c[0].LastIndexOf('/') + 1)..]))
                continue;
            apps.Add(new AppInfo(c[0], c[1], c[2] == "1", c[3]));
        }
        apps.Sort((a, b) => string.Compare(a.Name, b.Name, StringComparison.CurrentCultureIgnoreCase));
        return (apps, null);
    }

    /*
     * .desktop のアプリを起動する。Exec はディストリの中で読み、フィールドコード (%f %U など) を外して、セッションから
     * 切り離して動かす。3 秒のうちに失敗で終わったら、その出力を返す (窓が出ない理由を見せる)
     */
    const string LaunchScript = """
        f="$1"
        ex=$(awk '/^\[/ { s = $0; next } s == "[Desktop Entry]" && /^Exec=/ { print substr($0, 6); exit }' "$f" |
             sed -e 's/%[fFuUdDnNickvm]//g' -e 's/%%/%/g')
        [ -n "$ex" ] || { echo "Exec がありません: $f" >&2; exit 2; }
        log=$(mktemp /tmp/ydk-launch.XXXXXX)
        setsid sh -c "exec $ex" </dev/null >"$log" 2>&1 &
        pid=$!
        i=0
        while [ $i -lt 30 ]; do
          kill -0 $pid 2>/dev/null || break
          sleep 0.1
          i=$((i + 1))
        done
        if ! kill -0 $pid 2>/dev/null; then
          wait $pid
          c=$?
          if [ $c -ne 0 ]; then
            tail -n 15 "$log" >&2
            rm -f "$log"
            exit $c
          fi
        fi
        exit 0
        """;

    public static Task<RunResult> LaunchAppAsync(string exe, string name, AppInfo app) =>
        RunAsync(exe, new[] { "-n", name, "--no-tty", "sh", "-c", LaunchScript, "sh", app.Path }, TimeSpan.FromSeconds(60));
}
