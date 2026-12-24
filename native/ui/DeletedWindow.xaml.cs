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
                        Kind = LanguageManager.Get("KindRecycle"),
                        Path = r.IsDBNull(0) ? "" : r.GetString(0),
                        Size = r.IsDBNull(1) ? "" : FolderItem.Human(r.GetInt64(1)),
                        Time = r.IsDBNull(2) ? "" : r.GetString(2),
                        Note = LanguageManager.Get("NoteRestorable"),
                    });
            }
            using (var cmd = conn.CreateCommand())
            {
                cmd.CommandText = "SELECT path, size_bytes, last_seen_at FROM folders WHERE is_present=0 ORDER BY last_seen_at DESC LIMIT 500";
                using var r = cmd.ExecuteReader();
                while (r.Read())
                    items.Add(new DeletedItem
                    {
                        Kind = LanguageManager.Get("KindMissingFolder"),
                        Path = r.IsDBNull(0) ? "" : r.GetString(0),
                        Size = r.IsDBNull(1) ? "" : FolderItem.Human(r.GetInt64(1)),
                        Time = r.IsDBNull(2) ? "" : r.GetString(2),
                        Note = LanguageManager.Get("NoteLastSeen"),
                    });
            }
        }
        catch (Exception ex)
        {
            TbInfo.Text = LanguageManager.Format("DbReadFailed", ex.Message);
        }
        Grid.ItemsSource = items;
        TbInfo.Text = LanguageManager.Format("ItemsCount", items.Count);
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
