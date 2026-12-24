using Microsoft.Data.Sqlite;
using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Input;

namespace HomeCleanupUi;

public class StaleFileItem
{
    public long FileId { get; init; }
    public string Path { get; init; } = "";
    public string Name { get; init; } = "";
    public long SizeBytes { get; init; }
    public string Size => FolderItem.Human(SizeBytes);
    public string Mtime { get; init; } = "";
    public string LastActivity { get; init; } = "";
    public string UsedBy { get; init; } = "";
    public string Hits { get; init; } = "";
    // 스냅샷 저장용 원본 값
    public string? MtimeRaw { get; init; }
    public string? LastActivityRaw { get; init; }
    public bool HasObservation { get; init; }
}

// 개별 파일 추적(track_files) 결과에서 "N일 이상 접근이 없는 파일"을 보여주는 창.
// 마지막 활동 = 프로그램 사용 기록 중 최근 시각, 없으면 수정 시각.
public partial class StaleFilesWindow : Window
{
    private readonly string _dbPath;
    private long _currentSnapshotId;
    private long _displayTotal;

    public StaleFilesWindow(string dbPath)
    {
        InitializeComponent();
        _dbPath = dbPath;
        EnsureSnapshotTables();
        if (!TryLoadLatestSnapshot()) LoadData(recompute: false);
    }

    private static string FmtAge(string? iso)
    {
        if (string.IsNullOrEmpty(iso)) return "-";
        if (!DateTimeOffset.TryParse(iso, out var t)) return iso;
        int days = Math.Max((int)(DateTimeOffset.Now - t).TotalDays, 0);
        return $"{t:yyyy-MM-dd} ({LanguageManager.Format("DaysAgo", days)})";
    }

    // Query 시점에 계산한 오래된 파일 목록 스냅샷 테이블 (DB에 저장해 둔다)
    private void EnsureSnapshotTables()
    {
        try
        {
            using var conn = new SqliteConnection($"Data Source={_dbPath};Mode=ReadWrite");
            conn.Open();
            using var cmd = conn.CreateCommand();
            cmd.CommandText = """
                CREATE TABLE IF NOT EXISTS old_file_snapshots (
                    id INTEGER PRIMARY KEY, created_at TEXT NOT NULL, criteria_days INTEGER NOT NULL,
                    criteria_min_mb INTEGER NOT NULL DEFAULT 0, total_count INTEGER NOT NULL,
                    total_bytes INTEGER NOT NULL DEFAULT 0);
                CREATE TABLE IF NOT EXISTS old_file_snapshot_items (
                    snapshot_id INTEGER NOT NULL REFERENCES old_file_snapshots(id) ON DELETE CASCADE,
                    file_id INTEGER, path TEXT NOT NULL, size_bytes INTEGER NOT NULL DEFAULT 0,
                    mtime TEXT, last_activity_at TEXT, has_observation INTEGER NOT NULL DEFAULT 0,
                    PRIMARY KEY (snapshot_id, file_id));
                CREATE INDEX IF NOT EXISTS idx_old_snap_items_snapshot ON old_file_snapshot_items(snapshot_id);
                CREATE TABLE IF NOT EXISTS recycled_items (
                    id INTEGER PRIMARY KEY, path TEXT NOT NULL, size_bytes INTEGER,
                    recycled_at TEXT NOT NULL, folder_id INTEGER);
                """;
            cmd.ExecuteNonQuery();
        }
        catch
        {
            // 읽기 전용 DB 등에서는 스냅샷 없이 조회만 동작한다
        }
    }

