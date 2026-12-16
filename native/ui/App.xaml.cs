using System.Windows;

namespace HomeCleanupUi;

public partial class App : System.Windows.Application
{
    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        if (Cli.TryHandle(e.Args))
        {
            Shutdown();
            return;
        }
        // --tray: 창 없이 트레이 아이콘으로만 상주 (종료는 트레이 메뉴)
        bool trayOnly = e.Args.Contains("--tray");
        ShutdownMode = trayOnly ? ShutdownMode.OnExplicitShutdown : ShutdownMode.OnLastWindowClose;
        var window = new MainWindow();
        if (!trayOnly) window.Show();
    }
}
