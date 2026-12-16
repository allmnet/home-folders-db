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
        new MainWindow().Show();
    }
}