    // 마지막으로 저장된 스냅샷이 있으면 창 열기 시 바로 보여준다
    private bool TryLoadLatestSnapshot()
    {
        try
        {
            using var conn = new SqliteConnection($"Data Source={_dbPath};Mode=ReadOnly");
            conn.Open();
            long snapId, totalCount;
            int critDays;
            long critMinMb;
            using (var cmd = conn.CreateCommand())
            {
                cmd.CommandText = "SELECT id, criteria_days, criteria_min_mb, total_count FROM old_file_snapshots ORDER BY id DESC LIMIT 1";
                using var r = cmd.ExecuteReader();
                if (!r.Read()) return false;
                snapId = r.GetInt64(0);
                critDays = (int)r.GetInt64(1);
                critMinMb = r.GetInt64(2);
                totalCount = r.GetInt64(3);
            }
            var items = new List<StaleFileItem>();
            using (var cmd = conn.CreateCommand())
            {
                cmd.CommandText = "SELECT file_id, path, size_bytes, mtime, last_activity_at, has_observation " +
                                  "FROM old_file_snapshot_items WHERE snapshot_id=$id " +
                                  "ORDER BY julianday(last_activity_at) ASC, size_bytes DESC";
                cmd.Parameters.AddWithValue("$id", snapId);
                using var r = cmd.ExecuteReader();
                while (r.Read())
                {
                    string? mtimeRaw = r.IsDBNull(3) ? null : r.GetString(3);
                    string? actRaw = r.IsDBNull(4) ? null : r.GetString(4);
                    bool hasObs = !r.IsDBNull(5) && r.GetInt64(5) != 0;
                    items.Add(new StaleFileItem
                    {
                        FileId = r.IsDBNull(0) ? 0 : r.GetInt64(0),
                        Path = r.GetString(1),
                        Name = System.IO.Path.GetFileName(r.GetString(1)),
                        SizeBytes = r.GetInt64(2),
                        Mtime = FmtAge(mtimeRaw),
                        LastActivity = hasObs ? FmtAge(actRaw) : LanguageManager.Get("NoObservation"),
                        MtimeRaw = mtimeRaw,
                        LastActivityRaw = actRaw,
                        HasObservation = hasObs,
                    });
                }
            }
            TbDays.Text = critDays.ToString();
            TbMinMb.Text = critMinMb.ToString();
            _currentSnapshotId = snapId;
            _displayTotal = totalCount;
            Grid.ItemsSource = items;
            TbInfo.Text = LanguageManager.Format("InfoShownTotal", items.Count, totalCount, FolderItem.Human(items.Sum(i => i.SizeBytes))) + $" · #{snapId}";
            return true;
        }
        catch
        {
            return false;
        }
    }

