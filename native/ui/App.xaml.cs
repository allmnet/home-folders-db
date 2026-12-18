using System.Threading;
using System.Windows;

namespace HomeCleanupUi;

public partial class App : System.Windows.Application
{
    // 트레이 UI 단일 인스턴스: 두 번째 실행은 기존 인스턴스에 창 열기 신호만 보낸다
    private const string MutexName = @"Local\home-cleanup-ui";
    private const string ShowEventName = @"Local\home-cleanup-ui-show";
    private Mutex? _instanceMutex;
    private EventWaitHandle? _showEvent;
    private RegisteredWaitHandle? _showWait;
    private MainWindow? _window;

    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        if (Cli.TryHandle(e.Args))
        {
            Shutdown();
            return;
        }
        _showEvent = new EventWaitHandle(false, EventResetMode.AutoReset, ShowEventName);
        _instanceMutex = new Mutex(true, MutexName, out bool createdNew);
        if (!createdNew)
        {
            // 이미 트레이에 상주 중 → 기존 인스턴스에 창 열기 신호를 보내고 종료
            _showEvent.Set();
            _showEvent.Dispose();
            _showEvent = null;
            _instanceMutex.Dispose();
            _instanceMutex = null;
            Shutdown();
            return;
        }
        _showWait = ThreadPool.RegisterWaitForSingleObject(_showEvent,
            (_, _) => Dispatcher.BeginInvoke(() => _window?.ShowMain()),
            null, Timeout.Infinite, executeOnlyOnce: false);

        // --tray: 창 없이 트레이 아이콘으로만 상주 (종료는 트레이 메뉴)
        bool trayOnly = e.Args.Contains("--tray");
        ShutdownMode = trayOnly ? ShutdownMode.OnExplicitShutdown : ShutdownMode.OnLastWindowClose;
        _window = new MainWindow();
        if (!trayOnly) _window.Show();
    }

    protected override void OnExit(ExitEventArgs e)
    {
        _showWait?.Unregister(null);
        _showEvent?.Dispose();
        if (_instanceMutex != null)
        {
            try { _instanceMutex.ReleaseMutex(); } catch { /* not owner */ }
            _instanceMutex.Dispose();
        }
        base.OnExit(e);
    }
}
