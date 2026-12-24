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
}

// 개별 파일 추적(track_files) 결과에서 "N일 이상 접근이 없는 파일"을 보여주는 창.
// 마지막 활동 = 프로그램 사용 기록 중 최근 시각, 없으면 수정 시각.
public partial class StaleFilesWindow : Window
{
    private readonly string _dbPath;

    public StaleFilesWindow(string dbPath)
    {
        InitializeComponent();
        _dbPath = dbPath;
        LoadData();
    }

    private static string FmtAge(string? iso)
    {
        if (string.IsNullOrEmpty(iso)) return "-";
        if (!DateTimeOffset.TryParse(iso, out var t)) return iso;
        int days = Math.Max((int)(DateTimeOffset.Now - t).TotalDays, 0);
        return $"{t:yyyy-MM-dd} ({LanguageManager.Format("DaysAgo", days)})";
    }

    private void LoadData()
    {
        if (!int.TryParse(TbDays.Text, out int days) || days <= 0) days = 90;
        long minBytes = long.TryParse(TbMinMb.Text, out long mb) && mb > 0 ? mb * 1024 * 1024 : 0;
        var items = new List<StaleFileItem>();
        try
        {
            using var conn = new SqliteConnection($"Data Source={_dbPath};Mode=ReadOnly");
            conn.Open();
            using var cmd = conn.CreateCommand();
            // native/db query.cpp 의 stale_files 와 같은 기준
            cmd.CommandText = """
                SELECT fi.id, fi.path, fi.name, fi.size_bytes, fi.mtime,
                       (SELECT max(COALESCE(u.last_seen_at, u.first_seen_at)) FROM program_file_usage u WHERE u.file_id=fi.id) AS last_used_at,
                       (SELECT sum(u.hits) FROM program_file_usage u WHERE u.file_id=fi.id) AS hits,
                       (SELECT group_concat(p.name, ', ') FROM program_file_usage u JOIN programs p ON p.id=u.program_id WHERE u.file_id=fi.id) AS used_by,
                       COALESCE((SELECT max(COALESCE(u.last_seen_at, u.first_seen_at)) FROM program_file_usage u WHERE u.file_id=fi.id), fi.mtime) AS last_activity_at
                FROM files fi
                WHERE fi.is_present=1
                  AND julianday(COALESCE((SELECT max(COALESCE(u.last_seen_at, u.first_seen_at)) FROM program_file_usage u WHERE u.file_id=fi.id), fi.mtime)) < julianday('now', $days)
                  AND fi.size_bytes >= $min
                ORDER BY julianday(last_activity_at) ASC, fi.size_bytes DESC
                LIMIT 5000
                """;
            cmd.Parameters.AddWithValue("$days", $"-{days} days");
            cmd.Parameters.AddWithValue("$min", minBytes);
            using var r = cmd.ExecuteReader();
            while (r.Read())
            {
                string mtimeText = FmtAge(r.IsDBNull(4) ? null : r.GetString(4));
                // 사용 기록이 없으면 수정 시각을 활동으로 가장하지 않고 구분해서 표시한다
                string activityText = r.IsDBNull(5)
                    ? LanguageManager.Get("NoObservation")
                    : FmtAge(r.GetString(5));
                items.Add(new StaleFileItem
                {
                    FileId = r.GetInt64(0),
                    Path = r.GetString(1),
                    Name = r.GetString(2),
                    SizeBytes = r.GetInt64(3),
                    Mtime = mtimeText,
                    LastActivity = activityText,
                    UsedBy = r.IsDBNull(7) ? "" : r.GetString(7),
                    Hits = r.IsDBNull(6) ? "" : r.GetInt64(6).ToString(),
                });
            }
            Grid.ItemsSource = items;
            long total = items.Count;
            using (var cmdCount = conn.CreateCommand())
            {
                cmdCount.CommandText = """
                    SELECT count(*) FROM files fi
                    WHERE fi.is_present=1
                      AND julianday(COALESCE((SELECT max(COALESCE(u.last_seen_at, u.first_seen_at)) FROM program_file_usage u WHERE u.file_id=fi.id), fi.mtime)) < julianday('now', $days)
                      AND fi.size_bytes >= $min
                    """;
                cmdCount.Parameters.AddWithValue("$days", $"-{days} days");
                cmdCount.Parameters.AddWithValue("$min", minBytes);
                total = Convert.ToInt64(cmdCount.ExecuteScalar() ?? items.Count);
            }
            TbInfo.Text = LanguageManager.Format("InfoShownTotal", items.Count, total, FolderItem.Human(items.Sum(i => i.SizeBytes)));
        }
        catch (Exception ex)
        {
            Grid.ItemsSource = items;
            TbInfo.Text = LanguageManager.Format("DbReadFailed", ex.Message);
        }
    }

    private void Refresh_Click(object sender, RoutedEventArgs e) => LoadData();

    private void Grid_MouseDoubleClick(object sender, MouseButtonEventArgs e)
    {
        if (Grid.SelectedItem is StaleFileItem it && File.Exists(it.Path))
            Process.Start(new ProcessStartInfo("explorer.exe", $"/select,\"{it.Path}\"") { UseShellExecute = true });
    }
}
