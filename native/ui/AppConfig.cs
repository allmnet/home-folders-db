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
    public const string RunValue = "home-usage";       // (레거시) 수집기 로그온 자동시작 — 더 이상 쓰지 않고 정리만 한다
    public const string UiRunValue = "HomeCleanupUi";  // UI 트레이 자동 실행 (--tray)

    public string DbPath { get; set; } = "";
    public string Root { get; set; } = "";
    public string LogPath { get; set; } = "";
    public bool UsageDetail { get; set; }
    public List<string> Excludes { get; } = new();
    // 하위 폴더 트리 추적(기본 %LOCALAPPDATA%\copilot 아래 모든 폴더) + opt-in 개별 파일 추적
    public bool SubtreeEnabled { get; set; } = true;
    public bool TrackFiles { get; set; }
    // Home 전체 파일 인벤토리 + 접근한 파일의 사용 기록
    public bool TrackAllFiles { get; set; }
    // Home 프로젝트 하위 재생성 디렉터리 / dot 폴더 하위 디렉터리 행 최소 크기(MB). 0 = 크기 무관 전부 추적
    public long SubdirMinMb { get; set; } = 10;
    public long DotSubdirMinMb { get; set; } = 1;
    // UI 언어: "en"(기본) | "ko"
    public string UiLanguage { get; set; } = "en";
    public List<string> Subtrees { get; } = new();

    // UI 필터 상태 (창을 닫아도 유지)
    public int FilterDays { get; set; } = 90;
    public int FilterMinMb { get; set; } = 10;
    public bool FilterStale { get; set; } = true;
    public bool FilterOrphanOnly { get; set; }
    public bool FilterExcludeInUse { get; set; } = true;
    public string FilterSearch { get; set; } = "";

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
                case "log": cfg.LogPath = Environment.ExpandEnvironmentVariables(val); break;
                case "usage_detail": cfg.UsageDetail = val is "1" or "true" or "True"; break;
                case "subtree_enabled": cfg.SubtreeEnabled = val is "1" or "true" or "True"; break;
                case "track_files": cfg.TrackFiles = val is "1" or "true" or "True"; break;
                case "track_all_files": cfg.TrackAllFiles = val is "1" or "true" or "True"; break;
                case "subdir_min_mb": if (long.TryParse(val, out long smin)) cfg.SubdirMinMb = Math.Max(0, smin); break;
                case "dot_subdir_min_mb": if (long.TryParse(val, out long dmin)) cfg.DotSubdirMinMb = Math.Max(0, dmin); break;
                case "ui_language": cfg.UiLanguage = LanguageManager.Normalize(val); break;
                case "subtree": cfg.Subtrees.Add(Environment.ExpandEnvironmentVariables(val)); break;
                case "exclude": cfg.Excludes.Add(Environment.ExpandEnvironmentVariables(val)); break;
                case "filter_days": cfg.FilterDays = int.TryParse(val, out var fd) ? fd : cfg.FilterDays; break;
                case "filter_min_mb": cfg.FilterMinMb = int.TryParse(val, out var fm) ? fm : cfg.FilterMinMb; break;
                case "filter_stale": cfg.FilterStale = val is "1" or "true"; break;
                case "filter_orphan_only": cfg.FilterOrphanOnly = val is "1" or "true"; break;
                case "filter_exclude_in_use": cfg.FilterExcludeInUse = val is "1" or "true"; break;
                case "filter_search": cfg.FilterSearch = val; break;
            }
        }
        return cfg;
    }

    public void Save(string? path = null)
    {
        path ??= ConfigPath;
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        var lines = new List<string> { "# home-usage / home-cleanup-ui shared config", $"db={DbPath}" };
        if (!string.IsNullOrWhiteSpace(Root)) lines.Add($"root={Root}");
        if (!string.IsNullOrWhiteSpace(LogPath)) lines.Add($"log={LogPath}");
        lines.Add($"usage_detail={(UsageDetail ? 1 : 0)}");
        lines.Add($"subtree_enabled={(SubtreeEnabled ? 1 : 0)}");
        lines.Add($"track_files={(TrackFiles ? 1 : 0)}");
        lines.Add($"track_all_files={(TrackAllFiles ? 1 : 0)}");
        lines.Add($"subdir_min_mb={SubdirMinMb}");
        lines.Add($"dot_subdir_min_mb={DotSubdirMinMb}");
        lines.Add($"ui_language={UiLanguage}");
        foreach (var s in Subtrees.Distinct(StringComparer.OrdinalIgnoreCase))
            lines.Add($"subtree={s}");
        foreach (var e in Excludes.Distinct(StringComparer.OrdinalIgnoreCase))
            lines.Add($"exclude={e}");
        lines.Add($"filter_days={FilterDays}");
        lines.Add($"filter_min_mb={FilterMinMb}");
        lines.Add($"filter_stale={(FilterStale ? 1 : 0)}");
        lines.Add($"filter_orphan_only={(FilterOrphanOnly ? 1 : 0)}");
        lines.Add($"filter_exclude_in_use={(FilterExcludeInUse ? 1 : 0)}");
        lines.Add($"filter_search={FilterSearch}");
        File.WriteAllLines(path, lines);
    }

    // ---------------------------------------------------------------- 자동 시작 (HKCU Run)
    // 수집기 로그온 자동시작(레거시)은 정리만 한다.
    public static void ClearLegacyAutostart()
    {
        using var key = Registry.CurrentUser.OpenSubKey(RunKey, writable: true);
        key?.DeleteValue(RunValue, throwOnMissingValue: false);
    }

    // UI 트레이 자동 실행: "home-cleanup-ui.exe" --tray
    public static string UiExePath
    {
        get
        {
            string? p = Environment.ProcessPath;
            if (!string.IsNullOrEmpty(p) &&
                !Path.GetFileNameWithoutExtension(p).Equals("dotnet", StringComparison.OrdinalIgnoreCase))
                return p;
            return Path.Combine(AppContext.BaseDirectory, "home-cleanup-ui.exe");
        }
    }

    public static string? GetUiAutostartCommand() =>
        Registry.CurrentUser.OpenSubKey(RunKey)?.GetValue(UiRunValue) as string;

    public static bool IsUiAutostartEnabled => !string.IsNullOrEmpty(GetUiAutostartCommand());

    public static void SetUiAutostart(bool on)
    {
        using var key = Registry.CurrentUser.CreateSubKey(RunKey, writable: true);
        if (on)
            key.SetValue(UiRunValue, $"\"{UiExePath}\" --tray");
        else
            key.DeleteValue(UiRunValue, throwOnMissingValue: false);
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
        if (cmd is not ("--print-config" or "--set-ui-autostart" or "--set-service" or "--add-exclude" or "--remove-exclude"
                       or "--set-usage-detail" or "--set-track-files" or "--set-track-all-files" or "--set-ui-language" or "--set-subtree" or "--set-db" or "--mcp" or "--service-status"))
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
                Console.WriteLine($"subtree_enabled={(cfg.SubtreeEnabled ? 1 : 0)}");
                Console.WriteLine($"track_files={(cfg.TrackFiles ? 1 : 0)}");
                Console.WriteLine($"track_all_files={(cfg.TrackAllFiles ? 1 : 0)}");
                Console.WriteLine($"subdir_min_mb={cfg.SubdirMinMb}");
                Console.WriteLine($"dot_subdir_min_mb={cfg.DotSubdirMinMb}");
                Console.WriteLine($"ui_language={cfg.UiLanguage}");
                foreach (var s in cfg.Subtrees) Console.WriteLine($"subtree={s}");
                foreach (var e in cfg.Excludes) Console.WriteLine($"exclude={e}");
                Console.WriteLine($"ui_autostart={AppConfig.GetUiAutostartCommand() ?? "(off)"}");
                Console.WriteLine($"legacy_collector_autostart={(Registry.CurrentUser.OpenSubKey(AppConfig.RunKey)?.GetValue(AppConfig.RunValue) as string) ?? "(none)"}");
                Console.WriteLine($"ui_exe={AppConfig.UiExePath}");
                Console.WriteLine($"mcp_home_db={(McpConfig.IsEnabled() ? "on" : "off")}");
                Console.WriteLine($"service_installed={(ServiceControl.Exists() ? "yes" : "no")}");
                break;
            case "--mcp":
            {
                bool on = args[1] is "on" or "1" or "true";
                Console.WriteLine(McpConfig.SetEnabled(on, McpConfig.FindHomeDbExe(), cfg.DbPath));
                break;
            }
            case "--service-status":
                Console.WriteLine($"service_installed={(ServiceControl.Exists() ? "yes" : "no")}");
                break;
            case "--set-ui-autostart":
            {
                bool on = args[1] is "on" or "1" or "true";
                AppConfig.SetUiAutostart(on);
                Console.WriteLine($"ui_autostart={AppConfig.GetUiAutostartCommand() ?? "(off)"}");
                break;
            }
            case "--set-service":
            {
                bool on = args[1] is "on" or "1" or "true";
                string exe = AppConfig.FindCollectorExe();
                // 서비스 하나로 통일: 레거시 수집기 로그온 자동시작은 정리한다
                AppConfig.ClearLegacyAutostart();
                // 서비스를 켤 때는 트레이 UI도 로그온 시 자동 실행되게 한다 (트레이 아이콘 표시)
                if (on) AppConfig.SetUiAutostart(true);
                ServiceControl.SetInstalled(on, exe, cfg.DbPath);
                Console.WriteLine($"service={(on ? "on" : "off")} exe={exe} (UAC approval required)");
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
            case "--set-track-files":
                cfg.TrackFiles = args[1] is "1" or "on" or "true";
                cfg.Save();
                Console.WriteLine($"track_files={(cfg.TrackFiles ? 1 : 0)}");
                break;
            case "--set-track-all-files":
                cfg.TrackAllFiles = args[1] is "1" or "on" or "true";
                cfg.Save();
                Console.WriteLine($"track_all_files={(cfg.TrackAllFiles ? 1 : 0)}");
                break;
            case "--set-ui-language":
                cfg.UiLanguage = LanguageManager.Normalize(args[1]);
                cfg.Save();
                Console.WriteLine($"ui_language={cfg.UiLanguage}");
                break;
            case "--set-subtree":
                cfg.SubtreeEnabled = args[1] is "1" or "on" or "true";
                cfg.Save();
                Console.WriteLine($"subtree_enabled={(cfg.SubtreeEnabled ? 1 : 0)}");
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
