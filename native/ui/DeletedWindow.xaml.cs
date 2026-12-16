using Microsoft.Data.Sqlite;
using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Input;

namespace HomeCleanupUi;

public class DeletedItem
{
    public string Kind { get; init; } = "";
    public string Path { get; init; } = "";
    public string Size { get; init; } = "";
    public string Time { get; init; } = "";
    public string Note { get; init; } = "";
}

public partial class DeletedWindow : Window
{
    private readonly string _dbPath;

    public DeletedWindow(string dbPath)
    {
        InitializeComponent();
        _dbPath = dbPath;
        LoadData();
    }

    private void LoadData()
    {
        var items = new List<DeletedItem>();
        try
        {
            using var conn = new SqliteConnection($"Data Source={_dbPath};Mode=ReadOnly");
            conn.Open();
            using (var cmd = conn.CreateCommand())
            {
                cmd.CommandText = "SELECT path, size_bytes, recycled_at FROM recycled_items ORDER BY id DESC LIMIT 500";
                using var r = cmd.ExecuteReader();
                while (r.Read())
                    items.Add(new DeletedItem
                    {
                        Kind = "휴지통 이동",
                        Path = r.IsDBNull(0) ? "" : r.GetString(0),
                        Size = r.IsDBNull(1) ? "" : FolderItem.Human(r.GetInt64(1)),
                        Time = r.IsDBNull(2) ? "" : r.GetString(2),
                        Note = "복원 가능 (휴지통)",
                    });
            }
            using (var cmd = conn.CreateCommand())
            {
                cmd.CommandText = "SELECT path, size_bytes, last_seen_at FROM folders WHERE is_present=0 ORDER BY last_seen_at DESC LIMIT 500";
                using var r = cmd.ExecuteReader();
                while (r.Read())
                    items.Add(new DeletedItem
                    {
                        Kind = "사라진 폴더",
                        Path = r.IsDBNull(0) ? "" : r.GetString(0),
                        Size = r.IsDBNull(1) ? "" : FolderItem.Human(r.GetInt64(1)),
                        Time = r.IsDBNull(2) ? "" : r.GetString(2),
                        Note = "마지막으로 확인된 시각",
                    });
            }
        }
        catch (Exception ex)
        {
            TbInfo.Text = "DB 읽기 실패: " + ex.Message;
        }
        Grid.ItemsSource = items;
        TbInfo.Text = $"{items.Count}개 항목";
    }

    private void Refresh_Click(object sender, RoutedEventArgs e) => LoadData();

    private void OpenRecycle_Click(object sender, RoutedEventArgs e) =>
        Process.Start(new ProcessStartInfo("explorer.exe", "shell:RecycleBinFolder") { UseShellExecute = true });

    private void Grid_MouseDoubleClick(object sender, MouseButtonEventArgs e)
    {
        if (Grid.SelectedItem is DeletedItem it && Directory.Exists(it.Path))
            Process.Start(new ProcessStartInfo("explorer.exe", $"\"{it.Path}\"") { UseShellExecute = true });
    }
}