    private void LoadData(bool recompute)
    {
        if (!int.TryParse(TbDays.Text, out int days) || days <= 0) days = 30;
        long minBytes = long.TryParse(TbMinMb.Text, out long mb) && mb > 0 ? mb * 1024 * 1024 : 0;
        var items = new List<StaleFileItem>();
        try
        {
            using var conn = new SqliteConnection($"Data Source={_dbPath};Mode={(recompute ? "ReadWrite" : "ReadOnly")}");
            conn.Open();
            using var cmd = conn.CreateCommand();
            // native/db query.cpp 의 stale_files 와 같은 기준
            cmd.CommandText = """
                SELECT fi.id, fi.path, fi.name, fi.size_bytes, fi.mtime, u.last_used_at, u.hits,
                       COALESCE(u.last_used_at, fi.mtime) AS last_activity_at
                FROM files fi
                LEFT JOIN (SELECT file_id, max(COALESCE(last_seen_at, first_seen_at)) AS last_used_at, sum(hits) AS hits
                           FROM program_file_usage GROUP BY file_id) u ON u.file_id = fi.id
                WHERE fi.is_present=1
                  AND julianday(COALESCE(u.last_used_at, fi.mtime)) < julianday('now', $days)
                  AND fi.size_bytes >= $min
                ORDER BY julianday(COALESCE(u.last_used_at, fi.mtime)) ASC, fi.size_bytes DESC
                LIMIT 5000
                """;
            cmd.Parameters.AddWithValue("$days", $"-{days} days");
            cmd.Parameters.AddWithValue("$min", minBytes);
            var raws = new List<(long Id, string Path, string Name, long Size, string? Mtime, string? LastUsed, long? Hits, string? Act)>();
            using (var r = cmd.ExecuteReader())
            {
                while (r.Read())
                {
                    raws.Add((r.GetInt64(0), r.GetString(1), r.GetString(2), r.GetInt64(3),
                              r.IsDBNull(4) ? null : r.GetString(4),
                              r.IsDBNull(5) ? null : r.GetString(5),
                              r.IsDBNull(6) ? null : (long?)r.GetInt64(6),
                              r.IsDBNull(7) ? null : r.GetString(7)));
                }
            }
            // 사용 프로그램 목록은 표시 대상 행에 대해서만 조회한다 (전체 행 대상 상관 서브쿼리 제거)
            var usedByMap = new Dictionary<long, string>();
            for (int baseIdx = 0; baseIdx < raws.Count; baseIdx += 400)
            {
                int chunk = Math.Min(raws.Count, baseIdx + 400);
                using var cmd2 = conn.CreateCommand();
                var names = new List<string>();
                var placeholders = new List<string>();
                for (int i = baseIdx; i < chunk; i++)
                {
                    string pn = "$id" + i;
                    placeholders.Add(pn);
                    names.Add(pn);
                }
                cmd2.CommandText = "SELECT u.file_id, group_concat(p.name, ', ') FROM program_file_usage u " +
                                   "JOIN programs p ON p.id=u.program_id WHERE u.file_id IN (" + string.Join(",", placeholders) + ") GROUP BY u.file_id";
                for (int i = baseIdx; i < chunk; i++)
                    cmd2.Parameters.AddWithValue("$id" + i, raws[i].Id);
                using var r2 = cmd2.ExecuteReader();
                while (r2.Read()) usedByMap[r2.GetInt64(0)] = r2.GetString(1);
            }
            foreach (var raw in raws)
            {
                string mtimeText = FmtAge(raw.Mtime);
                // 사용 기록이 없으면 수정 시각을 활동으로 가장하지 않고 구분해서 표시한다
                string activityText = raw.LastUsed == null
                    ? LanguageManager.Get("NoObservation")
                    : FmtAge(raw.LastUsed);
                items.Add(new StaleFileItem
                {
                    FileId = raw.Id,
                    Path = raw.Path,
                    Name = raw.Name,
                    SizeBytes = raw.Size,
                    Mtime = mtimeText,
                    LastActivity = activityText,
                    UsedBy = usedByMap.TryGetValue(raw.Id, out var ub) ? ub : "",
                    Hits = raw.Hits?.ToString() ?? "",
                    MtimeRaw = raw.Mtime,
                    LastActivityRaw = raw.Act,
                    HasObservation = raw.LastUsed != null,
                });
            }
            Grid.ItemsSource = items;
            long total = items.Count;
            using (var cmdCount = conn.CreateCommand())
            {
                cmdCount.CommandText = """
                    SELECT count(*) FROM files fi
                    LEFT JOIN (SELECT file_id, max(COALESCE(last_seen_at, first_seen_at)) AS last_used_at
                               FROM program_file_usage GROUP BY file_id) u ON u.file_id = fi.id
                    WHERE fi.is_present=1
                      AND julianday(COALESCE(u.last_used_at, fi.mtime)) < julianday('now', $days)
                      AND fi.size_bytes >= $min
                    """;
                cmdCount.Parameters.AddWithValue("$days", $"-{days} days");
                cmdCount.Parameters.AddWithValue("$min", minBytes);
                total = Convert.ToInt64(cmdCount.ExecuteScalar() ?? items.Count);
            }
            TbInfo.Text = LanguageManager.Format("InfoShownTotal", items.Count, total, FolderItem.Human(items.Sum(i => i.SizeBytes)));
            _displayTotal = total;
            _currentSnapshotId = 0;
            if (recompute)
            {
                long snapId = SaveSnapshot(conn, days, mb, total, items);
                if (snapId > 0) { TbInfo.Text += $" · #{snapId}"; _currentSnapshotId = snapId; }
            }
        }
        catch (Exception ex)
        {
            Grid.ItemsSource = items;
            TbInfo.Text = LanguageManager.Format("DbReadFailed", ex.Message);
        }
    }

