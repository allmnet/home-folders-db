using Microsoft.Data.Sqlite;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;

namespace HomeCleanupUi;

public class FolderItem
{
    public long Id { get; init; }
    public string Path { get; init; } = "";
    public string Name { get; init; } = "";
    public string RootType { get; init; } = "";
    public long SizeBytes { get; init; }
    public string? BestProgram { get; init; }
    public long? BestConfidence { get; init; }
    public string? LastUsedAt { get; init; }
    public string? FirstUsedAt { get; init; }
    public long? Hits { get; init; }
    public string? NewestMtime { get; init; }
    public string FolderKind { get; init; } = "";
    public string CleanupAction { get; init; } = "";
    public bool InUseNow { get; init; }
    public string? InUseBy { get; init; }
    public string? OrphanTier { get; init; }
    public string? OrphanReasons { get; init; }
    public bool HasDetailUsage { get; init; } // last_seen_at (detail 기록)이 있는가

    public string SizeHuman => Human(SizeBytes);

    private static readonly string HomeDir =
        Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);

    // C:\Users\Han\... 반복을 줄이고 루트 라벨을 붙인다: [Local] AppData\Local\Google
    public string DisplayPath
    {
        get
        {
            string p = Path;
            string label = RootType switch
            {
                "appdata_local" => "[Local] ",
                "appdata_roaming" => "[Roaming] ",
                "appdata_locallow" => "[LocalLow] ",
                "home" or "home_subdir" or "home_dot_subdir" => "[Home] ",
                _ => "",
            };
            if (p.StartsWith(HomeDir, StringComparison.OrdinalIgnoreCase))
                p = "%USERPROFILE%" + p.Substring(HomeDir.Length);
            return label + p;
        }
    }

    // 이름만으로는 구분이 안 되는 하위 폴더(target, cache 등)는 부모 폴더명을 함께 보여준다
    public string DisplayName
    {
        get
        {
            if (RootType is not ("home_subdir" or "home_dot_subdir")) return Name;
            var parts = Path.Split('\\', StringSplitOptions.RemoveEmptyEntries);
            return parts.Length >= 2 ? $"{parts[^2]}\\{parts[^1]}" : Name;
        }
    }

    public string InUseLabel => InUseNow ? "● 사용 중" : "";

    private static string Relative(DateTime t)
    {
        var age = DateTime.Now.Date - t.Date;
        return age.Days <= 0 ? "오늘" : age.Days == 1 ? "어제"
            : age.Days < 30 ? $"{age.Days}일 전"
            : age.Days < 365 ? $"{age.Days / 30}개월 전"
            : $"{age.Days / 365}년 전";
    }

    private static DateTime? Parse(string? s) =>
        DateTime.TryParse(s, out var t) ? t : null;

    // 프로세스가 실제로 사용한 기록만 표시한다. 없으면 수정시각으로 대체하지 않는다.
    // LastUsedAt 은 COALESCE(last_seen_at, first_seen_at): detail 기록이 없으면 최초 관찰 시각을 쓴다.
    public string LastActivity
    {
        get
        {
            if (Parse(LastUsedAt) is not { } t) return "관찰 기록 없음";
            string recent = HasDetailUsage && DateTime.Now - t < TimeSpan.FromHours(1) ? " ●" : "";
            string origin = HasDetailUsage ? "" : " (최초 관찰)";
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

    private readonly ObservableCollection<FolderItem> _view = new();
    private List<FolderItem> _all = new();
    private long _totalDedupBytes; // 전체 합계(부모 안에 포함된 자식 폴더 크기는 제외)
    private string _dbPath = "";
    private bool _ready; // XAML 초기화 중 이벤트가 먼저 오는 것을 막는다
    private System.Windows.Forms.NotifyIcon? _tray;
    private System.Windows.Forms.ToolStripMenuItem? _collectorItem;
    private bool _reallyExit;
    private bool _svcInitial;
    private bool _mcpInitial;

    public MainWindow()
    {
        InitializeComponent();
        var cfg = AppConfig.Load();
        _dbPath = File.Exists(cfg.DbPath) ? cfg.DbPath : FindDb();
        // 지난번 필터 상태 복원 (_ready 전이라 이벤트는 무시됨)
        TbDays.Text = cfg.FilterDays.ToString();
        TbMinMb.Text = cfg.FilterMinMb.ToString();
        CbStale.IsChecked = cfg.FilterStale;
        CbOrphanOnly.IsChecked = cfg.FilterOrphanOnly;
        CbExcludeInUse.IsChecked = cfg.FilterExcludeInUse;
        TbSearch.Text = cfg.FilterSearch;
        Grid.ItemsSource = _view;
        _ready = true;
        LoadData();
        InitTray();
        EnsureCollectorRunning();
    }

    // UI가 시작되면 수집기를 자동으로 시작한다.
    // 서비스가 설치돼 있으면 서비스가 담당하므로 아무것도 하지 않고,
    // 뮤텍스 덕분에 이미 떠 있는 수집기와 겹칠 일도 없다.
    private void EnsureCollectorRunning()
    {
        try
        {
            if (ServiceControl.Exists())
            {
                TbStatus.Text += ServiceControl.IsRunning()
                    ? " · 서비스가 수집 중"
                    : " · 서비스 설치됨(중지 상태) — 트레이 메뉴에서 시작하세요";
                UpdateCollectorMenu();
                return;
            }
            if (Process.GetProcessesByName("home-usage").Length > 0)
            {
                TbStatus.Text += " · 수집기 실행 중";
                return;
            }
            string exe = AppConfig.FindCollectorExe();
            if (exe.Length == 0)
            {
                TbStatus.Text += " · 수집기를 찾을 수 없음";
                return;
            }
            var started = Process.Start(new ProcessStartInfo(exe, $"--hide --db \"{_dbPath}\"")
            {
                UseShellExecute = false,
            });
            TbStatus.Text += started != null ? " · 수집기 자동 시작됨" : " · 수집기 시작 실패";
            UpdateCollectorMenu();
        }
        catch (Exception ex)
        {
            TbStatus.Text += " · 수집기 자동 시작 실패: " + ex.Message;
        }
    }

    // ------------------------------------------------------------------ 트레이 아이콘 + 메뉴
    private void InitTray()
    {
        _tray = new System.Windows.Forms.NotifyIcon
        {
            Text = "Home Cleanup",
            Icon = MakeTrayIcon(),
            Visible = true,
        };
        var menu = new System.Windows.Forms.ContextMenuStrip();
        var open = new System.Windows.Forms.ToolStripMenuItem("후보 목록 열기", null, (_, _) => ShowMain());
        var deleted = new System.Windows.Forms.ToolStripMenuItem("삭제 목록", null, (_, _) => OpenDeletedWindow());
        _collectorItem = new System.Windows.Forms.ToolStripMenuItem("수집기 시작", null, (_, _) => ToggleCollector());
        var exit = new System.Windows.Forms.ToolStripMenuItem("종료", null, (_, _) => ExitApp());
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

    // 파일 돋보기 아이콘을 런타임에 그린다 (별도 ico 자산 불필요)
    private static System.Drawing.Icon MakeTrayIcon()
    {
        using var bmp = new System.Drawing.Bitmap(32, 32);
        using (var g = System.Drawing.Graphics.FromImage(bmp))
        {
            g.SmoothingMode = System.Drawing.Drawing2D.SmoothingMode.AntiAlias;
            g.Clear(System.Drawing.Color.Transparent);
            using var page = new System.Drawing.SolidBrush(System.Drawing.Color.White);
            using var docPen = new System.Drawing.Pen(System.Drawing.Color.FromArgb(60, 90, 160), 2f);
            g.FillRectangle(page, 4, 3, 15, 19);
            g.DrawRectangle(docPen, 4, 3, 15, 19);
            for (int i = 0; i < 3; i++) g.DrawLine(docPen, 7, 9 + i * 4, 16, 9 + i * 4);
            using var lens = new System.Drawing.Pen(System.Drawing.Color.FromArgb(200, 40, 40), 2.8f);
            g.DrawEllipse(lens, 14, 12, 12, 12);
            g.DrawLine(lens, 24, 21, 30, 27);
        }
        IntPtr h = bmp.GetHicon();
        using var tmp = System.Drawing.Icon.FromHandle(h);
        var icon = (System.Drawing.Icon)tmp.Clone();
        DestroyIcon(h);
        return icon;
    }

    [DllImport("user32.dll")]
    private static extern bool DestroyIcon(IntPtr hIcon);

    private void UpdateCollectorMenu()
    {
        if (_collectorItem == null) return;
        if (ServiceControl.Exists())
            _collectorItem.Text = ServiceControl.IsRunning() ? "서비스 중지" : "서비스 시작";
        else
            _collectorItem.Text = Process.GetProcessesByName("home-usage").Length > 0 ? "수집기 중지" : "수집기 시작";
        RefreshServiceUi();
    }

    // 설정 패널의 서비스 상태/버튼 활성화 갱신
    private void RefreshServiceUi()
    {
        if (TbServiceState == null) return;
        bool installed = ServiceControl.Exists();
        bool running = installed && ServiceControl.IsRunning();
        TbServiceState.Text = installed ? (running ? "실행 중 ●" : "중지됨 ○") : "설치 안 됨";
        if (BtnSvcStart != null) BtnSvcStart.IsEnabled = installed && !running;
        if (BtnSvcStop != null) BtnSvcStop.IsEnabled = installed && running;
    }

    private void SvcStart_Click(object sender, RoutedEventArgs e) => ServiceStartStop(start: true);
    private void SvcStop_Click(object sender, RoutedEventArgs e) => ServiceStartStop(start: false);

    private void SvcRefresh_Click(object sender, RoutedEventArgs e)
    {
        RefreshServiceUi();
        UpdateCollectorMenu();
        TbSettingsStatus.Text = $"서비스 상태: {ServiceControl.StateText()} (방금 갱신됨)";
    }

    private async void ServiceStartStop(bool start)
    {
        try
        {
            ServiceControl.StartStop(start);
            TbSettingsStatus.Text = start ? "서비스 시작 요청됨 (UAC 승인 대기 중일 수 있음)…" : "서비스 중지 요청됨…";
            // 승격된 PowerShell이 실제로 적용할 때까지 상태 변화를 기다렸다가 표시를 갱신한다
            // (UAC 승인에 시간이 걸릴 수 있어 최대 60초 대기)
            for (int i = 0; i < 120; i++)
            {
                await Task.Delay(500);
                if (ServiceControl.IsRunning() == start) break;
            }
            RefreshServiceUi();
            UpdateCollectorMenu();
            TbSettingsStatus.Text = start ? $"서비스 상태: {ServiceControl.StateText()}" : $"서비스 상태: {ServiceControl.StateText()}";
        }
        catch (Exception ex)
        {
            // UAC 취소(1223) 등 실패 사유를 상태 라벨에도 남긴다 (설정 패널 하단 문구는 묻히기 쉬움)
            if (TbServiceState != null)
                TbServiceState.Text = $"{ServiceControl.StateText()} (전환 실패: {ex.Message})";
            TbSettingsStatus.Text = "서비스 전환 실패: " + ex.Message;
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
                    if (exe.Length == 0) { TbStatus.Text = "수집기 exe를 찾을 수 없습니다"; return; }
                    Process.Start(new ProcessStartInfo(exe, $"--hide --db \"{_dbPath}\"") { UseShellExecute = false });
                }
            }
        }
        catch (Exception ex) { TbStatus.Text = "수집기 전환 실패: " + ex.Message; }
        UpdateCollectorMenu();
    }

    public void ShowMain()
    {
        Show();
        WindowState = WindowState.Normal;
        Activate();
    }

    private void OpenDeletedWindow() => new DeletedWindow(_dbPath).Show();

    private void ExitApp()
    {
        _reallyExit = true;
        _tray?.Dispose();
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

    private void LoadSettingsUi()
    {
        var cfg = AppConfig.Load();
        LbExcludes.Items.Clear();
        foreach (var ex in cfg.Excludes) LbExcludes.Items.Add(ex);
        CbUsageDetail.IsChecked = cfg.UsageDetail;
        CbService.IsChecked = _svcInitial = ServiceControl.Exists();
        CbTrayAutostart.IsChecked = AppConfig.IsUiAutostartEnabled;
        RefreshServiceUi();
        CbMcp.IsChecked = _mcpInitial = McpConfig.IsEnabled();
        string exe = AppConfig.FindCollectorExe();
        TbCollectorExe.Text = exe.Length > 0 ? exe : "";
        TbSettingsStatus.Text = $"설정 파일: {AppConfig.ConfigPath}";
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
            cfg.DbPath = _dbPath;
            cfg.UsageDetail = CbUsageDetail.IsChecked == true;
            cfg.Excludes.Clear();
            foreach (var item in LbExcludes.Items) cfg.Excludes.Add(item?.ToString() ?? "");
            cfg.Save();
            string exe = TbCollectorExe.Text.Trim();
            // 실행 방식 통일: 레거시 수집기 로그온 자동시작(HKCU Run\home-usage)은 정리만 한다
            AppConfig.ClearLegacyAutostart();
            bool trayOn = CbTrayAutostart.IsChecked == true;
            bool turnedOn = false;
            // 서비스를 새로 켜면 트레이 UI도 로그온 시 자동 실행되게 함께 등록한다
            if (CbService.IsChecked == true && CbService.IsChecked != _svcInitial)
            {
                if (!trayOn) { trayOn = true; turnedOn = true; CbTrayAutostart.IsChecked = true; }
            }
            AppConfig.SetUiAutostart(trayOn);
            string status = $"저장됨 · 예외 {cfg.Excludes.Count}개 · 트레이 자동 실행 {(trayOn ? "ON" : "OFF")}";
            if (turnedOn) status += " (서비스 켜짐으로 자동 등록)";

            // MCP 활성화 토글: 켜면 OpenCode 설정에 등록되어 바로 사용 가능
            if (CbMcp.IsChecked != _mcpInitial)
            {
                status += " · " + McpConfig.SetEnabled(CbMcp.IsChecked == true, McpConfig.FindHomeDbExe(), cfg.DbPath);
                _mcpInitial = CbMcp.IsChecked == true;
            }
            // 서비스 설치/제거: UAC 승인 창이 뜬다
            if (CbService.IsChecked != _svcInitial)
            {
                if (exe.Length == 0) status += " · 서비스 변경 실패: 수집기 exe 경로 필요";
                else
                {
                    ServiceControl.SetInstalled(CbService.IsChecked == true, exe, cfg.DbPath);
                    status += " · 서비스 변경 요청됨 (UAC 승인 후 적용)";
                    _svcInitial = CbService.IsChecked == true;
                    if (CbService.IsChecked == true)
                        status += " · 트레이 자동 실행도 함께 등록됨";
                }
            }
            TbSettingsStatus.Text = status;
        }
        catch (Exception ex)
        {
            TbSettingsStatus.Text = "저장 실패: " + ex.Message;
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
        if (!File.Exists(_dbPath))
        {
            TbStatus.Text = $"DB가 없습니다: {_dbPath}";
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
                   (SELECT max(u.last_seen_at) FROM program_folder_usage u WHERE u.folder_id = f.id) AS last_detail_at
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
                HasDetailUsage = reader.IsDBNull(17) ? false : reader.GetString(17).Length > 0,
            });
        }
        // 폴더 행에는 부모와 그 안의 하위 폴더가 둘 다 들어 있다 (예: .android 와 .android\avd).
        // 전체 합계는 최상위(다른 추적 폴더에 포함되지 않는) 행만 더해 중복을 없앤다.
        long dedup = 0;
        var tops = new List<string>();
        foreach (var it in _all.OrderBy(i => i.Path.Length))
        {
            string p = it.Path.TrimEnd('\\') + "\\";
            if (tops.Any(t => p.StartsWith(t, StringComparison.OrdinalIgnoreCase))) continue;
            tops.Add(p);
            dedup += it.SizeBytes;
        }
        _totalDedupBytes = dedup;
        TbStatus.Text = $"폴더 {_all.Count}개 로드됨";
        ApplyFilters();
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
        var list = q.ToList();
        _view.Clear();
        foreach (var item in list) _view.Add(item);
        int observed = _all.Count(i => i.LastUsedAt is not null);
        long shownBytes = list.Sum(i => i.SizeBytes);
        TbStatus.Text = $"{list.Count}개 표시 / 전체 {_all.Count}개 · 표시 합계 {FolderItem.Human(shownBytes)} · 전체 합계 {FolderItem.Human(_totalDedupBytes)} (하위 폴더 중복 제외) · 관찰된 폴더 {observed}개";
    }

    private void Filter_Changed(object sender, RoutedEventArgs e) => ApplyFilters();

    private void Refresh_Click(object sender, RoutedEventArgs e)
    {
        var cfg = AppConfig.Load();
        _dbPath = File.Exists(cfg.DbPath) ? cfg.DbPath : FindDb();
        LoadData();
    }

    private void Grid_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        int selected = Grid.SelectedItems.Count;
        BtnDelete.Content = selected > 0 ? $"선택한 {selected}개 휴지통으로 보내기" : "선택 항목 휴지통으로 보내기";
        if (Grid.SelectedItem is not FolderItem it)
        {
            TbDetails.Text = "행을 선택하면 프로그램·근거·사용 기록이 여기에 표시됩니다.";
            return;
        }
        TbDetails.Text =
            $"경로: {it.Path}\n" +
            $"프로그램: {it.BestProgram ?? "(미연결)"} (신뢰도 {it.BestConfidence?.ToString() ?? "-"})\n" +
            $"최초 사용: {it.FirstUsedAt ?? "-"} / 마지막 사용: {it.LastUsedAt ?? "-"} / HIT {it.Hits?.ToString() ?? "-"}\n" +
            $"사용중: {(it.InUseNow ? it.InUseBy : "아니오")}\n" +
            $"판정: {it.OrphanTier ?? "-"} {(it.OrphanReasons is null ? "" : "— " + it.OrphanReasons)}";
    }

    private void Grid_MouseDoubleClick(object sender, System.Windows.Input.MouseButtonEventArgs e) => OpenFolder_Click(sender, e);

    private void OpenFolder_Click(object sender, RoutedEventArgs e)
    {
        if (Grid.SelectedItem is FolderItem it && Directory.Exists(it.Path))
            Process.Start(new ProcessStartInfo("explorer.exe", $"\"{it.Path}\"") { UseShellExecute = true });
    }

    private void DeleteSelected_Click(object sender, RoutedEventArgs e)
    {
        var items = Grid.SelectedItems.Cast<FolderItem>().ToList();
        var blocked = items.Where(i => i.InUseNow).ToList();
        var targets = items.Where(i => !i.InUseNow).ToList();
        if (targets.Count == 0)
        {
            TbStatus.Text = blocked.Count > 0 ? "선택 항목이 모두 사용 중이라 보낼 수 없습니다" : "선택된 항목이 없습니다";
            return;
        }
        var ok = System.Windows.MessageBox.Show(
            $"{targets.Count}개 항목 ({FolderItem.Human(targets.Sum(i => i.SizeBytes))})을 휴지통으로 보낼까요?\n" +
            "휴지통에서 복원할 수 있습니다.",
            "확인", MessageBoxButton.YesNo, MessageBoxImage.Warning);
        if (ok != MessageBoxResult.Yes) return;

        int done = 0;
        var errors = new List<string>();
        using var conn = OpenDb();
        conn.Open();
        foreach (var it in targets)
        {
            if (!it.Path.StartsWith(Home, StringComparison.OrdinalIgnoreCase))
            {
                errors.Add($"{it.Path} (허용 범위 밖)");
                continue;
            }
            try
            {
                if (Directory.Exists(it.Path)) Recycle(it.Path, isDir: true);
                else if (File.Exists(it.Path)) Recycle(it.Path, isDir: false);
                using var cmd = conn.CreateCommand();
                cmd.CommandText = """
                    UPDATE folders SET is_present = 0 WHERE id = $id;
                    INSERT INTO folder_notes(folder_id, note, source, created_at)
                    VALUES($id, 'UI에서 휴지통으로 보냄', 'ai', datetime('now','localtime'));
                    INSERT INTO recycled_items(path, size_bytes, recycled_at, folder_id)
                    VALUES($path, $size, datetime('now','localtime'), $id);
                    """;
                cmd.Parameters.AddWithValue("$id", it.Id);
                cmd.Parameters.AddWithValue("$path", it.Path);
                cmd.Parameters.AddWithValue("$size", it.SizeBytes);
                cmd.ExecuteNonQuery();
                done++;
            }
            catch (Exception ex)
            {
                errors.Add($"{it.Path}: {ex.Message}");
            }
        }
        TbStatus.Text = $"휴지통으로 보냄 {done}개" +
                        (errors.Count > 0 ? $" · 실패 {errors.Count}개 ({errors[0]})" : "");
        LoadData();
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

    private static void Recycle(string path, bool isDir)
    {
        var op = new SHFILEOPSTRUCT
        {
            wFunc = FO_DELETE,
            pFrom = path + "\0\0", // 이중 널 종료 필수
            fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI,
        };
        int rc = SHFileOperation(ref op);
        if (rc != 0) throw new IOException($"휴지통 이동 실패 (code {rc})");
        _ = isDir;
    }
}
