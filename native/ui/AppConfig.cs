using Microsoft.Win32;
using System.IO;
using System.Runtime.InteropServices;

namespace HomeCleanupUi;

/// <summary>
/// 수집기(C++)와 UI(C#)가 공유하는 설정. 형식은 ini (key=value, UTF-8).
/// 기본 위치: %LOCALAPPDATA%\home-folders-db\home-usage.ini
/// </summary>
public class AppConfig
{
    public const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
    public const string RunValue = "home-usage";

    public string DbPath { get; set; } = "";
    public string Root { get; set; } = "";
    public bool UsageDetail { get; set; }
    public List<string> Excludes { get; } = new();

    public static string DefaultConfigPath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "home-folders-db", "home-usage.ini");

    public static string ConfigPath { get; set; } = DefaultConfigPath;

    public static AppConfig Load(string? path = null)
    {
        path ??= ConfigPath;
        var cfg = new AppConfig();
        if (!File.Exists(path)) return cfg;
        foreach (var raw in File.ReadAllLines(path))
        {
            string line = raw.Trim();
            if (line.Length == 0 || line.StartsWith('#') || line.StartsWith(';')) continue;
            int eq = line.IndexOf('=');
            if (eq <= 0) continue;
            string key = line[..eq].Trim().ToLowerInvariant();
            string val = line[(eq + 1)..].Trim();
            switch (key)
            {
                case "db": cfg.DbPath = Environment.ExpandEnvironmentVariables(val); break;
                case "root": cfg.Root = Environment.ExpandEnvironmentVariables(val); break;
                case "usage_detail": cfg.UsageDetail = val is "1" or "true" or "True"; break;
                case "exclude": cfg.Excludes.Add(Environment.ExpandEnvironmentVariables(val)); break;
            }
        }
        return cfg;
    }

    public void Save(string? path = null)
    {
        path ??= ConfigPath;
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        var lines = new List<string> { "# home-usage / home-cleanup-ui 공유 설정", $"db={DbPath}" };
        if (!string.IsNullOrWhiteSpace(Root)) lines.Add($"root={Root}");
        lines.Add($"usage_detail={(UsageDetail ? 1 : 0)}");
        foreach (var e in Excludes.Distinct(StringComparer.OrdinalIgnoreCase))
            lines.Add($"exclude={e}");
        File.WriteAllLines(path, lines);
    }

    // ---------------------------------------------------------------- 자동 시작 (HKCU Run)
    public static string? GetAutostartCommand() =>
        Registry.CurrentUser.OpenSubKey(RunKey)?.GetValue(RunValue) as string;

    public static bool IsAutostartEnabled => !string.IsNullOrEmpty(GetAutostartCommand());

    public static void SetAutostart(bool on, string collectorExe, string? dbPath)
    {
        using var key = Registry.CurrentUser.CreateSubKey(RunKey, writable: true);
        if (on)
        {
            string cmd = $"\"{collectorExe}\" --hide";
            if (!string.IsNullOrWhiteSpace(dbPath)) cmd += $" --db \"{dbPath}\"";
            key.SetValue(RunValue, cmd);
        }
        else
        {
            key.DeleteValue(RunValue, throwOnMissingValue: false);
        }
    }

    public static string FindCollectorExe()
    {
        // UI exe 기준 상대 탐색: native\ui\bin\Release\net8.0-windows -> native\core\build\Release
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (int i = 0; i < 8 && dir != null; i++, dir = dir.Parent)
        {
            string candidate = Path.Combine(dir.FullName, "core", "build", "Release", "home-usage.exe");
            if (File.Exists(candidate)) return candidate;
        }
        return "";
    }
}

/// <summary>UI exe의 숨은 CLI 모드 (자동화/테스트용). 예: --set-autostart on</summary>
public static class Cli
{
    [DllImport("kernel32.dll")]
    private static extern bool AttachConsole(uint pid);
    [DllImport("kernel32.dll")]
    private static extern bool AllocConsole();

    public static bool TryHandle(string[] args)
    {
        if (args.Length == 0) return false;
        string cmd = args[0].ToLowerInvariant();
        if (cmd is not ("--print-config" or "--set-autostart" or "--add-exclude" or "--remove-exclude"
                       or "--set-usage-detail" or "--set-db"))
            return false;
        if (!AttachConsole(unchecked((uint)-1))) AllocConsole();
        for (int i = 0; i + 1 < args.Length; i++)
            if (args[i] == "--config") AppConfig.ConfigPath = args[i + 1];
        var cfg = AppConfig.Load();
        switch (cmd)
        {
            case "--print-config":
                Console.WriteLine($"path={AppConfig.ConfigPath}");
                Console.WriteLine($"db={cfg.DbPath}");
                Console.WriteLine($"usage_detail={(cfg.UsageDetail ? 1 : 0)}");
                foreach (var e in cfg.Excludes) Console.WriteLine($"exclude={e}");
                Console.WriteLine($"autostart={AppConfig.GetAutostartCommand() ?? "(off)"}");
                break;
            case "--set-autostart":
            {
                bool on = args[1] is "on" or "1" or "true";
                string exe = AppConfig.FindCollectorExe();
                AppConfig.SetAutostart(on, exe, cfg.DbPath);
                Console.WriteLine($"autostart={(on ? "on" : "off")} exe={exe}");
                break;
            }
            case "--add-exclude":
                cfg.Excludes.Add(args[1]);
                cfg.Save();
                Console.WriteLine($"added exclude={args[1]}");
                break;
            case "--remove-exclude":
                cfg.Excludes.RemoveAll(e => string.Equals(e, args[1], StringComparison.OrdinalIgnoreCase));
                cfg.Save();
                Console.WriteLine($"removed exclude={args[1]}");
                break;
            case "--set-usage-detail":
                cfg.UsageDetail = args[1] is "1" or "on" or "true";
                cfg.Save();
                Console.WriteLine($"usage_detail={(cfg.UsageDetail ? 1 : 0)}");
                break;
            case "--set-db":
                cfg.DbPath = args[1];
                cfg.Save();
                Console.WriteLine($"db={cfg.DbPath}");
                break;
        }
        Console.Out.Flush();
        return true;
    }
}
