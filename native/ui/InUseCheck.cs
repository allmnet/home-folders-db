using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

namespace HomeCleanupUi;

// 삭제 직전 실시간 사용 여부 확인.
// DB 의 in_use_now 는 마지막 스캔 시점 값이라 몇 시간 전일 수 있다.
public static class InUseCheck
{
    public static List<(int Pid, string Exe)> RunningExes()
    {
        var list = new List<(int, string)>();
        foreach (var p in Process.GetProcesses())
        {
            try
            {
                string? f = p.MainModule?.FileName;
                if (!string.IsNullOrEmpty(f)) list.Add((p.Id, f));
            }
            catch
            {
                // 권한이 없는 시스템 프로세스는 건너뛴다 (Restart Manager 검사가 보완)
            }
            finally
            {
                p.Dispose();
            }
        }
        return list;
    }

    // 대상 폴더 안에서 실행 중인 exe, 또는 그 안의 파일을 열고 있는 프로세스가 있으면 이유를 돌려준다.
    public static string? LiveBusy(FolderItem it, List<(int Pid, string Exe)> exes)
    {
        string root = it.Path.TrimEnd('\\');
        foreach (var (pid, exe) in exes)
            if (IsUnder(exe, root)) return LanguageManager.Format("RunningExeFmt", Path.GetFileName(exe), pid);
        var files = SampleFiles(root, 200);
        if (files.Count == 0) return null;
        var users = RmUsers(files);
        return users.Count > 0 ? LanguageManager.Format("FileInUseFmt", string.Join(", ", users.Take(5))) : null;
    }

    // 개별 파일이 지금 사용 중인지 (실행 중인 exe 자체이거나, 선택한 파일들을 열어 둔 프로세스가 있는지)
    public static string? LiveBusyFile(string filePath, List<(int Pid, string Exe)> exes, List<string> batch)
    {
        foreach (var (pid, exe) in exes)
            if (string.Equals(exe, filePath, StringComparison.OrdinalIgnoreCase))
                return LanguageManager.Format("RunningExeFmt", Path.GetFileName(exe), pid);
        var users = RmUsers(batch);
        return users.Count > 0 ? LanguageManager.Format("FileInUseFmt", string.Join(", ", users.Take(5))) : null;
    }

    private static bool IsUnder(string path, string root) =>
        path.Equals(root, StringComparison.OrdinalIgnoreCase) ||
        path.StartsWith(root + "\\", StringComparison.OrdinalIgnoreCase);

    // 대상 폴더에서 최대 max 개 파일만 BFS 로 모은다 (정션/reparse point 는 건너뜀)
    private static List<string> SampleFiles(string root, int max)
    {
        var result = new List<string>();
        if (!Directory.Exists(root)) return result;
        var dirs = new Queue<string>();
        dirs.Enqueue(root);
        while (dirs.Count > 0 && result.Count < max)
        {
            string dir = dirs.Dequeue();
            try
            {
                foreach (var f in Directory.EnumerateFiles(dir))
                {
                    result.Add(f);
                    if (result.Count >= max) break;
                }
                foreach (var d in Directory.EnumerateDirectories(dir))
                {
                    try
                    {
                        if ((File.GetAttributes(d) & FileAttributes.ReparsePoint) != 0) continue;
                    }
                    catch
                    {
                        continue;
                    }
                    dirs.Enqueue(d);
                }
            }
            catch
            {
                // 접근할 수 없는 하위 폴더는 건너뛴다
            }
        }
        return result;
    }

    // Restart Manager: 주어진 파일들을 열고 있는 프로세스 이름 목록
    private static List<string> RmUsers(List<string> files)
    {
        var users = new List<string>();
        uint session = 0;
        var key = new StringBuilder(33);
        if (RmStartSession(out session, 0, key) != 0) return users;
        try
        {
            if (RmRegisterResources(session, (uint)files.Count, files.ToArray(), 0, null, 0, null) != 0)
                return users;
            uint needed = 0, count = 0, reason = 0;
            int rc = RmGetList(session, out needed, ref count, null, out reason);
            if (rc != 234 || needed == 0) return users; // ERROR_MORE_DATA
            var info = new RM_PROCESS_INFO[needed];
            count = needed;
            if (RmGetList(session, out needed, ref count, info, out reason) != 0) return users;
            for (int i = 0; i < count; i++)
            {
                string name = info[i].strAppName;
                if (string.IsNullOrWhiteSpace(name)) name = "pid " + info[i].Process.dwProcessId;
                if (!users.Contains(name)) users.Add(name);
            }
        }
        finally
        {
            RmEndSession(session);
        }
        return users;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct RM_UNIQUE_PROCESS
    {
        public int dwProcessId;
        public System.Runtime.InteropServices.ComTypes.FILETIME ProcessStartTime;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct RM_PROCESS_INFO
    {
        public RM_UNIQUE_PROCESS Process;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)]
        public string strAppName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)]
        public string strServiceShortName;
        public int ApplicationType;
        public uint AppStatus;
        public uint TSSessionId;
        [MarshalAs(UnmanagedType.Bool)]
        public bool bRestartable;
    }

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    private static extern int RmStartSession(out uint pSessionHandle, uint dwSessionFlags, StringBuilder strSessionKey);

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    private static extern int RmRegisterResources(uint pSessionHandle, uint nFiles, string[] rgsFilenames,
        uint nApplications, [In] RM_UNIQUE_PROCESS[]? rgApplications, uint nServices, string[]? rgsServiceNames);

    [DllImport("rstrtmgr.dll")]
    private static extern int RmGetList(uint dwSessionHandle, out uint pnProcInfoNeeded, ref uint pnProcInfo,
        [In, Out] RM_PROCESS_INFO[]? rgAffectedApps, out uint lpdwRebootReasons);

    [DllImport("rstrtmgr.dll")]
    private static extern int RmEndSession(uint pSessionHandle);
}