    // 계산 결과를 스냅샷으로 저장한다 (최근 10개만 유지)
    private static long SaveSnapshot(SqliteConnection conn, int days, long minMb, long total, List<StaleFileItem> items)
    {
        try
        {
            using var tx = conn.BeginTransaction();
            long snapId;
            using (var cmd = conn.CreateCommand())
            {
                cmd.Transaction = tx;
                cmd.CommandText = "INSERT INTO old_file_snapshots(created_at,criteria_days,criteria_min_mb,total_count,total_bytes) " +
                                  "VALUES(datetime('now','localtime'),$d,$m,$c,$b); SELECT last_insert_rowid()";
                cmd.Parameters.AddWithValue("$d", days);
                cmd.Parameters.AddWithValue("$m", minMb);
                cmd.Parameters.AddWithValue("$c", total);
                cmd.Parameters.AddWithValue("$b", items.Sum(i => i.SizeBytes));
                snapId = Convert.ToInt64(cmd.ExecuteScalar() ?? 0);
            }
            if (snapId <= 0) { tx.Rollback(); return 0; }
            using (var cmd = conn.CreateCommand())
            {
                cmd.Transaction = tx;
                cmd.CommandText = "INSERT INTO old_file_snapshot_items(snapshot_id,file_id,path,size_bytes,mtime,last_activity_at,has_observation) " +
                                  "VALUES($s,$f,$p,$z,$mt,$la,$ho)";
                var pS = cmd.Parameters.Add("$s", SqliteType.Integer);
                var pF = cmd.Parameters.Add("$f", SqliteType.Integer);
                var pP = cmd.Parameters.Add("$p", SqliteType.Text);
                var pZ = cmd.Parameters.Add("$z", SqliteType.Integer);
                var pMt = cmd.Parameters.Add("$mt", SqliteType.Text);
                var pLa = cmd.Parameters.Add("$la", SqliteType.Text);
                var pHo = cmd.Parameters.Add("$ho", SqliteType.Integer);
                foreach (var it in items)
                {
                    pS.Value = snapId;
                    pF.Value = it.FileId;
                    pP.Value = it.Path;
                    pZ.Value = it.SizeBytes;
                    pMt.Value = (object?)it.MtimeRaw ?? DBNull.Value;
                    pLa.Value = (object?)it.LastActivityRaw ?? DBNull.Value;
                    pHo.Value = it.HasObservation ? 1 : 0;
                    cmd.ExecuteNonQuery();
                }
            }
            using (var cmd = conn.CreateCommand())
            {
                cmd.Transaction = tx;
                cmd.CommandText = "DELETE FROM old_file_snapshots WHERE id NOT IN (SELECT id FROM old_file_snapshots ORDER BY id DESC LIMIT 10)";
                cmd.ExecuteNonQuery();
            }
            tx.Commit();
            return snapId;
        }
        catch
        {
            return 0;
        }
    }

    private void Refresh_Click(object sender, RoutedEventArgs e) => LoadData(recompute: true);

