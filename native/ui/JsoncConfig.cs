using System.Diagnostics;
using System.IO;
using System.Text;

namespace HomeCleanupUi;

/// <summary>
/// 주석이 있는 JSONC(OpenCode opencode.jsonc)를 가능한 한 보존하며 최소 수정한다.
/// 문자열과 // /* */ 주석을 인식하는 스캐너로 오브젝트/값 범위를 찾는다.
/// </summary>
public static class Jsonc
{
    public static int Skip(string s, int i, int end)
    {
        while (i < end)
        {
            char c = s[i];
            if (char.IsWhiteSpace(c)) { i++; continue; }
            if (c == '/' && i + 1 < end && s[i + 1] == '/')
            {
                while (i < end && s[i] != '\n') i++;
                continue;
            }
            if (c == '/' && i + 1 < end && s[i + 1] == '*')
            {
                int close = s.IndexOf("*/", i + 2, StringComparison.Ordinal);
                i = close < 0 || close + 2 > end ? end : close + 2;
                continue;
            }
            break;
        }
        return i;
    }

    public static int StringEnd(string s, int i, int end)
    {
        for (int j = i + 1; j < end; j++)
        {
            if (s[j] == '\\') { j++; continue; }
            if (s[j] == '"') return j + 1;
        }
        return end;
    }

    public static int MatchBracket(string s, int i, int end)
    {
        char open = s[i];
        char close = open == '{' ? '}' : ']';
        int depth = 0;
        for (int j = i; j < end; j++)
        {
            int k = Skip(s, j, end);
            if (k != j) { j = k; if (j >= end) break; }
            char c = s[j];
            if (c == '"') { j = StringEnd(s, j, end) - 1; continue; }
            if (c == open) depth++;
            else if (c == close && --depth == 0) return j;
        }
        return end - 1;
    }

    public static int ValueEnd(string s, int i, int end)
    {
        if (i >= end) return end;
        char c = s[i];
        if (c == '{' || c == '[') return MatchBracket(s, i, end) + 1;
        if (c == '"') return StringEnd(s, i, end);
        int j = i;
        while (j < end && s[j] != ',' && s[j] != '}' && s[j] != ']' && s[j] != '\n' &&
               !(s[j] == '/' && j + 1 < end && (s[j + 1] == '/' || s[j + 1] == '*')))
            j++;
        return j;
    }

    /// <summary>오브젝트 objStart..objEnd 안에서 최상위 멤버 key 를 찾는다.</summary>
    public static (int keyStart, int valueStart, int valueEnd)? FindMember(string s, int objStart, int objEnd, string key)
    {
        int i = Skip(s, objStart + 1, objEnd);
        while (i < objEnd && s[i] != '}')
        {
            if (s[i] != '"') { i = Skip(s, i + 1, objEnd); continue; }
            int keyEnd = StringEnd(s, i, objEnd);
            string k = Unescape(s.Substring(i + 1, keyEnd - i - 2));
            int colon = Skip(s, keyEnd, objEnd);
            if (colon < objEnd && s[colon] == ':')
            {
                int vStart = Skip(s, colon + 1, objEnd);
                int vEnd = ValueEnd(s, vStart, objEnd);
                if (k == key) return (i, vStart, vEnd);
                i = Skip(s, vEnd, objEnd);
                if (i < objEnd && s[i] == ',') i = Skip(s, i + 1, objEnd);
            }
            else
            {
                i = keyEnd;
            }
        }
        return null;
    }

    public static string Unescape(string s) => s.Replace("\\\"", "\"").Replace("\\\\", "\\");

    public static string Escape(string s) => s.Replace("\\", "\\\\").Replace("\"", "\\\"");
}

