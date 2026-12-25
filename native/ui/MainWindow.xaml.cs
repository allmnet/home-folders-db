using Microsoft.Data.Sqlite;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Threading;

namespace HomeCleanupUi;

public class FolderItem : INotifyPropertyChanged
{
    private bool _isExpanded;
    public event PropertyChangedEventHandler? PropertyChanged;
    private void Raise(string name) => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));

    public long Id { get; init; }
    public string Path { get; init; } = "";
    public string Name { get; init; } = "";
    public string RootType { get; init; } = "";
    public string ParentPath { get; init; } = "";
    public long SizeBytes { get; init; }
    public string? BestProgram { get; init; }
    public long? BestConfidence { get; init; }
    public string? LastUsedAt { get; set; }
    public string? FirstUsedAt { get; set; }
    public long? Hits { get; set; }
    public string? NewestMtime { get; init; }
    public string FolderKind { get; init; } = "";
    public string CleanupAction { get; init; } = "";
    public bool InUseNow { get; init; }
    public string? InUseBy { get; init; }
    public string? OrphanTier { get; init; }
    public string? OrphanReasons { get; init; }
    public bool HasDetailUsage { get; set; } // last_seen_at (detail 기록)이 있는가

    // 트리 표시용 (LoadData 에서 채운다)
    public List<FolderItem> Children { get; } = new();
    public int Depth { get; set; }
    public string SubtreeRootName { get; set; } = "";
    public string SubtreeRootPath { get; set; } = "";
    public bool HasChildren => Children.Count > 0;
    public bool IsExpanded
    {
        get => _isExpanded;
        set
        {
            if (_isExpanded == value) return;
            _isExpanded = value;
            Raise(nameof(IsExpanded));
            Raise(nameof(ExpandGlyph));
        }
    }
    public string ExpandGlyph => IsExpanded ? "▾" : "▸";
    public Visibility ToggleVisibility => HasChildren ? Visibility.Visible : Visibility.Hidden;
    public Thickness IndentMargin => new(Depth * 14, 0, 0, 0);
    public FontWeight NameFontWeight => HasChildren ? FontWeights.SemiBold : FontWeights.Normal;

    public string SizeHuman => Human(SizeBytes);

    private static readonly string HomeDir =
        Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);

    // C:\Users\Han\... 반복을 줄이고 루트 라벨을 붙인다: [Local] AppData\Local\Google
    public string DisplayPath
    {
        get
        {
            string p = Path;
            // 추적 subtree(예: copilot) 하위는 루트 기준 상대 경로로 보여준다
            if (RootType == "subtree" && SubtreeRootPath.Length > 0 &&
                p.StartsWith(SubtreeRootPath + "\\", StringComparison.OrdinalIgnoreCase))
                return LanguageManager.Format("SubtreeUnder", SubtreeRootName) + p.Substring(SubtreeRootPath.Length + 1);
            string label = RootType switch
            {
                "appdata_local" => "[Local] ",
                "appdata_roaming" => "[Roaming] ",
                "appdata_locallow" => "[LocalLow] ",
                "home" or "home_subdir" or "home_dot_subdir" => "[Home] ",
                "subtree" => LanguageManager.Get("LabelSubtree"),
                "subtree_root" => LanguageManager.Get("LabelSubtreeTree"),
                _ => "",
            };
            if (p.StartsWith(HomeDir, StringComparison.OrdinalIgnoreCase))
                p = "%USERPROFILE%" + p.Substring(HomeDir.Length);
            return label + p;
        }
    }

    // 트리에서는 들여쓰기로 부모-자식을 구분하므로 이름만 보여준다.
    // (부모 행이 없는 최상위 home_subdir/home_dot_subdir 만 부모 폴더명을 함께 표시)
    public string DisplayName
    {
        get
        {
            if (Depth > 0 || RootType is not ("home_subdir" or "home_dot_subdir")) return Name;
            var parts = Path.Split('\\', StringSplitOptions.RemoveEmptyEntries);
            return parts.Length >= 2 ? $"{parts[^2]}\\{parts[^1]}" : Name;
        }
    }

    public string InUseLabel => InUseNow ? LanguageManager.Get("InUseDot") : "";

    private static string Relative(DateTime t)
    {
        var age = DateTime.Now.Date - t.Date;
        return age.Days <= 0 ? LanguageManager.Get("Today") : age.Days == 1 ? LanguageManager.Get("Yesterday")
            : age.Days < 30 ? LanguageManager.Format("DaysAgo", age.Days)
            : age.Days < 365 ? LanguageManager.Format("MonthsAgo", age.Days / 30)
            : LanguageManager.Format("YearsAgo", age.Days / 365);
    }

    private static DateTime? Parse(string? s) =>
        DateTime.TryParse(s, out var t) ? t : null;

    // 프로세스가 실제로 사용한 기록만 표시한다. 없으면 수정시각으로 대체하지 않는다.
    // LastUsedAt 은 COALESCE(last_seen_at, first_seen_at): detail 기록이 없으면 최초 관찰 시각을 쓴다.
    public string LastActivity
    {
        get
        {
            if (Parse(LastUsedAt) is not { } t) return LanguageManager.Get("NoObservation");
            string recent = HasDetailUsage && DateTime.Now - t < TimeSpan.FromHours(1) ? " ●" : "";
            string origin = HasDetailUsage ? "" : LanguageManager.Get("FirstObservedOnly");
            return $"{t:yyyy-MM-dd} ({Relative(t)}){origin}" + recent;
        }
    }

    // 폴더 안 최신 파일의 수정시각 (사용 기록과는 별개)
    public string ModifiedText
    {
        get
        {
            if (Parse(NewestMtime) is not { } t) return "-";
            return $"{t:yyyy-MM-dd} ({Relative(t)})";
        }
    }

    // 필터("미사용") 판정용 시각: 관찰 기록이 있으면 그것, 없으면 수정시각
    public DateTime? FilterTime => Parse(LastUsedAt) ?? Parse(NewestMtime);

    public static string Human(long n)
    {
        string[] units = { "B", "KB", "MB", "GB", "TB" };
        double v = n;
        int i = 0;
        while (v >= 1024 && i < units.Length - 1) { v /= 1024; i++; }
        return i == 0 ? $"{n} B" : $"{v:0.0} {units[i]}";
    }
}

