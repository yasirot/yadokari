using System.Text.RegularExpressions;

namespace YdkLauncher;

public enum SettingKind { Bool, Text, File, Folder, Choice, Size, Multi }

/*
 * ydk.conf の 1 つのキー。説明は tools/dist/ydk.conf (見本) と internal/usage.md による。Default は書かないときの値で、
 * 画面でその値にしたら行を消す (既定のまま書かない)。Multi は番号付きのキー (key、key2…、Max 個まで) を 1 行に 1 つで
 */
public sealed record SettingDef(string Group, string Key, string Label, string Help, SettingKind Kind,
                                string Default = "", string[]? Choices = null, int Max = 1, bool Restart = true,
                                string? FileFilter = null)
{
    /* 書く前の確かめ。問題があれば理由 (です・ます) */
    public string? Validate(string v)
    {
        if (v.Length == 0)
            return null;
        switch (Kind)
        {
            case SettingKind.Size:
                var m = Regex.Match(v, @"^(\d+)\s*([MmGg])$");
                if (!m.Success)
                    return $"{Label} は 512M や 4G のように、数と M か G で書いてください。";
                long mb = long.Parse(m.Groups[1].Value) * (char.ToUpperInvariant(m.Groups[2].Value[0]) == 'G' ? 1024 : 1);
                if (mb < 128 || mb > 64 * 1024)
                    return $"{Label} は 128M から 64G のあいだにしてください。";
                return null;
            case SettingKind.Choice when Key == "gui-scale":
                if (v == "auto" || (int.TryParse(v, out int s) && s >= 100 && s <= 500))
                    return null;
                return "スケーリングは auto か、100 から 500 の数 (%) にしてください。";
        }
        return null;
    }
}

public static class Settings
{
    static readonly string[] Gui = { "", "win32-rail", "win32-gpu-rail", "rail", "apps" };
    static readonly string[] Desktop = { "", "xfce", "weston", "apps", "rail", "win32-rail", "win32-gpu-rail" };