/// <summary>OpenCode 설정에서 이 DB 의 MCP 서버(home-db)를 켜고 끈다.</summary>
public static class McpConfig
{
    public static string ConfigPath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".config", "opencode", "opencode.jsonc");

    public static string FindHomeDbExe()
    {
        // MSIX 등으로 UI 와 함께 배포된 경우 같은 폴더에 있다
        string local = Path.Combine(AppContext.BaseDirectory, "home-db.exe");
        if (File.Exists(local)) return local;
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (int i = 0; i < 8 && dir != null; i++, dir = dir.Parent)
        {
            string candidate = Path.Combine(dir.FullName, "db", "build", "Release", "home-db.exe");
            if (File.Exists(candidate)) return candidate;
        }
        return "";
    }

    public static bool IsEnabled()
    {
        if (!File.Exists(ConfigPath)) return false;
        string s = File.ReadAllText(ConfigPath);
        int root = Jsonc.Skip(s, 0, s.Length);
        if (root >= s.Length || s[root] != '{') return false;
        int rootEnd = Jsonc.MatchBracket(s, root, s.Length);
        var mcp = Jsonc.FindMember(s, root, rootEnd, "mcp");
        if (mcp is null) return false;
        var entry = Jsonc.FindMember(s, mcp.Value.valueStart, mcp.Value.valueEnd, "home-db");
        if (entry is null) return false;
        var enabled = Jsonc.FindMember(s, entry.Value.valueStart, entry.Value.valueEnd, "enabled");
        if (enabled is null) return true; // enabled 미지정 = 기본 활성으로 간주
        string val = s.Substring(enabled.Value.valueStart, enabled.Value.valueEnd - enabled.Value.valueStart).Trim();
        return val != "false";
    }

    public static string SetEnabled(bool on, string homeDbExe, string dbPath)
    {
        if (!File.Exists(ConfigPath)) return LanguageManager.Format("McpConfigMissing", ConfigPath);
        if (on && (homeDbExe.Length == 0 || !File.Exists(homeDbExe))) return LanguageManager.Get("McpExeNotFound");
        string s = File.ReadAllText(ConfigPath);
        int root = Jsonc.Skip(s, 0, s.Length);
        if (root >= s.Length || s[root] != '{') return LanguageManager.Get("McpRootNotFound");
        int rootEnd = Jsonc.MatchBracket(s, root, s.Length);
        string entryJson =
            "\"home-db\": {\n" +
            "      \"type\": \"local\",\n" +
            $"      \"command\": [\"{Jsonc.Escape(homeDbExe)}\", \"mcp\", \"--db\", \"{Jsonc.Escape(dbPath)}\"],\n" +
            $"      \"enabled\": {(on ? "true" : "false")}\n" +
            "    }";

        var mcp = Jsonc.FindMember(s, root, rootEnd, "mcp");
        if (mcp is null)
        {
            if (!on) return LanguageManager.Get("McpAlreadyAbsent");
            // 루트에 mcp 오브젝트를 새로 넣는다
            string ins = $"\"mcp\": {{\n    {entryJson}\n  }},\n  ";
            s = s.Insert(root + 1, "\n  " + ins);
        }
        else
        {
            var entry = Jsonc.FindMember(s, mcp.Value.valueStart, mcp.Value.valueEnd, "home-db");
            if (entry is not null)
            {
                if (on)
                {
                    s = s.Remove(entry.Value.keyStart, entry.Value.valueEnd - entry.Value.keyStart)
                         .Insert(entry.Value.keyStart, entryJson);
                }
                else
                {
                    var enabled = Jsonc.FindMember(s, entry.Value.valueStart, entry.Value.valueEnd, "enabled");
                    if (enabled is not null)
                        s = s.Remove(enabled.Value.valueStart, enabled.Value.valueEnd - enabled.Value.valueStart)
                             .Insert(enabled.Value.valueStart, "false");
                    else
                        s = s.Insert(entry.Value.valueStart + 1, " \"enabled\": false, ");
                }
            }
            else
            {
                if (!on) return LanguageManager.Get("McpAlreadyAbsent");
                int close = mcp.Value.valueEnd - 1; // '}'
                int last = Jsonc.Skip(s, mcp.Value.valueStart + 1, close);
                // 마지막 멤버 뒤에 쉼표가 있는지 확인
                int prev = close - 1;
                while (prev > mcp.Value.valueStart && char.IsWhiteSpace(s[prev])) prev--;
                string comma = s[prev] == '{' || s[prev] == ',' ? "" : ",";
                s = s.Insert(close, comma + "\n    " + entryJson + "\n  ");
            }
        }
        File.WriteAllText(ConfigPath, s, new UTF8Encoding(false));
        return LanguageManager.Format("McpDone", on ? LanguageManager.Get("McpEnabledWord") : LanguageManager.Get("McpDisabledWord"));
    }
}

/// <summary>home-usage Windows 서비스 설치/제거 (관리자 권한은 UAC 로 요청).</summary>
public static class ServiceControl
{
    public static string StateText()
    {
        if (!Exists()) return LanguageManager.Get("SvcNotInstalled");
        return IsRunning() ? LanguageManager.Get("SvcRunning") : LanguageManager.Get("SvcStopped");
    }

    public static bool IsRunning()
    {
        try
        {
            var p = Process.Start(new ProcessStartInfo("sc.exe", "query home-usage")
            {
                UseShellExecute = false, CreateNoWindow = true,
                RedirectStandardOutput = true, RedirectStandardError = true,
            });
            if (p is null) return false;
            string output = p.StandardOutput.ReadToEnd();
            p.WaitForExit(10000);
            return output.Contains("RUNNING");
        }
        catch
        {
            return false;
        }
    }

    /// <summary>서비스 시작/중지 (관리자 권한 필요 → UAC)</summary>
    public static void StartStop(bool start)
    {
        string verb = start ? "Start-Service home-usage" : "Stop-Service home-usage -Force";
        Process.Start(new ProcessStartInfo("powershell.exe", $"-NoProfile -Command {verb}")
        {
            UseShellExecute = true, Verb = "runas",
        });
    }

    public static bool Exists()
    {
        try
        {
            var p = Process.Start(new ProcessStartInfo("sc.exe", "query home-usage")
            {
                UseShellExecute = false, CreateNoWindow = true,
                RedirectStandardOutput = true, RedirectStandardError = true,
            });
            if (p is null) return false;
            p.WaitForExit(10000);
            return p.ExitCode == 0;
        }
        catch
        {
            return false;
        }
    }

    public static void SetInstalled(bool on, string collectorExe, string dbPath)
    {
        string coreDir = Path.GetFullPath(Path.Combine(Path.GetDirectoryName(collectorExe)!, "..", ".."));
        string script = Path.Combine(coreDir, on ? "install_service.ps1" : "uninstall_service.ps1");
        if (!File.Exists(script)) throw new FileNotFoundException(LanguageManager.Get("SvcScriptNotFound"), script);
        string args = on
            ? $"-NoProfile -ExecutionPolicy Bypass -File \"{script}\" -Database \"{dbPath}\" -Exe \"{collectorExe}\""
            : $"-NoProfile -ExecutionPolicy Bypass -File \"{script}\"";
        Process.Start(new ProcessStartInfo("powershell.exe", args) { UseShellExecute = true, Verb = "runas" });
    }
}
