using System.IO;
using System.Text;

namespace YdkLauncher;

/*
 * ホストの ydk.conf を、注釈と並びを残したまま読み書きする。書き換えるのは、変えたキーの行だけ:
 * - 値を変えたキーはその行を置き換える。消したキーはその行を消す (注釈の ;key = ... の見本の行はそのまま)
 * - 新しいキーは、その節の最後のキーの行の後に足す (節が無ければファイルの終わりに節ごと足す)
 * - 番号付きのキー (share、share2…、disk、disk2… など) は、まとめて書き直す
 * 書く前に前のものを .bak に写す。改行は元のファイルに合わせる。値は "..." で囲んでもよい (conf.c と同じく外して読む)
 */
public sealed class ConfFile
{
    readonly List<string> lines;
    readonly string newline;
    public string Path { get; }

    ConfFile(string path, List<string> lines, string newline)
    {
        Path = path;
        this.lines = lines;
        this.newline = newline;
    }

    public static ConfFile Load(string path)
    {
        string text = File.Exists(path) ? File.ReadAllText(path, Encoding.UTF8) : "";
        string nl = text.Contains("\r\n") ? "\r\n" : "\n";
        var ls = text.Replace("\r\n", "\n").Split('\n').ToList();
        if (ls.Count > 0 && ls[^1].Length == 0)
            ls.RemoveAt(ls.Count - 1); /* 最後の改行 */
        return new ConfFile(path, ls, nl);
    }

    public static string Unquote(string v)
    {
        v = v.Trim();
        return v.Length >= 2 && v[0] == '"' && v[^1] == '"' ? v[1..^1] : v;
    }

    static string Quote(string v) => v.Length > 0 && (char.IsWhiteSpace(v[0]) || char.IsWhiteSpace(v[^1])) ? $"\"{v}\"" : v;

    static bool IsHeader(string line, out string name)
    {
        string t = line.Trim();
        name = "";
        if (t.Length < 2 || t[0] != '[' || !t.EndsWith(']'))
            return false;
        name = t[1..^1].Trim();
        return true;
    }

    static bool IsKey(string line, out string key, out string value)
    {
        string t = line.Trim();
        key = value = "";
        if (t.Length == 0 || t[0] == '#' || t[0] == ';' || t[0] == '[')
            return false;
        int eq = t.IndexOf('=');
        if (eq <= 0)
            return false;
        key = t[..eq].Trim();
        value = Unquote(t[(eq + 1)..]);
        return true;
    }

    /* 節の範囲 [見出しの行, 次の見出しの行) 。無ければ (-1, -1) */
    (int Head, int End) Range(string section)
    {
        for (int i = 0; i < lines.Count; i++)
            if (IsHeader(lines[i], out var n) && n.Equals(section, StringComparison.OrdinalIgnoreCase))
            {
                int j = i + 1;
                while (j < lines.Count && !IsHeader(lines[j], out _))
                    j++;
                return (i, j);
            }
        return (-1, -1);
    }

    public Dictionary<string, string> Section(string section)
    {
        var d = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        var (h, e) = Range(section);
        for (int i = h + 1; h >= 0 && i < e; i++)
            if (IsKey(lines[i], out var k, out var v))
                d[k] = v;
        return d;
    }

    /* 値を決める (null か空で消す) */
    public void Set(string section, string key, string? value)
    {
        var (h, e) = Range(section);
        if (h < 0)
        {
            if (string.IsNullOrEmpty(value))
                return;
            if (lines.Count > 0 && lines[^1].Trim().Length > 0)
                lines.Add("");
            lines.Add($"[{section}]");
            lines.Add($"{key} = {Quote(value)}");
            return;
        }
        int last = h;
        for (int i = h + 1; i < e; i++)
        {
            if (!IsKey(lines[i], out var k, out _))
                continue;
            if (k.Equals(key, StringComparison.OrdinalIgnoreCase))
            {
                if (string.IsNullOrEmpty(value))
                    lines.RemoveAt(i);
                else
                    lines[i] = $"{key} = {Quote(value)}";
                return;
            }
            last = i;
        }
        if (!string.IsNullOrEmpty(value))
            lines.Insert(last + 1, $"{key} = {Quote(value)}");
    }

    /* 番号付きのキー (key、key2、key3…) をまとめて書き直す */
    public void SetMulti(string section, string key, IReadOnlyList<string> values, int max)
    {
        for (int n = 1; n <= max; n++)
            Set(section, n == 1 ? key : key + n, null);
        for (int n = 1; n <= values.Count && n <= max; n++)
            Set(section, n == 1 ? key : key + n, values[n - 1]);
    }

    public static List<string> Multi(IReadOnlyDictionary<string, string> sec, string key, int max)
    {
        var r = new List<string>();
        for (int n = 1; n <= max; n++)
            if (sec.TryGetValue(n == 1 ? key : key + n, out var v) && v.Length > 0)
                r.Add(v);
        return r;
    }

    public void Save()
    {
        if (File.Exists(Path))
            File.Copy(Path, Path + ".bak", true);
        string dir = System.IO.Path.GetDirectoryName(Path) ?? ".";
        string tmp = System.IO.Path.Combine(dir, System.IO.Path.GetFileName(Path) + ".tmp");
        File.WriteAllText(tmp, string.Join(newline, lines) + newline, new UTF8Encoding(false));
        File.Move(tmp, Path, true);
    }
}
