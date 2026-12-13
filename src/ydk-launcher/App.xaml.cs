using System.Windows;

namespace YdkLauncher;

/*
 * 引数 (試すとき用):
 *   --screenshot ファイル.png   窓を描いて PNG にして終わる
 *   --theme Light|Dark          テーマを決める (既定は Windows に従う)
 *   --select 名前               はじめに選ぶディストリ
 */
public partial class App : Application
{
    public static string? ScreenshotPath { get; private set; }
    public static string? SelectName { get; private set; }

    protected override void OnStartup(StartupEventArgs e)
    {
        for (int i = 0; i < e.Args.Length; i++)
        {
            string a = e.Args[i];
            string? next = i + 1 < e.Args.Length ? e.Args[i + 1] : null;
            if (a == "--screenshot" && next != null)
            {
                ScreenshotPath = next;
                /* 画面がロックされていると GPU の描画が止まり、RenderTargetBitmap も空になる */
                System.Windows.Media.RenderOptions.ProcessRenderMode = System.Windows.Interop.RenderMode.SoftwareOnly;
                i++;
            }
            else if (a == "--select" && next != null) { SelectName = next; i++; }
            else if (a == "--theme" && next != null)
            {
                ThemeMode = next.Equals("Dark", StringComparison.OrdinalIgnoreCase) ? ThemeMode.Dark
                          : next.Equals("Light", StringComparison.OrdinalIgnoreCase) ? ThemeMode.Light
                          : ThemeMode.System;
                i++;
            }
        }
        base.OnStartup(e);
        new MainWindow().Show();
    }
}