    /*
     * 画面の言葉は、使う人がふつうに使うもの (サンドボックス、オーバーレイ、共有フォルダなど) にする。docs の用語
     * (閉じ込め、守り、上に重ねる層など) は持ち込まない。カードにはキー名も出す (MainWindow.Settings.cs)
     */
    public static readonly SettingDef[] All =
    {
        new("基本", "image", "イメージ", "ディストリの rootfs。ext4 のイメージ (.img、.vhdx) か、Windows のフォルダです。", SettingKind.File,
            FileFilter: "ディスクのイメージ (*.img;*.vhdx)|*.img;*.vhdx|すべてのファイル (*.*)|*.*"),
        new("基本", "log", "ログファイル", "ydkd のログの保存先。空ならイメージと同じ場所の .log です。", SettingKind.File,
            FileFilter: "ログ (*.log)|*.log|すべてのファイル (*.*)|*.*"),
        new("基本", "boot", "起動時のコマンド", "起動したときに root で実行します (例: service ssh start)。", SettingKind.Text),

        new("ネットワークと共有", "net", "NAT ネットワーク (eth0)",
            "eth0 を NAT (libslirp) でインターネットにつなぎます。Docker のコンテナや libvirt の VM が外へ出るのに必要です。ふつうのアプリの通信は、オフでも Windows のネットワークをそのまま使います。",
            SettingKind.Bool, "false"),
        new("ネットワークと共有", "share", "共有フォルダ",
            "Linux から見える Windows のフォルダ。1 行に 1 つ書くと、そのフォルダだけが見えます。末尾に :ro で読み取り専用、none で何も見せません。空ならすべてのドライブが見えます (WSL と同じ)。",
            SettingKind.Multi, Max: 16),
        new("ネットワークと共有", "automount", "自動マウントのオプション",
            "/mnt/c などのファイルの所有者とパーミッション (例: uid=1000,gid=1000,umask=022)。空なら uid=1000,gid=1000,umask=077 です。", SettingKind.Text),
        new("ネットワークと共有", "pipe", "名前付きパイプ",
            "1 行に 1 つ、名前=UNIX ソケット (例: docker_engine=/var/run/docker.sock)。Windows の \\\\.\\pipe\\名前 を Linux のソケットにつなぎます。",
            SettingKind.Multi, Max: 8),

        new("表示とオーディオ", "gui", "GUI モード",
            "Linux の GUI アプリを Windows のウィンドウに出す方式です。ふつうは win32-rail、win32-gpu-rail は描画を GPU で渡します。空なら GUI アプリのウィンドウを出しません。",
            SettingKind.Choice, Choices: Gui),
        new("表示とオーディオ", "gui-scale", "スケーリング", "GUI アプリの拡大率。auto はモニターごとの表示スケール、数字 (100〜500) はその % です。",
            SettingKind.Choice, "auto", new[] { "auto", "100", "125", "150", "175", "200" }),
        new("表示とオーディオ", "gui-frame", "Windows のウィンドウ枠",
            "Windows のタイトルバーと枠を付けるアプリ。app_id (末尾の * で前方一致)、ssd、+app_id (入れ子のコンポジタ。Hyprland なら +aquamarine)、none を , で並べます。空なら Waydroid です。", SettingKind.Text),
        new("表示とオーディオ", "gui-session", "デスクトップのセッション",
            "auto なら、Hyprland や startxfce4 などのセッションを ydk で起動したとき、ウィンドウ 1 枚の中で動かします (ydk-start-session)。win32-rail と win32-gpu-rail のときだけ効きます。",
            SettingKind.Choice, "auto", new[] { "auto", "off" }),
        new("表示とオーディオ", "audio", "オーディオ", "Linux の音を Windows の既定のスピーカーで鳴らします。", SettingKind.Bool, "true"),
        new("表示とオーディオ", "gpu", "GPU", "WSL と同じく、Windows の GPU ドライバー (libdxcore、CUDA など) を /usr/lib/wsl から使えるようにします。", SettingKind.Bool, "true"),
        new("表示とオーディオ", "native_gpu", "ネイティブ GPU (試験的)",
            "Linux のアプリに Windows の d3d12.dll を直接使わせます (Waydroid の GPU 描画)。サンドボックスの制限がゆるくなります。GPU がオンのときだけ効きます。", SettingKind.Bool, "false"),

        new("仮想化", "kvm", "KVM (試験的)",
            "QEMU や libvirt の仮想マシンを、Windows ハイパーバイザー プラットフォームで動かします (/dev/kvm)。Windows の機能を有効にし、使うユーザーを kvm グループに入れてください。サンドボックスの制限がゆるくなります。",
            SettingKind.Bool, "false"),

        new("メモリ", "memory-min", "メモリ (最小)", "起動時に確保するメモリ (128M〜64G)。空なら 256M です。", SettingKind.Size),
        new("メモリ", "memory-max", "メモリ (最大)", "足りなくなると 64MB ずつここまで増やします (128M〜64G)。空なら 4G か RAM の半分の小さいほうです。", SettingKind.Size),
        new("メモリ", "memory-return", "未使用メモリの返却 (試験的)", "Linux 側で使っていないメモリを Windows に返します。", SettingKind.Bool, "false"),
        new("メモリ", "fork-share", "fork のメモリの共有 (試験的)", "fork した子とメモリを共有して、Windows のコミットを減らします (Waydroid など)。自分でスタックを作るプログラム (コルーチンなど) が落ちることがあります。", SettingKind.Bool, "false"),
        new("メモリ", "file-cache", "ファイルキャッシュ (試験的)",
            "ライブラリや APK などの読み取り専用のファイルを、このフォルダにキャッシュしてメモリを節約します。自分だけがアクセスできるフォルダにしてください。", SettingKind.Folder),

        new("ディスク", "disk", "追加ディスク", "1 行に 1 つ、イメージ:マウント先 (末尾に :ro で読み取り専用。例: D:\\x\\tools.img:/opt/tools:ro)。",
            SettingKind.Multi, Max: 8),
        new("ディスク", "upper", "オーバーレイ",
            "/ に OverlayFS で重ねる書き込み用のディスク (ydk --new-disk で作ったもの)。イメージは読み取り専用になり、変更はすべてこちらに入ります。ydk --reset-upper で元に戻せます。",
            SettingKind.File, FileFilter: "ディスクのイメージ (*.img;*.vhdx)|*.img;*.vhdx|すべてのファイル (*.*)|*.*"),
        new("ディスク", "upper-direct", "オーバーレイを通さないパス", "空白で区切ります (例: /var/lib/docker)。Docker や Podman のデータの置き場を書きます。", SettingKind.Text),

        new("セキュリティ", "sandbox", "サンドボックス",
            "Linux のプロセスを AppContainer で隔離します。オフにすると、Linux のどのプロセスも Windows のユーザーと同じ権限で動きます。", SettingKind.Bool, "true"),
        new("セキュリティ", "split", "ydkd の分割", "ydkd を 2 つに分け、カーネル側もサンドボックスに入れます。Windows のファイルの操作が少し遅くなります。", SettingKind.Bool, "false"),
        new("セキュリティ", "system", "システムディストリ", "オーディオや Weston が入った system.img。空なら ydkd.exe と同じフォルダのもの、false で使いません。",
            SettingKind.File, FileFilter: "system.img|*.img|すべてのファイル (*.*)|*.*"),
        new("セキュリティ", "env", "環境変数", "1 行に 1 つ、名前=値。ydk で実行するコマンドに追加します。", SettingKind.Multi, Max: 8),

        new("デスクトップ", "desktop", "デスクトップの種類", "「デスクトップ」ボタン (ydk --desktop) で開く種類です。空なら xfce です。",
            SettingKind.Choice, Choices: Desktop, Restart: false),
        new("デスクトップ", "desktop-size", "ウィンドウサイズ", "xfce と weston のウィンドウの大きさ (例: 1600x900)。", SettingKind.Text, Restart: false),
        new("デスクトップ", "desktop-user", "ユーザー", "デスクトップを実行するユーザーです。", SettingKind.Text, Restart: false),
    };
}