    // 선택한 파일을 휴지통으로 보낸다 (사용 중이면 제외, DB와 스냅샷에도 반영)
    private async void DeleteSelected_Click(object sender, RoutedEventArgs e)
    {
        if (!BtnDeleteFiles.IsEnabled) return;
        var selected = Grid.SelectedItems.Cast<StaleFileItem>().ToList();
        if (selected.Count == 0)
        {
            TbInfo.Text = LanguageManager.Get("NoSelection");
            return;
        }
        string home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        bool IsAllowed(string p) =>
            p.Equals(home, StringComparison.OrdinalIgnoreCase) ||
            p.StartsWith(home + "\\", StringComparison.OrdinalIgnoreCase);
        var allowed = selected.Where(s => IsAllowed(s.Path)).ToList();
        int outside = selected.Count - allowed.Count;

        BtnDeleteFiles.IsEnabled = false;
        TbInfo.Text = LanguageManager.Get("CheckingInUse");
        var blocked = new List<StaleFileItem>();
        var reasons = new List<string>();
        var targets = new List<StaleFileItem>();
        try
        {
            (blocked, reasons, targets) = await Task.Run(() =>
            {
                var exes = InUseCheck.RunningExes();
                var batch = allowed.Where(s => File.Exists(s.Path)).Select(s => s.Path).Take(200).ToList();
                var blocked = new List<StaleFileItem>();
                var reasons = new List<string>();
                var targets = new List<StaleFileItem>();
                foreach (var it in allowed)
                {
                    string? why = InUseCheck.LiveBusyFile(it.Path, exes, batch);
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
            TbInfo.Text = LanguageManager.Format("InUseCheckFailed", ex.Message);
            return;
        }
        finally
        {
            BtnDeleteFiles.IsEnabled = true;
        }
        if (targets.Count == 0)
        {
            TbInfo.Text = LanguageManager.Get("AllBusy");
            return;
        }
        var ok = System.Windows.MessageBox.Show(
            LanguageManager.Format("DeleteConfirm", targets.Count, FolderItem.Human(targets.Sum(i => i.SizeBytes))) +
            (outside > 0 ? $" ({outside} {LanguageManager.Get("OutsideAllowedRange")})" : "") +
            (blocked.Count > 0
                ? LanguageManager.Format("DeleteConfirmExcluded", blocked.Count) +
                  (reasons.Count > 0 ? "\n - " + string.Join("\n - ", reasons) : "")
                : ""),
            LanguageManager.Get("ConfirmTitle"), MessageBoxButton.YesNo, MessageBoxImage.Warning);
        if (ok != MessageBoxResult.Yes) return;

        int done = 0;
        var errors = new List<string>();
        using (var conn = new SqliteConnection($"Data Source={_dbPath};Mode=ReadWrite"))
        {
            conn.Open();
            foreach (var it in targets)
            {
                try
                {
                    bool existed = File.Exists(it.Path);
                    if (existed) MainWindow.Recycle(it.Path, isDir: false);
                    if (existed && File.Exists(it.Path))
                    {
                        errors.Add($"{it.Path} {LanguageManager.Get("RecycleIncomplete")}");
                        continue;
                    }
                    using var cmd = conn.CreateCommand();
                    cmd.CommandText = """
                        UPDATE files SET is_present=0 WHERE id=$fid;
                        DELETE FROM old_file_snapshot_items WHERE snapshot_id=$sid AND file_id=$fid;
                        INSERT INTO recycled_items(path,size_bytes,recycled_at,folder_id)
                        VALUES($path,$size,datetime('now','localtime'),NULL);
                        """;
                    cmd.Parameters.AddWithValue("$fid", it.FileId);
                    cmd.Parameters.AddWithValue("$sid", _currentSnapshotId);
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
        }
        var remaining = (Grid.ItemsSource as List<StaleFileItem> ?? new List<StaleFileItem>())
            .Where(i => !targets.Any(t => t.FileId == i.FileId && t.Path == i.Path)).ToList();
        Grid.ItemsSource = remaining;
        _displayTotal = Math.Max(0, _displayTotal - done);
        TbInfo.Text = LanguageManager.Format("InfoShownTotal", remaining.Count, _displayTotal, FolderItem.Human(remaining.Sum(i => i.SizeBytes))) +
                      (_currentSnapshotId > 0 ? $" · #{_currentSnapshotId}" : "") +
                      (done > 0 ? " · " + LanguageManager.Format("RecycledCount", done) : "") +
                      (errors.Count > 0 ? LanguageManager.Format("ErrorsSummary", errors.Count, errors[0]) : "");
    }

    private void Grid_MouseDoubleClick(object sender, MouseButtonEventArgs e)
    {
        if (Grid.SelectedItem is StaleFileItem it && File.Exists(it.Path))
            Process.Start(new ProcessStartInfo("explorer.exe", $"/select,\"{it.Path}\"") { UseShellExecute = true });
    }
}