public partial class MainWindow : Window
{
    private static readonly string Home =
        Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);

    private static string L(string key) => LanguageManager.Get(key);
    private static string LF(string key, params object[] args) => LanguageManager.Format(key, args);

    private readonly ObservableCollection<FolderItem> _view = new();
    private List<FolderItem> _all = new();
    private readonly List<FolderItem> _roots = new();
    private readonly Dictionary<string, bool> _expandState = new(StringComparer.OrdinalIgnoreCase); // 사용자가 펼침/접기 한 상태
    private readonly DispatcherTimer _searchDebounce = new() { Interval = TimeSpan.FromMilliseconds(200) };
    private readonly DispatcherTimer _scanRequestTimer = new() { Interval = TimeSpan.FromMinutes(1) };
    private bool _scanning;
    private bool _deleting;
    private bool _settingLanguage;
    private long _totalDedupBytes; // 전체 합계(부모 안에 포함된 자식 폴더 크기는 제외)
    private string _dbPath = "";
    private bool _ready; // XAML 초기화 중 이벤트가 먼저 오는 것을 막는다
    private System.Windows.Forms.NotifyIcon? _tray;
    private System.Drawing.Icon? _trayIcon;
    private System.Windows.Forms.ToolStripMenuItem? _collectorItem;
    private bool _reallyExit;
    private bool _svcInitial;
    private bool _mcpInitial;

    public MainWindow()
    {
        var cfg = AppConfig.Load();
        LanguageManager.Instance.SetLanguage(cfg.UiLanguage);
        InitializeComponent();
        _dbPath = File.Exists(cfg.DbPath) ? cfg.DbPath : FindDb();
        // 지난번 필터 상태 복원 (_ready 전이라 이벤트는 무시됨)
        TbDays.Text = cfg.FilterDays.ToString();
        TbMinMb.Text = cfg.FilterMinMb.ToString();
        CbStale.IsChecked = cfg.FilterStale;
        CbOrphanOnly.IsChecked = cfg.FilterOrphanOnly;
        CbExcludeInUse.IsChecked = cfg.FilterExcludeInUse;
        TbSearch.Text = cfg.FilterSearch;
        _searchDebounce.Tick += (_, _) => { _searchDebounce.Stop(); ApplyFilters(); };
        _scanRequestTimer.Tick += (_, _) => { UpdateScanRequestBadge(); RefreshServiceUi(); };
        _scanRequestTimer.Start();
        Grid.ItemsSource = _view;
        _ready = true;
        LoadData();
        TbDetails.Text = L("DetailsHint");
        UpdateScanRequestBadge();
        RefreshServiceUi();
        InitTray();
        EnsureCollectorRunning();
        if (_all.Count == 0) _ = RunScanAsync();
    }

    // 언어 변경: 즉시 적용하고 설정에 저장한 뒤 동적 문구를 다시 그린다
    private void CbLanguage_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!_ready || _settingLanguage || CbLanguage == null) return;
        string lang = (CbLanguage.SelectedItem as ComboBoxItem)?.Tag as string ?? "en";
        if (lang == LanguageManager.Instance.Current) return;
        LanguageManager.Instance.SetLanguage(lang);
        var cfg = AppConfig.Load();
        cfg.UiLanguage = lang;
        cfg.Save();
        _tray?.Dispose();
        _tray = null;
        _trayIcon?.Dispose();
        _trayIcon = null;
        InitTray();
        UpdateScanRequestBadge();
        LoadData();
        TbDetails.Text = L("DetailsHint");
        RefreshServiceUi();
    }

    // UI가 시작되면 수집기를 자동으로 시작한다.
    // 서비스가 설치돼 있으면 서비스가 담당하므로 아무것도 하지 않고,
    // 뮤텍스 덕분에 이미 떠 있는 수집기와 겹칠 일도 없다.
    private void EnsureCollectorRunning()
    {
        if (AppEnvironment.IsPackaged)
        {
            TbStatus.Text += L("StoreVersionNote");
            return;
        }
        try
        {
            if (ServiceControl.Exists())
            {
                TbStatus.Text += ServiceControl.IsRunning()
                    ? L("ServiceCollecting")
                    : L("ServiceInstalledStopped");
                UpdateCollectorMenu();
                return;
            }
            if (Process.GetProcessesByName("home-usage").Length > 0)
            {
                TbStatus.Text += L("CollectorRunning");
                return;
            }
            string exe = AppConfig.FindCollectorExe();
            if (exe.Length == 0)
            {
                TbStatus.Text += L("CollectorNotFound");
                return;
            }
            var started = Process.Start(new ProcessStartInfo(exe, $"--hide --db \"{_dbPath}\"")
            {
                UseShellExecute = false,
            });
            TbStatus.Text += started != null ? L("CollectorAutoStarted") : L("CollectorStartFailed");
            UpdateCollectorMenu();
        }
        catch (Exception ex)
        {
            TbStatus.Text += LF("CollectorAutoStartFailed", ex.Message);
        }
    }

    // ------------------------------------------------------------------ 트레이 아이콘 + 메뉴
    private void InitTray()
    {
        _trayIcon = LoadAppIcon();
        _tray = new System.Windows.Forms.NotifyIcon
        {
            Text = "Home Cleanup",
            Icon = _trayIcon,
            Visible = true,
        };
        var menu = new System.Windows.Forms.ContextMenuStrip();
        var open = new System.Windows.Forms.ToolStripMenuItem(L("TrayOpenList"), null, (_, _) => ShowMain());
        var deleted = new System.Windows.Forms.ToolStripMenuItem(L("TrayDeletedList"), null, (_, _) => OpenDeletedWindow());
        _collectorItem = new System.Windows.Forms.ToolStripMenuItem(L("TrayStartCollector"), null, (_, _) => ToggleCollector());
        var exit = new System.Windows.Forms.ToolStripMenuItem(L("TrayExit"), null, (_, _) => ExitApp());
        menu.Items.AddRange(new System.Windows.Forms.ToolStripItem[]
        {
            open, deleted,
            new System.Windows.Forms.ToolStripSeparator(),
            _collectorItem,
            new System.Windows.Forms.ToolStripSeparator(),
            exit,
        });
        menu.Opening += (_, _) => UpdateCollectorMenu(); // 열 때마다 현재 상태로 갱신
        _tray.ContextMenuStrip = menu;
        _tray.DoubleClick += (_, _) => ShowMain();
        UpdateCollectorMenu();
    }

    // 앱 아이콘(app.ico, 포함 리소스)을 트레이/창 아이콘과 동일하게 사용한다
    private static System.Drawing.Icon LoadAppIcon()
    {
        try
        {
            var res = System.Windows.Application.GetResourceStream(new Uri("pack://application:,,,/app.ico"));
            if (res != null)
                using (var s = res.Stream)
                using (var tmp = new System.Drawing.Icon(s, new System.Drawing.Size(32, 32)))
                    return (System.Drawing.Icon)tmp.Clone();
        }
        catch
        {
            // 리소스가 없으면 기본 아이콘으로 폴백
        }
        return System.Drawing.SystemIcons.Application;
    }

    private void UpdateCollectorMenu()
    {
        if (_collectorItem == null) return;
        if (ServiceControl.Exists())
            _collectorItem.Text = ServiceControl.IsRunning() ? L("TrayStopService") : L("TrayStartService");
        else
            _collectorItem.Text = Process.GetProcessesByName("home-usage").Length > 0 ? L("CollectorStop") : L("CollectorStart");
        RefreshServiceUi();
    }

    // 설정 패널의 서비스 상태/버튼 활성화 갱신
    private void RefreshServiceUi()
    {
        if (TbServiceState == null) return;
        bool installed = ServiceControl.Exists();
        bool running = installed && ServiceControl.IsRunning();
        TbServiceState.Text = installed ? (running ? L("SvcRunning") : L("SvcStopped")) : L("SvcNotInstalled");
        if (TbMainServiceState != null)
        {
            TbMainServiceState.Text = (running ? "● " : "○ ") +
                (installed ? (running ? L("SvcRunning") : L("SvcStopped")) : L("SvcNotInstalled"));
            TbMainServiceState.Foreground = new System.Windows.Media.SolidColorBrush(
                running ? System.Windows.Media.Color.FromRgb(0x1B, 0x7A, 0x2E)
                        : System.Windows.Media.Color.FromRgb(0x77, 0x77, 0x77));
        }
        if (BtnSvcStart != null) BtnSvcStart.IsEnabled = installed && !running;
        if (BtnSvcStop != null) BtnSvcStop.IsEnabled = installed && running;
    }

    private void SvcStart_Click(object sender, RoutedEventArgs e) => ServiceStartStop(start: true);
    private void SvcStop_Click(object sender, RoutedEventArgs e) => ServiceStartStop(start: false);

    private void SvcRefresh_Click(object sender, RoutedEventArgs e)
    {
        RefreshServiceUi();
        UpdateCollectorMenu();
        TbSettingsStatus.Text = LF("SvcStateUpdated", ServiceControl.StateText());
    }

    private async void ServiceStartStop(bool start)
    {
        try
        {
            ServiceControl.StartStop(start);
            // 서비스를 시작하면 트레이 자동 시작도 함께 등록해 로그온 시 트레이가 보이게 한다
            if (start && !AppEnvironment.IsPackaged) AppConfig.SetUiAutostart(true);
            TbSettingsStatus.Text = start ? L("SvcStartRequested") : L("SvcStopRequested");
            // 승격된 PowerShell이 실제로 적용할 때까지 상태 변화를 기다렸다가 표시를 갱신한다
            // (UAC 승인에 시간이 걸릴 수 있어 최대 60초 대기)
            for (int i = 0; i < 120; i++)
            {
                await Task.Delay(500);
                if (ServiceControl.IsRunning() == start) break;
            }
            RefreshServiceUi();
            UpdateCollectorMenu();
            TbSettingsStatus.Text = LF("SvcStateLine", ServiceControl.StateText());
        }
        catch (Exception ex)
        {
            // UAC 취소(1223) 등 실패 사유를 상태 라벨에도 남긴다 (설정 패널 하단 문구는 묻히기 쉬움)
            if (TbServiceState != null)
                TbServiceState.Text = LF("SvcSwitchFailedFmt", ServiceControl.StateText(), ex.Message);
            TbSettingsStatus.Text = LF("SvcToggleFailed", ex.Message);
        }
    }

    private void ToggleCollector()
    {
        try
        {
            if (ServiceControl.Exists())
            {
                // 서비스 모드 하나로 통일: 시작/중지도 서비스를 통해서만 한다
                ServiceStartStop(!ServiceControl.IsRunning());
                return;
            }
            else
            {
                var procs = Process.GetProcessesByName("home-usage");
                if (procs.Length > 0)
                {
                    foreach (var p in procs) p.Kill();
                }
                else
                {
                    string exe = AppConfig.FindCollectorExe();
                    if (exe.Length == 0) { TbStatus.Text = L("CollectorExeNotFound"); return; }
                    Process.Start(new ProcessStartInfo(exe, $"--hide --db \"{_dbPath}\"") { UseShellExecute = false });
                }
            }
        }
        catch (Exception ex) { TbStatus.Text = LF("CollectorToggleFailed", ex.Message); }
        UpdateCollectorMenu();
    }

    public void ShowMain()
    {
        Show();
        WindowState = WindowState.Normal;
        Activate();
        RefreshServiceUi();
    }

    private void OpenDeletedWindow() => new DeletedWindow(_dbPath).Show();

    private void ExitApp()
    {
        _reallyExit = true;
        _tray?.Dispose();
        _tray = null;
        _trayIcon?.Dispose();
        _trayIcon = null;
        System.Windows.Application.Current.Shutdown();
    }

    protected override void OnClosing(System.ComponentModel.CancelEventArgs e)
    {
        try
        {
            var cfg = AppConfig.Load();
            cfg.FilterDays = int.TryParse(TbDays.Text, out int d) ? d : cfg.FilterDays;
            cfg.FilterMinMb = int.TryParse(TbMinMb.Text, out int m) ? m : cfg.FilterMinMb;
            cfg.FilterStale = CbStale.IsChecked == true;
            cfg.FilterOrphanOnly = CbOrphanOnly.IsChecked == true;
            cfg.FilterExcludeInUse = CbExcludeInUse.IsChecked == true;
            cfg.FilterSearch = TbSearch.Text;
            cfg.Save();
        }
        catch
        {
            // 설정 저장 실패가 종료를 막지 않는다
        }
        if (!_reallyExit)
        {
            // 창 닫기 = 트레이로 최소화 (종료는 트레이 메뉴 '종료')
            e.Cancel = true;
            Hide();
            return;
        }
        _tray?.Dispose();
        _tray = null;
        _trayIcon?.Dispose();
        _trayIcon = null;
        base.OnClosing(e);
    }

    private void Grid_KeyDown(object sender, System.Windows.Input.KeyEventArgs e)
    {
        if (e.Key == System.Windows.Input.Key.Delete)
        {
            DeleteSelected_Click(sender, e);
            e.Handled = true;
        }
    }

    // ------------------------------------------------------------------ 설정 패널
    private void ToggleSettings_Click(object sender, RoutedEventArgs e)
    {
        SettingsPanel.Visibility = SettingsPanel.Visibility == Visibility.Visible ? Visibility.Collapsed : Visibility.Visible;
        if (SettingsPanel.Visibility == Visibility.Visible) LoadSettingsUi();
    }

    private string BuildMcpSnippet()
    {
        string exe = McpConfig.FindHomeDbExe();
        if (string.IsNullOrWhiteSpace(exe)) exe = @"C:\path\to\home-db.exe";
        string db = _dbPath;
        if (string.IsNullOrWhiteSpace(db)) db = @"C:\path\to\home_folders.db";
        bool enabled = CbMcp?.IsChecked == true;
        return "{\n  \"mcp\": {\n    \"home-db\": {\n      \"type\": \"local\",\n"
            + "      \"command\": [\n"
            + "        \"" + Jsonc.Escape(exe) + "\",\n"
            + "        \"mcp\",\n"
            + "        \"--db\",\n"
            + "        \"" + Jsonc.Escape(db) + "\"\n"
            + "      ],\n"
            + "      \"enabled\": " + (enabled ? "true" : "false") + "\n"
            + "    }\n  }\n}";
    }

    private void RefreshMcpSnippet()
    {
        if (TbMcpSnippet != null) TbMcpSnippet.Text = BuildMcpSnippet();
    }

    private void McpToggle_Changed(object sender, RoutedEventArgs e) => RefreshMcpSnippet();

    private void CopyMcpSnippet_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            RefreshMcpSnippet();
            System.Windows.Clipboard.SetText(TbMcpSnippet.Text);
            TbSettingsStatus.Text = L("Copied");
        }
        catch (Exception ex)
        {
            TbSettingsStatus.Text = LF("CopyFailed", ex.Message);
        }
    }

    private void LoadSettingsUi()
    {
        var cfg = AppConfig.Load();
        LbExcludes.Items.Clear();
        foreach (var ex in cfg.Excludes) LbExcludes.Items.Add(ex);
        CbUsageDetail.IsChecked = cfg.UsageDetail;
        CbSubtree.IsChecked = cfg.SubtreeEnabled;
        CbTrackFiles.IsChecked = cfg.TrackFiles;
        CbTrackAllFiles.IsChecked = cfg.TrackAllFiles;
        _settingLanguage = true;
        for (int i = 0; i < CbLanguage.Items.Count; i++)
        {
            if ((CbLanguage.Items[i] as ComboBoxItem)?.Tag as string == cfg.UiLanguage)
            {
                CbLanguage.SelectedIndex = i;
                break;
            }
        }
        _settingLanguage = false;
        CbService.IsChecked = _svcInitial = ServiceControl.Exists();
        RefreshServiceUi();
        CbMcp.IsChecked = _mcpInitial = McpConfig.IsEnabled();
        string exe = AppConfig.FindCollectorExe();
        TbCollectorExe.Text = exe.Length > 0 ? exe : "";
        bool packaged = AppEnvironment.IsPackaged;
        CbService.IsEnabled = !packaged;
        BtnSvcStart.IsEnabled = !packaged;
        BtnSvcStop.IsEnabled = !packaged;
        CbMcp.IsEnabled = !packaged;
        TbSettingsStatus.Text = LF("ConfigFileLine", AppConfig.ConfigPath) +
            (packaged ? L("StoreSettingsNote") : "");
        RefreshMcpSnippet();
    }

    private void AddExclude_Click(object sender, RoutedEventArgs e)
    {
        string val = TbNewExclude.Text.Trim();
        if (val.Length == 0) return;
        foreach (var item in LbExcludes.Items)
            if (string.Equals(item?.ToString(), val, StringComparison.OrdinalIgnoreCase)) { TbNewExclude.Clear(); return; }
        LbExcludes.Items.Add(val);
        TbNewExclude.Clear();
    }

    private void RemoveExclude_Click(object sender, RoutedEventArgs e)
    {
        if (LbExcludes.SelectedItem is string sel) LbExcludes.Items.Remove(sel);
    }

    private void BrowseCollector_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new Microsoft.Win32.OpenFileDialog { Filter = "home-usage.exe|home-usage.exe|exe (*.exe)|*.exe" };
        if (dlg.ShowDialog() == true) TbCollectorExe.Text = dlg.FileName;
    }

    private void SaveSettings_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            var cfg = AppConfig.Load();
            bool oldSubtree = cfg.SubtreeEnabled, oldTrackFiles = cfg.TrackFiles;
            cfg.DbPath = _dbPath;
            cfg.UsageDetail = CbUsageDetail.IsChecked == true;
            cfg.SubtreeEnabled = CbSubtree.IsChecked == true;
            cfg.TrackFiles = CbTrackFiles.IsChecked == true;
            cfg.TrackAllFiles = CbTrackAllFiles.IsChecked == true;
            if ((CbLanguage.SelectedItem as ComboBoxItem)?.Tag is string langTag)
                cfg.UiLanguage = LanguageManager.Normalize(langTag);
            cfg.Excludes.Clear();
            foreach (var item in LbExcludes.Items) cfg.Excludes.Add(item?.ToString() ?? "");
            cfg.Save();
            bool packaged = AppEnvironment.IsPackaged;
            string exe = TbCollectorExe.Text.Trim();
            // 실행 방식 통일: 레거시 수집기 로그온 자동시작(HKCU Run\home-usage)은 정리만 한다
            if (!packaged) AppConfig.ClearLegacyAutostart();
            bool trayOn = CbService.IsChecked == true;
            bool turnedOn = trayOn && CbService.IsChecked != _svcInitial;
            if (!packaged) AppConfig.SetUiAutostart(trayOn);
            string status = LF("SavedStatus", cfg.Excludes.Count,
                               cfg.SubtreeEnabled ? L("OnWord") : L("OffWord"),
                               cfg.TrackFiles ? L("OnWord") : L("OffWord"));
            if (turnedOn) status += L("ServiceAutoRegistered");
            if (oldSubtree != cfg.SubtreeEnabled || oldTrackFiles != cfg.TrackFiles)
                status += L("ApplyAfterRestart");

            // MCP 활성화 토글: 켜면 OpenCode 설정에 등록되어 바로 사용 가능
            if (!packaged && CbMcp.IsChecked != _mcpInitial)
            {
                status += " · " + McpConfig.SetEnabled(CbMcp.IsChecked == true, McpConfig.FindHomeDbExe(), cfg.DbPath);
                _mcpInitial = CbMcp.IsChecked == true;
            }
            // 서비스 설치/제거: UAC 승인 창이 뜬다
            if (!packaged && CbService.IsChecked != _svcInitial)
            {
                if (exe.Length == 0) status += L("ServiceChangeFailedExe");
                else
                {
                    ServiceControl.SetInstalled(CbService.IsChecked == true, exe, cfg.DbPath);
                    status += L("ServiceChangeRequested");
                    _svcInitial = CbService.IsChecked == true;
                    if (CbService.IsChecked == true)
                        status += L("TrayAlsoRegistered");
                }
            }
            TbSettingsStatus.Text = status;
        }
        catch (Exception ex)
        {
            TbSettingsStatus.Text = LF("SaveFailed", ex.Message);
        }
    }

    private static string FindDb()
    {
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (int i = 0; i < 8 && dir != null; i++, dir = dir.Parent)
        {
            string candidate = System.IO.Path.Combine(dir.FullName, "data", "home_folders.db");
            if (File.Exists(candidate)) return candidate;
        }
        return System.IO.Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "home-folders-db", "home_folders.db");
    }

    private SqliteConnection OpenDb() =>
        new SqliteConnection($"Data Source={_dbPath};Mode=ReadWrite;");

    private static void EnsureTables(SqliteConnection conn)
    {
        using var cmd = conn.CreateCommand();
        cmd.CommandText = "CREATE TABLE IF NOT EXISTS recycled_items (" +
                          " id INTEGER PRIMARY KEY, path TEXT NOT NULL, size_bytes INTEGER," +
                          " recycled_at TEXT NOT NULL, folder_id INTEGER)";
        cmd.ExecuteNonQuery();
    }

    private void LoadData()
    {
        _all = new List<FolderItem>();
        _roots.Clear();
        if (!File.Exists(_dbPath))
        {
            TbStatus.Text = L("NoDbFile");
            ApplyFilters();
            return;
        }
        using var conn = OpenDb();
        conn.Open();
        EnsureTables(conn);
        using var cmd = conn.CreateCommand();
        cmd.CommandText = """
            SELECT f.id, f.path, f.name, f.root_type, f.size_bytes, f.newest_mtime,
                   f.folder_kind, f.cleanup_action, f.in_use_now, f.in_use_by,
                   (SELECT p.name FROM folder_programs fp JOIN programs p ON p.id = fp.program_id
                     WHERE fp.folder_id = f.id ORDER BY fp.confidence DESC LIMIT 1) AS best_program,
                   (SELECT fp.confidence FROM folder_programs fp
                     WHERE fp.folder_id = f.id ORDER BY fp.confidence DESC LIMIT 1) AS best_confidence,
                   (SELECT max(COALESCE(u.last_seen_at, u.first_seen_at)) FROM program_folder_usage u WHERE u.folder_id = f.id) AS last_used_at,
                   (SELECT min(u.first_seen_at) FROM program_folder_usage u WHERE u.folder_id = f.id) AS first_used_at,
                   (SELECT sum(u.hits) FROM program_folder_usage u WHERE u.folder_id = f.id) AS hits,
                   fl.orphan_tier, fl.reasons_kr,
                   (SELECT max(u.last_seen_at) FROM program_folder_usage u WHERE u.folder_id = f.id) AS last_detail_at,
                   f.parent_path
            FROM folders f
            LEFT JOIN folder_flags fl ON fl.folder_id = f.id
            WHERE f.is_present = 1
            ORDER BY f.size_bytes DESC
            """;
        using var reader = cmd.ExecuteReader();
        while (reader.Read())
        {
            _all.Add(new FolderItem
            {
                Id = reader.GetInt64(0),
                Path = reader.GetString(1),
                Name = reader.GetString(2),
                RootType = reader.GetString(3),
                SizeBytes = reader.GetInt64(4),
                NewestMtime = reader.IsDBNull(5) ? null : reader.GetString(5),
                FolderKind = reader.IsDBNull(6) ? "" : reader.GetString(6),
                CleanupAction = reader.IsDBNull(7) ? "" : reader.GetString(7),
                InUseNow = !reader.IsDBNull(8) && reader.GetInt64(8) != 0,
                InUseBy = reader.IsDBNull(9) ? null : reader.GetString(9),
                BestProgram = reader.IsDBNull(10) ? null : reader.GetString(10),
                BestConfidence = reader.IsDBNull(11) ? null : reader.GetInt64(11),
                LastUsedAt = reader.IsDBNull(12) ? null : reader.GetString(12),
                FirstUsedAt = reader.IsDBNull(13) ? null : reader.GetString(13),
                Hits = reader.IsDBNull(14) ? null : reader.GetInt64(14),
                OrphanTier = reader.IsDBNull(15) ? null : reader.GetString(15),
                OrphanReasons = reader.IsDBNull(16) ? null : reader.GetString(16),
                HasDetailUsage = !reader.IsDBNull(17) && reader.GetString(17).Length > 0,
                ParentPath = reader.IsDBNull(18) ? "" : reader.GetString(18),
            });
        }
        reader.Close();

        BuildTree();
        AggregateUsageRollup(conn);

        // 전체 합계는 최상위 행만 더해 중복을 없앤다 (경로 길이순 + 부모 경로 해시 조회)
        long dedup = 0;
        var tops = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var it in _all.OrderBy(i => i.Path.Length))
        {
            string p = it.Path.TrimEnd('\\');
            if (tops.Contains(p)) continue;
            bool covered = false;
            for (int idx = p.LastIndexOf('\\'); idx > 0; idx = p.LastIndexOf('\\', idx - 1))
            {
                if (tops.Contains(p.Substring(0, idx))) { covered = true; break; }
            }
            if (covered) continue;
            tops.Add(p);
            dedup += it.SizeBytes;
        }
        _totalDedupBytes = dedup;
        ApplyFilters();

        // 필터/트리 상태와 무관하게 전체 로드 결과를 남길 수 있도록 개수는 상태줄에 포함된다
        if (_all.Count == 0) TbStatus.Text = L("NoFoldersToShow");
    }

    // parent_path 로 폴더 행을 트리로 잇는다 (copilot 과 그 하위 폴더, home 하위 디렉터리 등)
    // 표시용 사용 기록 합산: 폴더 기록이 없는 폴더는 그 폴더의 파일-사용 기록으로 대체하고,
    // 이후 트리 아래에서 위로 자식 폴더 기록을 부모에 합산한다.
    // (수집기는 가장 가까운 기존 폴더 ID에 귀속하므로, 자식 폴더 행이 생기기 전의 접근은
    //  부모 기록이나 파일 기록으로만 남아 정확한 폴더 ID만 조회하면 전부 "-"가 된다)
    private void AggregateUsageRollup(SqliteConnection conn)
    {
        try
        {
            var byId = new Dictionary<long, FolderItem>();
            foreach (var it in _all) byId[it.Id] = it;
            using var cmd = conn.CreateCommand();
            cmd.CommandText =
                "SELECT fi.folder_id, min(pfu.first_seen_at), max(COALESCE(pfu.last_seen_at, pfu.first_seen_at)), sum(pfu.hits), max(pfu.last_seen_at) " +
                "FROM program_file_usage pfu JOIN files fi ON fi.id = pfu.file_id WHERE fi.is_present = 1 GROUP BY fi.folder_id";
            using var r = cmd.ExecuteReader();
            while (r.Read())
            {
                if (r.IsDBNull(0) || !byId.TryGetValue(r.GetInt64(0), out var it)) continue;
                if (it.FirstUsedAt == null && !r.IsDBNull(1)) it.FirstUsedAt = r.GetString(1);
                if (it.LastUsedAt == null && !r.IsDBNull(2)) it.LastUsedAt = r.GetString(2);
                if (it.Hits == null && !r.IsDBNull(3)) it.Hits = r.GetInt64(3);
                if (!it.HasDetailUsage && !r.IsDBNull(4)) it.HasDetailUsage = true;
            }
            r.Close();
        }
        catch
        {
            // program_file_usage/files 테이블이 아직 없는 DB
        }

        static (string? First, string? Last, long? Hits, bool Detail) Merge(
            (string? First, string? Last, long? Hits, bool Detail) a,
            (string? First, string? Last, long? Hits, bool Detail) b)
        {
            string? first = a.First == null ? b.First
                : b.First == null ? a.First
                : string.CompareOrdinal(a.First, b.First) <= 0 ? a.First : b.First;
            string? last = a.Last == null ? b.Last
                : b.Last == null ? a.Last
                : string.CompareOrdinal(a.Last, b.Last) >= 0 ? a.Last : b.Last;
            long? hits = a.Hits == null && b.Hits == null ? null : (a.Hits ?? 0) + (b.Hits ?? 0);
            return (first, last, hits, a.Detail || b.Detail);
        }

        (string? First, string? Last, long? Hits, bool Detail) Roll(FolderItem n)
        {
            (string? First, string? Last, long? Hits, bool Detail) agg =
                (n.FirstUsedAt, n.LastUsedAt, n.Hits, n.HasDetailUsage);
            foreach (var ch in n.Children) agg = Merge(agg, Roll(ch));
            n.FirstUsedAt = agg.First;
            n.LastUsedAt = agg.Last;
            n.Hits = agg.Hits;
            n.HasDetailUsage = agg.Detail;
            return agg;
        }

        foreach (var root in _roots) Roll(root);
    }

    private void BuildTree()
    {
        var byPath = new Dictionary<string, FolderItem>(StringComparer.OrdinalIgnoreCase);
        foreach (var it in _all)
        {
            it.Children.Clear();
            it.Depth = 0;
            it.SubtreeRootName = "";
            it.SubtreeRootPath = "";
            byPath[it.Path] = it;
        }
        foreach (var it in _all)
        {
            string parentPath = (it.ParentPath ?? "").TrimEnd('\\');
            if (parentPath.Length == 0 || !byPath.TryGetValue(parentPath, out var parent) ||
                ReferenceEquals(parent, it) ||
                !it.Path.StartsWith(parent.Path.TrimEnd('\\') + "\\", StringComparison.OrdinalIgnoreCase))
            {
                _roots.Add(it);
                continue;
            }
            parent.Children.Add(it);
        }

        static int CompareNodes(FolderItem a, FolderItem b)
        {
            int c = b.SizeBytes.CompareTo(a.SizeBytes);
            return c != 0 ? c : string.Compare(a.Name, b.Name, StringComparison.OrdinalIgnoreCase);
        }
        void Finish(FolderItem node, int depth, string subRootName, string subRootPath)
        {
            bool isSubtree = node.RootType == "subtree";
            node.Depth = depth;
            if (isSubtree && subRootPath.Length == 0)
            {
                // 부모 행을 못 찾은 subtree 행은 스스로를 루트로 본다
                subRootName = node.Name;
                subRootPath = node.Path;
            }
            node.SubtreeRootName = isSubtree ? subRootName : "";
            node.SubtreeRootPath = isSubtree ? subRootPath : "";
            node.IsExpanded = _expandState.TryGetValue(node.Path, out bool exp) ? exp : depth == 0;
            node.Children.Sort(CompareNodes);
            foreach (var ch in node.Children)
            {
                string nextName = subRootName, nextPath = subRootPath;
                if (!isSubtree && ch.RootType == "subtree")
                {
                    nextName = node.Name;
                    nextPath = node.Path;
                }
                Finish(ch, depth + 1, nextName, nextPath);
            }
        }
        _roots.Sort(CompareNodes);
        foreach (var root in _roots) Finish(root, 0, "", "");
    }

    private void ApplyFilters()
    {
        if (!_ready) return;
        IEnumerable<FolderItem> q = _all;
        if (CbExcludeInUse.IsChecked == true) q = q.Where(i => !i.InUseNow);
        if (CbOrphanOnly.IsChecked == true) q = q.Where(i => i.OrphanTier != null);
        if (CbStale.IsChecked == true && int.TryParse(TbDays.Text, out int days))
        {
            var cutoff = DateTime.Now.Date.AddDays(-days);
            q = q.Where(i => i.FilterTime is null || i.FilterTime.Value.Date < cutoff);
        }
        if (long.TryParse(TbMinMb.Text, out long minMb))
            q = q.Where(i => i.SizeBytes >= minMb * 1024 * 1024);
        string search = TbSearch.Text.Trim();
        if (search.Length > 0)
            q = q.Where(i => i.Path.Contains(search, StringComparison.OrdinalIgnoreCase)
                          || (i.BestProgram ?? "").Contains(search, StringComparison.OrdinalIgnoreCase));
        var matched = q.ToList();
        var matchedSet = new HashSet<FolderItem>(matched);

        // 필터에 맞는 항목과 그 조상(문맥)만 트리 순서로 보여준다.
        // 조상이 접혀 있어도 매칭된 하위 항목이 있으면 그 경로는 자동으로 펼쳐 보여준다.
        var memo = new Dictionary<FolderItem, bool>();
        bool HasMatch(FolderItem n)
        {
            if (memo.TryGetValue(n, out bool v)) return v;
            bool hit = matchedSet.Contains(n);
            if (!hit)
                foreach (var c in n.Children)
                    if (HasMatch(c)) { hit = true; break; }
            memo[n] = hit;
            return hit;
        }
        var rows = new List<FolderItem>(matched.Count + 16);
        void Visit(FolderItem n)
        {
            if (!HasMatch(n)) return;
            rows.Add(n);
            if (n.Children.Count == 0) return;
            bool childMatched = false;
            foreach (var c in n.Children)
                if (HasMatch(c)) { childMatched = true; break; }
            if (n.IsExpanded || (childMatched && !matchedSet.Contains(n)))
                foreach (var c in n.Children) Visit(c);
        }
        foreach (var root in _roots) Visit(root);

        _view.Clear();
        foreach (var item in rows) _view.Add(item);
        int observed = _all.Count(i => i.LastUsedAt is not null);
        long shownBytes = matched.Sum(i => i.SizeBytes);
        string shownNote = rows.Count != matched.Count
            ? LF("FilterMatchTree", matched.Count, rows.Count)
            : LF("ShowingCount", matched.Count);
        TbStatus.Text = LF("StatusLine", shownNote, _all.Count, FolderItem.Human(shownBytes), FolderItem.Human(_totalDedupBytes), observed);
        UpdateExpandToggleButton();
    }

    private void Filter_Changed(object sender, RoutedEventArgs e) => ApplyFilters();

    // 검색어는 입력이 멈춘 뒤 한 번만 필터에 반영한다 (타이핑마다 트리 전체 재계산 방지)
    private void Search_TextChanged(object sender, TextChangedEventArgs e)
    {
        if (!_ready) return;
        _searchDebounce.Stop();
        _searchDebounce.Start();
    }

    private void SetExpanded(FolderItem it, bool expanded)
    {
        _expandState[it.Path] = expanded;
        it.IsExpanded = expanded;
    }

    private void ToggleExpand_Click(object sender, RoutedEventArgs e)
    {
        if (sender is FrameworkElement fe && fe.DataContext is FolderItem it && it.HasChildren)
        {
            SetExpanded(it, !it.IsExpanded);
            ApplyFilters();
            e.Handled = true;
        }
    }

    private void ToggleExpandSelected_Click(object sender, RoutedEventArgs e)
    {
        foreach (var it in Grid.SelectedItems.OfType<FolderItem>().Where(i => i.HasChildren).ToList())
            SetExpanded(it, !it.IsExpanded);
        ApplyFilters();
    }

    private void ExpandToggle_Click(object sender, RoutedEventArgs e)
    {
        bool allExpanded = _all.Any(i => i.HasChildren) && _all.Where(i => i.HasChildren).All(i => i.IsExpanded);
        foreach (var it in _all)
        {
            _expandState[it.Path] = !allExpanded;
            it.IsExpanded = !allExpanded;
        }
        ApplyFilters();
    }

    // 모두 펼침 상태면 "모두 접기", 아니면 "모두 펼치기"로 버튼 문구를 맞춘다
    private void UpdateExpandToggleButton()
    {
        if (BtnExpandToggle == null) return;
        bool allExpanded = _all.Any(i => i.HasChildren) && _all.Where(i => i.HasChildren).All(i => i.IsExpanded);
        BtnExpandToggle.Content = allExpanded ? L("CollapseAll") : L("ExpandAll");
    }

    // 전체 데이터베이스 초기화 (스캔/사용 기록/파일 추적/스냅샷/휴지통 기록)
    private async void ResetRequests_Click(object sender, RoutedEventArgs e)
    {
        var cfg = AppConfig.Load();
        _dbPath = File.Exists(cfg.DbPath) ? cfg.DbPath : FindDb();
        var ok = System.Windows.MessageBox.Show(
            L("ResetConfirm"), L("ConfirmTitle"),
            MessageBoxButton.YesNo, MessageBoxImage.Warning);
        if (ok != MessageBoxResult.Yes) return;
        if (_scanning || _deleting) return;
        BtnResetRequests.IsEnabled = false;
        try
        {
            TbStatus.Text = L("ResettingStatus");
            Cursor = System.Windows.Input.Cursors.Wait;
            await System.Windows.Threading.Dispatcher.Yield();
            string dbPath = _dbPath;
            await System.Threading.Tasks.Task.Run(() =>
            {
            using var conn = new SqliteConnection($"Data Source={dbPath};Mode=ReadWrite;");
            conn.Open();
            using (var pragma = conn.CreateCommand())
            {
                pragma.CommandText = "PRAGMA foreign_keys=OFF;";
                pragma.ExecuteNonQuery();
            }
            var tables = new[] {
                "old_file_snapshot_items","old_file_snapshots","program_file_usage","files",
                "program_folder_usage","folder_program_seen_runs","folder_seen_runs","program_seen_runs",
                "folder_programs","executables","folder_flags","folder_notes","known_mappings",
                "folders","programs","scan_requests","scan_runs","recycled_items","tistory_posts"
            };
            foreach (var t in tables)
            {
                try
                {
                    using var cmd = conn.CreateCommand();
                    cmd.CommandText = "DELETE FROM " + t + ";";
                    cmd.ExecuteNonQuery();
                }
                catch { }
            }
            try
            {
                using var seq = conn.CreateCommand();
                seq.CommandText = "DELETE FROM sqlite_sequence;";
                seq.ExecuteNonQuery();
            }
            catch { }
            using (var pragma = conn.CreateCommand())
            {
                pragma.CommandText = "PRAGMA foreign_keys=ON;";
                pragma.ExecuteNonQuery();
            }
            });
            LoadData();
            TbStatus.Text = L("ResetDone");
            await RunScanAsync();
        }
        catch (Exception ex)
        {
            TbStatus.Text = ex.Message;
        }
        finally
        {
            BtnResetRequests.IsEnabled = true;
            Cursor = System.Windows.Input.Cursors.Arrow;
        }
    }

    // 오래된 파일 목록 창 (개별 파일 추적 결과에서 N일 이상 미접근 파일)
    private void OpenStaleFiles_Click(object sender, RoutedEventArgs e) =>
        new StaleFilesWindow(_dbPath) { Owner = this }.Show();

    // 스캔 버튼 상태 (재스캔 요청 건수는 사용자에게 노출하지 않는다)
    private void UpdateScanRequestBadge() { }

    // 수동 새로고침: 목록을 다시 불러오고 선택 폴더는 복원한다
    private void Refresh_Click(object sender, RoutedEventArgs e)
    {
        if (_scanning || _deleting) return;
        string? selPath = (Grid.SelectedItem as FolderItem)?.Path;
        LoadData();
        if (selPath == null) return;
        var item = _view.FirstOrDefault(i =>
            string.Equals(i.Path, selPath, StringComparison.OrdinalIgnoreCase));
        if (item == null) return;
        Grid.SelectedItem = item;
        Grid.ScrollIntoView(item);
    }

    private long MaxScanRequestId()
    {
        try
        {
            using var conn = OpenDb();
            conn.Open();
            using var cmd = conn.CreateCommand();
            cmd.CommandText = "SELECT COALESCE(max(id),0) FROM scan_requests";
            return Convert.ToInt64(cmd.ExecuteScalar() ?? 0);
        }
        catch
        {
            return 0;
        }
    }

    // 스캔 시작 시점에 존재하던 재스캔 요청만 소비한다 (스캔 도중 새로 쌓인 요청은 보존)
    private void TryClearScanRequests(long uptoId)
    {
        if (uptoId <= 0) return;
        try
        {
            using var conn = OpenDb();
            conn.Open();
            using var cmd = conn.CreateCommand();
            cmd.CommandText = "DELETE FROM scan_requests WHERE id <= $id";
            cmd.Parameters.AddWithValue("$id", uptoId);
            cmd.ExecuteNonQuery();
        }
        catch
        {
        }
    }

    // home-db scan 을 백그라운드로 실행하고 끝나면 목록을 새로고침한다
    private async void RunScan_Click(object sender, RoutedEventArgs e) => await RunScanAsync();

    private async System.Threading.Tasks.Task RunScanAsync()
    {
        if (_scanning) return;
        string exe = McpConfig.FindHomeDbExe();
        if (exe.Length == 0 || !File.Exists(exe))
        {
            TbStatus.Text = L("HomeDbNotFound");
            return;
        }
        _scanning = true;
        if (BtnResetRequests != null) BtnResetRequests.IsEnabled = false;
        long requestUpto = MaxScanRequestId();
        
        TbStatus.Text = L("ScanRunningStatus");
        try
        {
            var psi = new ProcessStartInfo(exe)
            {
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            psi.ArgumentList.Add("scan");
            psi.ArgumentList.Add("--config");
            psi.ArgumentList.Add(AppConfig.ConfigPath);
            psi.ArgumentList.Add("--db");
            psi.ArgumentList.Add(_dbPath);
            using var p = new Process { StartInfo = psi };
            var log = new System.Text.StringBuilder();
            p.OutputDataReceived += (_, ev) => { if (ev.Data != null) log.AppendLine(ev.Data); };
            p.ErrorDataReceived += (_, ev) => { if (ev.Data != null) log.AppendLine(ev.Data); };
            p.Start();
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
            await p.WaitForExitAsync();
            if (p.ExitCode == 0)
            {
                TryClearScanRequests(requestUpto);
                LoadData();
                TbStatus.Text = L("ScanDoneStatus");
            }
            else
            {
                var tail = log.ToString().Split('\n').Select(l => l.Trim()).Where(l => l.Length > 0).TakeLast(3);
                TbStatus.Text = LF("ScanFailedStatus", p.ExitCode, string.Join(" | ", tail));
            }
        }
        catch (Exception ex)
        {
            TbStatus.Text = LF("ScanRunFailed", ex.Message);
        }
        finally
        {
            _scanning = false;
            if (BtnResetRequests != null) BtnResetRequests.IsEnabled = true;
            UpdateScanRequestBadge();
        }
    }

    private void Grid_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (Grid.SelectedItem is not FolderItem it)
        {
            TbDetails.Text = L("DetailsHint");
            return;
        }
        string treeInfo = it.HasChildren
            ? (it.RootType == "subtree"
                ? LF("TreeInfoSub", it.SubtreeRootName, it.Depth, it.Children.Count)
                : LF("TreeInfoPlain", it.Children.Count))
            : "";
        TbDetails.Text =
            LF("DetailPath", it.Path) +
            LF("DetailProgram", it.BestProgram ?? L("NotLinked"), it.BestConfidence?.ToString() ?? "-") +
            (it.FirstUsedAt == null && it.LastUsedAt == null && it.Hits == null
                ? L("NoObservation") + "\n"
                : LF("DetailFirstLast", it.FirstUsedAt ?? "-", it.LastUsedAt ?? "-", it.Hits?.ToString() ?? "-")) +
            LF("DetailInUse", it.InUseNow ? it.InUseBy : L("DetailNo")) +
            LF("DetailVerdict", it.OrphanTier ?? "-", it.OrphanReasons is null ? "" : "— " + it.OrphanReasons) +
            treeInfo +
            FileTrackingSummary(it);
    }

    // 개별 파일 추적(opt-in) 결과: 선택 폴더(하위 포함)의 파일 수·사용 기록 요약
    private string FileTrackingSummary(FolderItem it)
    {
        try
        {
            using var conn = OpenDb();
            conn.Open();
            // 파일은 가장 가까운 추적 폴더에 귀속되므로, 폴더 서브트리의 id 집합으로 조회한다 (path LIKE 전체 스캔 제거)
            string rootPath = it.Path.TrimEnd('\\');
            string subtreeIds = "SELECT id FROM folders WHERE lower(path)=lower($root) " +
                                "OR (length(path) > length($root) AND lower(substr(path,1,length($root)+1)) = lower($root) || '\\')";
            using (var cmd = conn.CreateCommand())
            {
                cmd.CommandText = "SELECT count(*), COALESCE(sum(size_bytes),0) FROM files" +
                                  $" WHERE is_present=1 AND folder_id IN ({subtreeIds})";
                cmd.Parameters.AddWithValue("$root", rootPath);
                using var r = cmd.ExecuteReader();
                if (!r.Read()) return "";
                long count = r.GetInt64(0);
                long bytes = r.GetInt64(1);
                if (count == 0) return L("FilesNone");
                string used = "";
                using (var cmd2 = conn.CreateCommand())
                {
                    cmd2.CommandText =
                        "SELECT p.name, fi.name, u.hits, COALESCE(u.last_seen_at, u.first_seen_at) " +
                        "FROM program_file_usage u " +
                        "JOIN files fi ON fi.id = u.file_id " +
                        "JOIN programs p ON p.id = u.program_id " +
                        $"WHERE fi.is_present = 1 AND fi.folder_id IN ({subtreeIds}) " +
                        "ORDER BY COALESCE(u.last_seen_at, u.first_seen_at) DESC, u.hits DESC LIMIT 3";
                    cmd2.Parameters.AddWithValue("$root", rootPath);
                    using var r2 = cmd2.ExecuteReader();
                    var parts = new List<string>();
                    while (r2.Read())
                        parts.Add(LF("FileUsedByPart", r2.GetString(0), r2.GetString(1), r2.GetInt64(2), r2.GetString(3)));
                    if (parts.Count > 0) used = L("FilesUsedPrefix") + string.Join("; ", parts);
                }
                return LF("FilesSummary", count, FolderItem.Human(bytes), used);
            }
        }
        catch
        {
            return ""; // files 테이블이 아직 없는 DB (track_files 스캔 전)
        }
    }

    private void Grid_MouseDoubleClick(object sender, System.Windows.Input.MouseButtonEventArgs e) => OpenFolder_Click(sender, e);

    private void OpenFolder_Click(object sender, RoutedEventArgs e)
    {
        if (Grid.SelectedItem is FolderItem it && Directory.Exists(it.Path))
            Process.Start(new ProcessStartInfo("explorer.exe", $"\"{it.Path}\"") { UseShellExecute = true });
    }

    private static string DirPrefix(string path) => path.TrimEnd('\\') + "\\";

    private async void DeleteSelected_Click(object sender, RoutedEventArgs e)
    {
        if (_deleting) return; // 사용 중 확인 중 재진입 방지
        var items = Grid.SelectedItems.Cast<FolderItem>().ToList();
        if (items.Count == 0)
        {
            TbStatus.Text = L("NoSelection");
            return;
        }
        // 부모와 자식을 함께 선택한 경우 자식은 부모 삭제에 포함되므로 부모만 처리한다
        var selectedOrdered = items.OrderBy(i => i.Path.Length).ToList();
        var top = new List<FolderItem>();
        foreach (var it in selectedOrdered)
        {
            if (top.Any(t => it.Path.StartsWith(DirPrefix(t.Path), StringComparison.OrdinalIgnoreCase))) continue;
            top.Add(it);
        }
        // 자신 또는 하위 폴더가 사용 중이면 삭제하지 않는다.
        // DB 플래그(스캔 시점)에 더해 실행 중 프로세스·열린 파일을 지금 다시 확인한다.
        // (프로세스 열거·Restart Manager 호출이 느릴 수 있어 UI 스레드 밖에서 수행)
        _deleting = true;
        TbStatus.Text = L("CheckingInUse");
        var blocked = new List<FolderItem>();
        var reasons = new List<string>();
        var targets = new List<FolderItem>();
        try
        {
            (blocked, reasons, targets) = await Task.Run(() =>
            {
                var exes = InUseCheck.RunningExes();
                var blocked = new List<FolderItem>();
                var reasons = new List<string>();
                var targets = new List<FolderItem>();
                foreach (var it in top)
                {
                    string? why;
                    if (it.InUseNow)
                    {
                        why = LF("BusyOwn", it.Name, it.InUseBy);
                    }
                    else
                    {
                        string prefix = DirPrefix(it.Path);
                        var child = _all.FirstOrDefault(d => d.InUseNow &&
                            d.Path.StartsWith(prefix, StringComparison.OrdinalIgnoreCase));
                        if (child != null) why = LF("BusyChild", child.Name, child.InUseBy);
                        else why = InUseCheck.LiveBusy(it, exes);
                    }
                    if (why != null)
                    {
                        blocked.Add(it);
                        if (reasons.Count < 3) reasons.Add(why);
                    }
                    else targets.Add(it);
                }
                return (blocked, reasons, targets);
            });
        }
        catch (Exception ex)
        {
            TbStatus.Text = LF("InUseCheckFailed", ex.Message);
            return;
        }
        finally
        {
            _deleting = false;
        }
        if (targets.Count == 0)
        {
            TbStatus.Text = blocked.Count > 0 ? L("AllBusy") : L("NoSelection");
            return;
        }
        var ok = System.Windows.MessageBox.Show(
            LF("DeleteConfirm", targets.Count, FolderItem.Human(targets.Sum(i => i.SizeBytes))) +
            (blocked.Count > 0
                ? LF("DeleteConfirmExcluded", blocked.Count) +
                  (reasons.Count > 0 ? "\n - " + string.Join("\n - ", reasons) : "")
                : ""),
            L("ConfirmTitle"), MessageBoxButton.YesNo, MessageBoxImage.Warning);
        if (ok != MessageBoxResult.Yes) return;

        int done = 0;
        var errors = new List<string>();
        using var conn = OpenDb();
        conn.Open();
        foreach (var it in targets)
        {
            if (!it.Path.Equals(Home, StringComparison.OrdinalIgnoreCase) &&
                !it.Path.StartsWith(Home + "\\", StringComparison.OrdinalIgnoreCase))
            {
                errors.Add($"{it.Path} {L("OutsideAllowedRange")}");
                continue;
            }
            try
            {
                bool existed = Directory.Exists(it.Path) || File.Exists(it.Path);
                if (Directory.Exists(it.Path)) Recycle(it.Path, isDir: true);
                else if (File.Exists(it.Path)) Recycle(it.Path, isDir: false);
                // 이동이 실제로 끝났는지 확인하기 전에는 DB 를 갱신하지 않는다
                if (existed && (Directory.Exists(it.Path) || File.Exists(it.Path)))
                {
                    errors.Add($"{it.Path} {L("RecycleIncomplete")}");
                    continue;
                }
                using var cmd = conn.CreateCommand();
                // 부모를 보내면 DB 에 남은 하위 폴더 행도 함께 사라진 것으로 표시한다
                cmd.CommandText = """
                    UPDATE folders SET is_present = 0
                     WHERE id = $id
                        OR (length(path) > length($path)
                            AND lower(substr(path, 1, length($path) + 1)) = lower($path) || '\');
                    INSERT INTO folder_notes(folder_id, note, source, created_at)
                    VALUES($id, 'UI에서 휴지통으로 보냄', 'ai', datetime('now','localtime'));
                    INSERT INTO recycled_items(path, size_bytes, recycled_at, folder_id)
                    VALUES($path, $size, datetime('now','localtime'), $id);
                    """;
                cmd.Parameters.AddWithValue("$id", it.Id);
                cmd.Parameters.AddWithValue("$path", it.Path.TrimEnd('\\'));
                cmd.Parameters.AddWithValue("$size", it.SizeBytes);
                cmd.ExecuteNonQuery();
                done++;
            }
            catch (Exception ex)
            {
                errors.Add($"{it.Path}: {ex.Message}");
            }
        }
        LoadData();
        TbStatus.Text = LF("RecycledCount", done) +
                        (blocked.Count > 0 ? LF("BlockedExcluded", blocked.Count) : "") +
                        (errors.Count > 0 ? LF("ErrorsSummary", errors.Count, errors[0]) : "");
    }

    // ------------------------------------------------------------------ 휴지통 (SHFileOperation)
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct SHFILEOPSTRUCT
    {
        public IntPtr hwnd;
        public uint wFunc;
        public string pFrom;
        public string pTo;
        public ushort fFlags;
        public bool fAnyOperationsAborted;
        public IntPtr hNameMappings;
        public string lpszProgressTitle;
    }

    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern int SHFileOperation(ref SHFILEOPSTRUCT op);

    private const uint FO_DELETE = 3;
    private const ushort FOF_ALLOWUNDO = 0x40;
    private const ushort FOF_NOCONFIRMATION = 0x10;
    private const ushort FOF_SILENT = 0x4;
    private const ushort FOF_NOERRORUI = 0x400;

    internal static void Recycle(string path, bool isDir)
    {
        var op = new SHFILEOPSTRUCT
        {
            wFunc = FO_DELETE,
            pFrom = path + "\0\0", // 이중 널 종료 필수
            fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI,
        };
        int rc = SHFileOperation(ref op);
        if (rc != 0) throw new IOException(LF("RecycleFailedCode", rc));
        if (op.fAnyOperationsAborted) throw new IOException(L("RecycleAborted"));
        _ = isDir;
    }
}
