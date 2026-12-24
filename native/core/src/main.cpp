// home-usage: 가벼운 파일 사용 추적기 (이벤트 구동 + SQLite 집계)
//
// 원리:
//   ReadDirectoryChangesW 로 %USERPROFILE% 변경 이벤트를 받고(유휴 시 CPU 0),
//   이벤트가 온 파일에 대해 Restart Manager 로 "이 파일을 쓰는 프로세스"를 찾아
//   (프로그램, 폴더) 쌍당 한 행으로 program_folder_usage 에 UPSERT 한다.
//
//   기본:           최초 관찰 시점 1회만 저장 (ON CONFLICT DO NOTHING)
//   --usage-detail: 같은 행의 last_seen_at 과 hits(관측 횟수)를 갱신
//
// 저부하:
//   IDLE_PRIORITY_CLASS + EcoQoS(Power Throttling) + 배치 단위 처리/휴면
//
// 사용:
//   home-usage.exe --db data\home_folders.db [--root %USERPROFILE%]
//                  [--usage-detail] [--runtime 초] [--interval 초] [--verbose]

#include <windows.h>
#include <evntrace.h>
#include <tdh.h>

#include <deque>
#include <mutex>
#include <share.h>
#include <thread>
#include <unordered_set>

// ------------------------------------------------------------------ Restart Manager 선언
// 일부 Windows SDK 설치에는 rstrtmgr.h 가 빠져 있어 필요한 부분만 직접 선언한다
// (rstrtmgr.lib 은 SDK 에 있고 rstrtmgr.dll 은 시스템에 있다).
#define RM_MAX_APP_NAME 255
#define RM_MAX_SVC_NAME 63
#define RM_SESSION_KEY_LEN (RM_MAX_APP_NAME + RM_MAX_SVC_NAME)

struct RM_UNIQUE_PROCESS {
    DWORD dwProcessId;
    FILETIME ProcessStartTime;
};

enum RM_APP_TYPE {
    RmUnknownApp = 0,
    RmMainWindow = 1,
    RmOtherWindow = 2,
    RmService = 3,
    RmExplorer = 4,
    RmConsole = 5,
    RmCritical = 1000
};

struct RM_PROCESS_INFO {
    RM_UNIQUE_PROCESS Process;
    WCHAR strAppName[RM_MAX_APP_NAME + 1];
    WCHAR strServiceShortName[RM_MAX_SVC_NAME + 1];
    RM_APP_TYPE ApplicationType;
    ULONG AppStatus;
    DWORD TSSessionId;
    BOOL bRestartable;
};

extern "C" {
DWORD WINAPI RmStartSession(DWORD *pSessionHandle, DWORD dwSessionFlags, WCHAR strSessionKey[]);
DWORD WINAPI RmRegisterResources(DWORD dwSessionHandle, UINT nFiles, LPCWSTR rgsFilenames[],
                                UINT nApplications, RM_UNIQUE_PROCESS rgApplications[],
                                UINT nServices, LPCWSTR rgsServiceNames[]);
DWORD WINAPI RmGetList(DWORD dwSessionHandle, UINT *pnProcInfoNeeded, UINT *pnProcInfo,
                       RM_PROCESS_INFO rgAffectedApps[], LPDWORD lpdwRebootReasons);
DWORD WINAPI RmEndSession(DWORD dwSessionHandle);
}
static constexpr DWORD RmRebootReasonNone_ = 0;

#include <algorithm>
#include <chrono>
#include <format>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

// ------------------------------------------------------------------ SQLite (winsqlite3.dll 동적 로드, 링크 의존성 없음)
struct sqlite3;
struct sqlite3_stmt;
using sqlite_destructor = void (*)(void *);

static constexpr int SQLITE_OK_ = 0;
static constexpr int SQLITE_ROW_ = 100;
static constexpr int SQLITE_DONE_ = 101;
static constexpr int SQLITE_OPEN_READWRITE_ = 0x00000002;
static constexpr int SQLITE_OPEN_CREATE_ = 0x00000004;
static sqlite_destructor SQLITE_TRANSIENT_ = reinterpret_cast<sqlite_destructor>(-1);

static void log_line(const std::string &s) { std::fprintf(stderr, "%s\n", s.c_str()); }

static FILE *g_log_file = nullptr;
static std::mutex g_log_mutex;

// 로그 파일 (1MB 넘으면 .1 로 회전 후 새로 시작)
static void open_log_file(const std::wstring &path) {
    if (path.empty() || g_log_file) return;
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr) &&
        (attr.nFileSizeHigh > 0 || attr.nFileSizeLow > 1024 * 1024)) {
        std::wstring old = path + L".1";
        MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    FILE *f = nullptr;
    // _SH_DENYNO: 서비스(LocalSystem)가 열어둬도 사용자 도구가 로그를 읽을 수 있게 공유한다
    f = _wfsopen(path.c_str(), L"ab", _SH_DENYNO);
    if (f) g_log_file = f;
}

static void logf(const char *fmt, ...) {
    std::lock_guard<std::mutex> lk(g_log_mutex); // ETW 소비 스레드와 메인 스레드가 같이 쓴다
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
    if (g_log_file) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        std::fprintf(g_log_file, "%04d-%02d-%02d %02d:%02d:%02d ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        va_start(ap, fmt);
        std::vfprintf(g_log_file, fmt, ap);
        va_end(ap);
        std::fputc('\n', g_log_file);
        std::fflush(g_log_file);
    }
}

struct Sqlite {
    HMODULE lib = nullptr;
    sqlite3 *db = nullptr;

    int (*open_v2)(const char *, sqlite3 **, int, const char *) = nullptr;
    int (*close)(sqlite3 *) = nullptr;
    int (*prepare_v2)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **) = nullptr;
    int (*bind_text)(sqlite3_stmt *, int, const char *, int, sqlite_destructor) = nullptr;
    int (*bind_int64)(sqlite3_stmt *, int, long long) = nullptr;
    int (*step)(sqlite3_stmt *) = nullptr;
    int (*reset)(sqlite3_stmt *) = nullptr;
    int (*finalize)(sqlite3_stmt *) = nullptr;
    int (*exec)(sqlite3 *, const char *, int (*)(void *, int, char **, char **), void *, char **) = nullptr;
    const char *(*errmsg)(sqlite3 *) = nullptr;
    long long (*last_insert_rowid)(sqlite3 *) = nullptr;
    int (*busy_timeout)(sqlite3 *, int) = nullptr;
    long long (*column_int64)(sqlite3_stmt *, int) = nullptr;
    const unsigned char *(*column_text)(sqlite3_stmt *, int) = nullptr;

    template <typename T>
    T load(const char *name) {
        return reinterpret_cast<T>(GetProcAddress(lib, name));
    }

    static std::string to_utf8(const std::wstring &w) {
        if (w.empty()) return {};
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string s(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
        return s;
    }

    static std::wstring from_utf8(const char *s) {
        if (!s) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L'\0');
        if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
        return w;
    }

    bool open(const std::wstring &path) {
        lib = LoadLibraryW(L"winsqlite3.dll");
        if (!lib) return false;
        open_v2 = load<decltype(open_v2)>("sqlite3_open_v2");
        close = load<decltype(close)>("sqlite3_close");
        prepare_v2 = load<decltype(prepare_v2)>("sqlite3_prepare_v2");
        bind_text = load<decltype(bind_text)>("sqlite3_bind_text");
        bind_int64 = load<decltype(bind_int64)>("sqlite3_bind_int64");
        step = load<decltype(step)>("sqlite3_step");
        reset = load<decltype(reset)>("sqlite3_reset");
        finalize = load<decltype(finalize)>("sqlite3_finalize");
        exec = load<decltype(exec)>("sqlite3_exec");
        errmsg = load<decltype(errmsg)>("sqlite3_errmsg");
        last_insert_rowid = load<decltype(last_insert_rowid)>("sqlite3_last_insert_rowid");
        busy_timeout = load<decltype(busy_timeout)>("sqlite3_busy_timeout");
        column_int64 = load<decltype(column_int64)>("sqlite3_column_int64");
        column_text = load<decltype(column_text)>("sqlite3_column_text");
        if (!open_v2 || !prepare_v2 || !step || !finalize || !column_int64 || !column_text) return false;
        std::string utf8 = to_utf8(path);
        if (open_v2(utf8.c_str(), &db, SQLITE_OPEN_READWRITE_ | SQLITE_OPEN_CREATE_, nullptr) != SQLITE_OK_) return false;
        if (busy_timeout) busy_timeout(db, 8000);
        run("PRAGMA journal_mode=WAL;");
        return true;
    }

    bool run(const char *sql) {
        char *err = nullptr;
        int rc = exec(db, sql, nullptr, nullptr, &err);
        if (err) {
            log_line(std::string("sqlite error: ") + err);
            LocalFree(err);
        }
        return rc == SQLITE_OK_;
    }
};

// ------------------------------------------------------------------ 공용 유틸
static bool g_verbose = false;
static volatile bool g_stop_requested = false; // 서비스 중지 요청
static HANDLE g_stop_event = nullptr;          // 중지 이벤트 (정의는 서비스 섹션, 사용은 감시 루프)
static void svc_set_state(DWORD state, DWORD wait_hint);

// 파이썬과 같은 로컬 ISO(콜론 오프셋) 형식의 타임스탬프
static std::string now_iso() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    TIME_ZONE_INFORMATION tzi{};
    DWORD r = GetTimeZoneInformation(&tzi);
    int bias = tzi.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tzi.DaylightBias : tzi.StandardBias);
    int off = -bias; // 분 단위, 동쪽이 +
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d%+03d:%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, off / 60, std::abs(off % 60));
    return buf;
}

static std::string filetime_to_iso(const FILETIME &ft) {
    FILETIME local{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &local) || !FileTimeToSystemTime(&local, &st)) return {};
    TIME_ZONE_INFORMATION tzi{};
    DWORD r = GetTimeZoneInformation(&tzi);
    int bias = tzi.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tzi.DaylightBias : tzi.StandardBias);
    int off = -bias;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d%+03d:%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, off / 60, std::abs(off % 60));
    return buf;
}

static std::wstring lower_w(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

// 사용 기록에서 제외할 잡음 프로세스: 자기 도구, 보안/인덱서, 시스템 작업, 이름 미확인 pid.
// 이런 프로세스의 읽기는 "사용자가 그 폴더를 썼다"는 뜻이 아니다.
// (native/db/src/scan.cpp 의 kNoisePrograms 목록과 같게 유지)
static bool is_noise_exe(const std::wstring &exe) {
    std::wstring n = lower_w(exe);
    static const wchar_t *noise[] = {
        L"home-db.exe", L"home-usage.exe", L"home-cleanup-ui.exe",
        L"msmpeng.exe", L"searchindexer.exe", L"searchprotocolhost.exe", L"searchfilterhost.exe",
        L"svchost.exe", L"taskhostw.exe", L"ctfmon.exe", L"dllhost.exe", L"tiworker.exe",
        L"srtasks.exe", L"wmiprvse.exe", L"lsass.exe", L"csrss.exe", L"wininit.exe",
        L"services.exe", L"winlogon.exe", L"smss.exe", L"fontdrvhost.exe", L"dwm.exe",
        L"conhost.exe", L"backgroundtaskhost.exe", L"runtimebroker.exe",
        L"system", L"registry", L"system idle process",
    };
    for (auto *p : noise)
        if (n == p) return true;
    return n.rfind(L"pid-", 0) == 0; // exe 이름 조회에 실패한 프로세스
}

static std::wstring exe_of_process(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t path[MAX_PATH * 2];
    DWORD size = sizeof(path) / sizeof(path[0]);
    std::wstring result;
    if (QueryFullProcessImageNameW(h, 0, path, &size)) result.assign(path, size);
    CloseHandle(h);
    return result;
}

static std::wstring basename_of(const std::wstring &path) {
    size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

// ------------------------------------------------------------------ Restart Manager: 이 파일을 쓰는 프로세스
static std::vector<std::wstring> processes_using(const std::wstring &file) {
    std::vector<std::wstring> out;
    DWORD session = 0;
    wchar_t key[RM_SESSION_KEY_LEN + 1] = {};
    DWORD rc = RmStartSession(&session, 0, key);
    if (rc != ERROR_SUCCESS) {
        if (g_verbose) logf("[rm] RmStartSession rc=%lu", rc);
        return out;
    }
    const wchar_t *files[] = {file.c_str()};
    rc = RmRegisterResources(session, 1, files, 0, nullptr, 0, nullptr);
    if (rc == ERROR_SUCCESS) {
        UINT needed = 0, count = 0;
        DWORD reason = RmRebootReasonNone_;
        rc = RmGetList(session, &needed, &count, nullptr, &reason);
        if (g_verbose) logf("[rm] first RmGetList rc=%lu needed=%u", rc, needed);
        if (rc == ERROR_MORE_DATA && needed > 0) {
            std::vector<RM_PROCESS_INFO> info(needed);
            count = needed;
            rc = RmGetList(session, &needed, &count, info.data(), &reason);
            if (g_verbose) logf("[rm] second RmGetList rc=%lu count=%u", rc, count);
            if (rc == ERROR_SUCCESS) {
                static const std::set<std::wstring> system_names = {
                    L"System", L"Registry", L"MemCompression", L"Idle", L"smss.exe", L"csrss.exe"};
                for (UINT i = 0; i < count; ++i) {
                    DWORD pid = info[i].Process.dwProcessId;
                    if (pid <= 4) continue; // 커널/System 핸들은 프로그램 귀속 대상이 아니다
                    std::wstring exe = exe_of_process(pid);
                    std::wstring name = exe.empty() ? std::wstring(info[i].strAppName) : basename_of(exe);
                    if (g_verbose) logf("[rm] pid=%lu name=%ls", pid, name.c_str());
                    if (!name.empty() && !system_names.count(name)) out.push_back(name);
                }
            }
        }
    } else if (g_verbose) {
        logf("[rm] RmRegisterResources rc=%lu (%ls)", rc, file.c_str());
    }
    RmEndSession(session);
    return out;
}

// ------------------------------------------------------------------ 실행 설정
struct Options {
    std::wstring db_path = L"data\\home_folders.db";
    std::wstring root;             // 기본 %USERPROFILE%
    std::vector<std::wstring> roots; // --root 반복 지정 (드라이브 단위 등). 비면 root 하나.
    bool usage_detail = false;
    bool hide_console = false;
    bool use_etw = true;          // Kernel-File ETW 읽기 이벤트 (관리자/서비스에서만 동작)
    // subtree(기본 %LOCALAPPDATA%\copilot) 아래 폴더 트리 추적 + opt-in 파일별 추적
    bool subtree_enabled = true;
    bool track_files = false;
    bool track_all_files = false; // Home 전체에서 접근한 파일의 사용 기록까지 남긴다
    std::vector<std::wstring> subtrees; // 정규화(소문자) 경로
    std::wstring log_path;
    int runtime_sec = 0;          // 0 = 계속 실행
    int interval_sec = 10;       // 배치 주기
    int attribution_ttl_sec = 120;
    std::vector<std::wstring> excludes; // 소문자 정규화된 경로 접두
};

// ------------------------------------------------------------------ 설정 파일(ini)
// C# UI 와 공유하는 형식: key=value (UTF-8), '#'/';' 주석
//   db=<경로>  root=<경로>  usage_detail=0|1  exclude=<경로> (여러 줄)
static std::wstring expand_env(const std::wstring &s) {
    wchar_t buf[32768];
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, 32768);
    return (n > 0 && n < 32768) ? std::wstring(buf, n - 1) : s;
}

static std::wstring trim_w(std::wstring s) {
    auto not_space = [](wchar_t ch) { return !iswspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

static std::wstring normalize_path_key(const std::wstring &p) {
    std::wstring s = lower_w(expand_env(trim_w(p)));
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

struct IniConfig {
    std::wstring db, root, log;
    int usage_detail = -1; // -1 = 미지정
    int subtree_enabled = -1;
    int track_files = -1;
    int track_all_files = -1;
    std::vector<std::wstring> subtrees;
    std::vector<std::wstring> excludes;
};

static IniConfig load_ini(const std::wstring &path) {
    IniConfig cfg;
    FILE *f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return cfg;
    std::string content;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) content.append(buf, n);
    fclose(f);
    size_t start = 0;
    while (start <= content.size()) {
        size_t end = content.find('\n', start);
        std::string line = content.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start = (end == std::string::npos) ? content.size() + 1 : end + 1;
        std::wstring wline = trim_w(Sqlite::from_utf8(line.c_str()));
        if (wline.empty() || wline[0] == L'#' || wline[0] == L';') continue;
        size_t eq = wline.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = lower_w(trim_w(wline.substr(0, eq)));
        std::wstring val = trim_w(wline.substr(eq + 1));
        if (key == L"db") cfg.db = expand_env(val);
        else if (key == L"root") cfg.root = expand_env(val);
        else if (key == L"log") cfg.log = expand_env(val);
        else if (key == L"usage_detail") cfg.usage_detail = (val == L"1" || lower_w(val) == L"true") ? 1 : 0;
        else if (key == L"subtree_enabled") cfg.subtree_enabled = (val == L"1" || lower_w(val) == L"true") ? 1 : 0;
        else if (key == L"track_files") cfg.track_files = (val == L"1" || lower_w(val) == L"true") ? 1 : 0;
    else if (key == L"track_all_files") cfg.track_all_files = (val == L"1" || lower_w(val) == L"true") ? 1 : 0;
        else if (key == L"subtree") cfg.subtrees.push_back(normalize_path_key(val));
        else if (key == L"exclude") cfg.excludes.push_back(normalize_path_key(val));
    }
    return cfg;
}

// ------------------------------------------------------------------ 수집기
struct FolderRow {
    long long id;
    std::wstring path_low;
};

class UsageCollector {
public:
    UsageCollector(Sqlite &db, const Options &opt) : db_(db), opt_(opt) {}
    ~UsageCollector() { finalize_cache(); }

    // 캐시한 prepared statement 를 모두 해제한다 (db.close 전에 호출)
    void finalize_cache() {
        for (auto &[sql, st] : stmt_cache_)
            if (st) db_.finalize(st);
        stmt_cache_.clear();
    }

    bool init() {
        if (!db_.run(
                "CREATE TABLE IF NOT EXISTS program_folder_usage ("
                " program_id INTEGER NOT NULL, folder_id INTEGER NOT NULL,"
                " first_seen_at TEXT NOT NULL, last_seen_at TEXT, hits INTEGER NOT NULL DEFAULT 0,"
                " PRIMARY KEY (program_id, folder_id));"
                " CREATE INDEX IF NOT EXISTS idx_program_folder_usage_folder ON program_folder_usage(folder_id);")
            || !db_.run("CREATE TABLE IF NOT EXISTS scan_requests ("
                        " id INTEGER PRIMARY KEY, kind TEXT NOT NULL, requested_at TEXT NOT NULL, note TEXT);")
            || !db_.run(
                "CREATE TABLE IF NOT EXISTS files ("
                " id INTEGER PRIMARY KEY, folder_id INTEGER NOT NULL, path TEXT NOT NULL UNIQUE COLLATE NOCASE,"
                " name TEXT NOT NULL, size_bytes INTEGER NOT NULL DEFAULT 0, mtime TEXT,"
                " is_present INTEGER NOT NULL DEFAULT 1, first_seen_at TEXT NOT NULL,"
                " last_seen_at TEXT NOT NULL, scan_run_id INTEGER);"
                " CREATE INDEX IF NOT EXISTS idx_files_folder ON files(folder_id, is_present);"
                " CREATE TABLE IF NOT EXISTS program_file_usage ("
                " program_id INTEGER NOT NULL, file_id INTEGER NOT NULL, first_seen_at TEXT NOT NULL,"
                " last_seen_at TEXT, hits INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (program_id, file_id));"
                " CREATE INDEX IF NOT EXISTS idx_program_file_usage_file ON program_file_usage(file_id);"))
            return false;
        file_tracking_ = opt_.track_files && opt_.subtree_enabled && !opt_.subtrees.empty();
        all_files_ = opt_.track_all_files;
        subtree_roots_low_ = opt_.subtrees;
        reload_folders();
        return true;
    }

    void reload_folders() {
        folders_.clear();
        sqlite3_stmt *st = nullptr;
        if (db_.prepare_v2(db_.db, "SELECT id, path FROM folders WHERE is_present=1", -1, &st, nullptr) == SQLITE_OK_) {
            while (db_.step(st) == SQLITE_ROW_) {
                FolderRow row{db_.column_int64(st, 0), {}};
                row.path_low = lower_w(Sqlite::from_utf8(reinterpret_cast<const char *>(db_.column_text(st, 1))));
                folders_.push_back(std::move(row));
            }
            db_.finalize(st);
        }
        std::sort(folders_.begin(), folders_.end(),
                  [](const FolderRow &a, const FolderRow &b) { return a.path_low.size() > b.path_low.size(); });
        folder_index_.clear();
        folder_sig_count_ = (long long)folders_.size();
        folder_sig_max_ = 0;
        for (size_t i = 0; i < folders_.size(); ++i)
        {
            folder_index_.emplace(folders_[i].path_low, i);
            if (folders_[i].id > folder_sig_max_) folder_sig_max_ = folders_[i].id;
        }
        last_folder_reload_ = std::chrono::steady_clock::now();
        last_folder_sig_check_ = last_folder_reload_;
        if (g_verbose) {
            size_t zero = 0;
            for (auto &f : folders_) zero += (f.id == 0);
            logf("[folders] loaded=%zu zero_ids=%zu first=%lld", folders_.size(), zero,
                 folders_.empty() ? -1 : folders_.front().id);
        }
    }

    // DB 초기화/재스캔으로 폴더 ID 가 바뀌면 캐시가 옛 ID 를 가리키므로 서명(count/max id)이
    // 바뀐 경우 즉시 다시 읽고 프로그램/파일 ID 캐시도 함께 비운다.
    void maybe_reload_folders() {
        auto now = std::chrono::steady_clock::now();
        if (!folders_.empty() && now - last_folder_sig_check_ < std::chrono::seconds(5)) return;
        last_folder_sig_check_ = now;
        long long cnt = -1, mx = -1;
        sqlite3_stmt *st = nullptr;
        if (db_.prepare_v2(db_.db, "SELECT count(*), COALESCE(max(id),0) FROM folders WHERE is_present=1", -1, &st, nullptr) == SQLITE_OK_) {
            if (db_.step(st) == SQLITE_ROW_) {
                cnt = db_.column_int64(st, 0);
                mx = db_.column_int64(st, 1);
            }
            db_.finalize(st);
        }
        if (cnt < 0) return;
        if (folders_.empty() || cnt != folder_sig_count_ || mx != folder_sig_max_ ||
            now - last_folder_reload_ > std::chrono::minutes(10)) {
            bool ids_changed = !folders_.empty() && mx != folder_sig_max_;
            reload_folders();
            if (ids_changed) {
                program_ids_.clear();
                file_ids_.clear();
                attrib_cache_.clear();
                attrib_fail_.clear();
            }
        }
    }

    // 변경된 파일 -> 가장 긴 접두 폴더 (경로에서 위로 올라가며 exact-map 조회: O(깊이))
    const FolderRow *match_folder(const std::wstring &file_low) {
        maybe_reload_folders();
        if (folder_index_.empty()) return nullptr;
        std::wstring p = file_low;
        while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
        while (!p.empty()) {
            auto it = folder_index_.find(p);
            if (it != folder_index_.end()) return &folders_[it->second];
            size_t slash = p.find_last_of(L"\\/");
            if (slash == std::wstring::npos) break;
            p.resize(slash);
        }
        return nullptr;
    }

    void set_self_db_path(const std::wstring &db_path) {
        wchar_t full[MAX_PATH * 2];
        DWORD n = GetFullPathNameW(db_path.c_str(), MAX_PATH * 2, full, nullptr);
        self_db_low_ = n > 0 ? lower_w(std::wstring(full, n)) : lower_w(db_path);
    }

    void set_excludes(std::vector<std::wstring> excludes) { excludes_low_ = std::move(excludes); }

    bool is_excluded_path(const std::wstring &low) const { return is_excluded(low); }

    bool in_tracked_subtree(const std::wstring &low) const {
        if (!file_tracking_) return false;
        for (auto &root : subtree_roots_low_) {
            if (root.empty() || low.size() < root.size()) continue;
            if (low.compare(0, root.size(), root) == 0 &&
                (low.size() == root.size() || low[root.size()] == L'\\' || low[root.size()] == L'/'))
                return true;
        }
        return false;
    }

    // ETW 스레드에서 호출: (exe 이름, 파일 경로) 1건을 보류 큐에 넣는다 (폰더 매칭은 flush 시)
    void add_read(const std::wstring &exe, const std::wstring &file) {
        std::lock_guard<std::mutex> lk(reads_mutex_);
        pending_reads_.insert({exe, file});
    }

    // 보류 중인 읽기 관찰을 폴더에 귀속해 DB에 기록한다 (메인 스레드에서 호출)
    void flush_reads() {
        std::set<std::pair<std::wstring, std::wstring>> batch;
        {
            std::lock_guard<std::mutex> lk(reads_mutex_);
            batch.swap(pending_reads_);
        }
        if (batch.empty()) return;
        std::string ts = now_iso();
        size_t recorded = 0, files_recorded = 0;
        for (auto &[exe, file] : batch) {
            if (is_noise_exe(exe)) continue;
            std::wstring low = lower_w(file);
            const FolderRow *f = match_folder(low);
            if (!f) continue;
            long long pid = ensure_program(exe, ts);
            if (pid > 0 && record_usage(pid, f->id, ts)) ++recorded;
            if (pid > 0 && (all_files_ || in_tracked_subtree(low))) {
                long long file_id = ensure_file(file, f->id, ts);
                if (file_id > 0 && record_file_usage(pid, file_id, ts)) ++files_recorded;
            }
        }
        if (g_verbose) logf("[read] %zu observed, %zu folder(s), %zu file(s) recorded", batch.size(), recorded, files_recorded);
        maybe_checkpoint();
    }

    void request_scan(const std::string &kind, const std::string &note) {
        sqlite3_stmt *st = nullptr;
        if (db_.prepare_v2(db_.db, "INSERT INTO scan_requests(kind,requested_at,note) VALUES(?,?,?)", -1, &st, nullptr) != SQLITE_OK_)
            return;
        std::string ts = now_iso();
        db_.bind_text(st, 1, kind.c_str(), (int)kind.size(), SQLITE_TRANSIENT_);
        db_.bind_text(st, 2, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
        db_.bind_text(st, 3, note.c_str(), (int)note.size(), SQLITE_TRANSIENT_);
        db_.step(st);
        db_.finalize(st);
    }

    bool is_excluded(const std::wstring &low) const {
        if (!self_db_low_.empty() && low.compare(0, self_db_low_.size(), self_db_low_) == 0) return true;
        for (auto &e : excludes_low_) {
            if (e.empty() || low.size() < e.size()) continue;
            if (low.compare(0, e.size(), e) == 0 && (low.size() == e.size() || low[e.size()] == L'\\')) return true;
        }
        return false;
    }

    void on_files_changed(const std::set<std::wstring> &files) {
        // 폴더별로 묶는다 (같은 폴더는 보통 같은 프로그램이 사용)
        std::map<long long, std::vector<std::wstring>> folder_files;
        for (auto &file : files) {
            std::wstring low = lower_w(file);
            // 설정된 예외 경로(임시 디렉토리 등)와 자기 DB 쓰기는 무시
            if (is_excluded(low)) continue;
            const FolderRow *f = match_folder(low);
            if (f) {
                if (g_verbose && folder_files.find(f->id) == folder_files.end())
                    logf("[match] %ls -> folder id=%lld %ls", file.c_str(), f->id, f->path_low.c_str());
                folder_files[f->id].push_back(file);
            }
        }
        std::map<long long, std::set<std::wstring>> folder_programs;
        for (auto &[folder_id, paths] : folder_files) {
            auto now = std::chrono::steady_clock::now();
            auto it = attrib_cache_.find(folder_id);
            bool cache_valid = it != attrib_cache_.end() &&
                               now - it->second.at < std::chrono::seconds(opt_.attribution_ttl_sec);
            if (cache_valid) {
                for (auto &p : it->second.programs) folder_programs[folder_id].insert(p);
                continue;
            }
            // 최근 귀속 실패 폴더는 30초간 Restart Manager 재시도를 생략한다 (비용 억제)
            bool recent_fail = attrib_fail_.count(folder_id) &&
                               now - attrib_fail_[folder_id] < std::chrono::seconds(30);
            // 비용 제한: 폴더당 최대 3개 파일만 귀속 시도 (Restart Manager 호출은 수 ms)
            std::set<std::wstring> names;
            if (!recent_fail) {
                int tries = 0;
                for (auto &path : paths) {
                    if (tries++ >= 3 || !names.empty()) break;
                    for (auto &n : processes_using(path)) names.insert(n);
                }
            }
            if (!names.empty()) {
                attrib_cache_[folder_id] = {now, names};
                attrib_fail_.erase(folder_id);
                for (auto &n : names) folder_programs[folder_id].insert(n);
            } else {
                attrib_fail_[folder_id] = now;
                if (it != attrib_cache_.end()) {
                    // 파일이 이미 삭제된 경우 등: 같은 폴더의 직전 귀속을 재사용
                    for (auto &p : it->second.programs) folder_programs[folder_id].insert(p);
                } else if (g_verbose) {
                    logf("[use] no attribution for folder_id=%lld (%zu files)", folder_id, paths.size());
                }
            }
        }
        if (folder_programs.empty()) return;
        std::string ts = now_iso();
        size_t recorded = 0, files_recorded = 0;
        for (auto &[folder_id, programs] : folder_programs) {
            std::vector<long long> file_ids;
            if (file_tracking_ || all_files_) {
                for (auto &path : folder_files[folder_id]) {
                    if (!all_files_ && !in_tracked_subtree(lower_w(path))) continue;
                    long long file_id = ensure_file(path, folder_id, ts);
                    if (file_id > 0) file_ids.push_back(file_id);
                }
            }
            for (auto &prog : programs) {
                if (is_noise_exe(prog)) continue;
                long long pid = ensure_program(prog, ts);
                if (pid > 0 && record_usage(pid, folder_id, ts)) ++recorded;
                if (pid > 0)
                    for (long long file_id : file_ids)
                        if (record_file_usage(pid, file_id, ts)) ++files_recorded;
            }
        }
        if (g_verbose) logf("[use] %zu folder(s), %zu folder record(s), %zu file record(s)", folder_programs.size(),
                            recorded, files_recorded);
        maybe_checkpoint();
    }

private:
    // SQL 문자열별 prepared statement 캐시 (이벤트마다 prepare/finalize 하지 않는다)
    sqlite3_stmt *cached(const std::string &sql) {
        auto it = stmt_cache_.find(sql);
        if (it != stmt_cache_.end()) {
            db_.reset(it->second);
            return it->second;
        }
        sqlite3_stmt *st = nullptr;
        if (db_.prepare_v2(db_.db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK_) return nullptr;
        stmt_cache_.emplace(sql, st);
        return st;
    }

    // WAL 이 무한히 커지지 않도록 주기적으로 PASSIVE checkpoint (쓰기를 막지 않음)
    void maybe_checkpoint() {
        auto now = std::chrono::steady_clock::now();
        if (now - last_checkpoint_ < std::chrono::minutes(5)) return;
        last_checkpoint_ = now;
        db_.run("PRAGMA wal_checkpoint(PASSIVE);");
    }

    long long ensure_program(const std::wstring &exe_name, const std::string &ts) {
        std::string name = Sqlite::to_utf8(exe_name);
        auto it = program_ids_.find(name);
        if (it != program_ids_.end()) return it->second;
        long long id = -1;
        sqlite3_stmt *st = cached("SELECT id FROM programs WHERE name=? ORDER BY id LIMIT 1");
        if (st) {
            db_.bind_text(st, 1, name.c_str(), (int)name.size(), SQLITE_TRANSIENT_);
            if (db_.step(st) == SQLITE_ROW_) id = db_.column_int64(st, 0);
        }
        if (id < 0 &&
            (st = cached("INSERT INTO programs(name,source,first_seen_at,last_seen_at) VALUES(?, 'process_path', ?, ?)"))) {
            db_.bind_text(st, 1, name.c_str(), (int)name.size(), SQLITE_TRANSIENT_);
            db_.bind_text(st, 2, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
            db_.bind_text(st, 3, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
            if (db_.step(st) == SQLITE_DONE_) id = db_.last_insert_rowid(db_.db);
        }
        if (id > 0) program_ids_[name] = id;
        return id;
    }

    // 파일 추적(opt-in): subtree 아래 실제 존재하는 파일만 files 행을 보장하고 id를 돌려준다.
    long long ensure_file(const std::wstring &file, long long folder_id, const std::string &ts) {
        std::wstring key = lower_w(file);
        auto it = file_ids_.find(key);
        // 캐시 hit: 파일시스템/DB 접근 없이 바로 사용 기록으로 넘어간다
        // (크기·mtime·is_present 는 다음 스캔이 갱신)
        if (it != file_ids_.end() && it->second > 0) return it->second;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad)) return -1;
        if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return -1;
        long long size = ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        std::string mtime = filetime_to_iso(fad.ftLastWriteTime);
        std::string path_u8 = Sqlite::to_utf8(file);
        std::string name_u8 = Sqlite::to_utf8(basename_of(file));
        long long id = -1;
        sqlite3_stmt *st = cached("SELECT id FROM files WHERE path=? COLLATE NOCASE");
        if (st) {
            db_.bind_text(st, 1, path_u8.c_str(), (int)path_u8.size(), SQLITE_TRANSIENT_);
            if (db_.step(st) == SQLITE_ROW_) id = db_.column_int64(st, 0);
        }
        if (id > 0) {
            st = cached("UPDATE files SET folder_id=?, name=?, size_bytes=?, mtime=?, is_present=1, last_seen_at=?"
                        " WHERE id=?");
            if (st) {
                db_.bind_int64(st, 1, folder_id);
                db_.bind_text(st, 2, name_u8.c_str(), (int)name_u8.size(), SQLITE_TRANSIENT_);
                db_.bind_int64(st, 3, size);
                db_.bind_text(st, 4, mtime.c_str(), (int)mtime.size(), SQLITE_TRANSIENT_);
                db_.bind_text(st, 5, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
                db_.bind_int64(st, 6, id);
                db_.step(st);
            }
        } else {
            st = cached("INSERT INTO files(folder_id,path,name,size_bytes,mtime,is_present,first_seen_at,last_seen_at)"
                        " VALUES(?,?,?,?,?,1,?,?)");
            if (st) {
                db_.bind_int64(st, 1, folder_id);
                db_.bind_text(st, 2, path_u8.c_str(), (int)path_u8.size(), SQLITE_TRANSIENT_);
                db_.bind_text(st, 3, name_u8.c_str(), (int)name_u8.size(), SQLITE_TRANSIENT_);
                db_.bind_int64(st, 4, size);
                db_.bind_text(st, 5, mtime.c_str(), (int)mtime.size(), SQLITE_TRANSIENT_);
                db_.bind_text(st, 6, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
                db_.bind_text(st, 7, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
                if (db_.step(st) == SQLITE_DONE_) id = db_.last_insert_rowid(db_.db);
            }
        }
        if (id > 0) {
            if (file_ids_.size() > 8192) file_ids_.clear();
            file_ids_[key] = id;
        }
        return id;
    }

    bool record_file_usage(long long program_id, long long file_id, const std::string &ts) {
        const char *sql = opt_.usage_detail
            ? "INSERT INTO program_file_usage(program_id,file_id,first_seen_at,last_seen_at,hits)"
              " VALUES(?,?,?,?,1) ON CONFLICT(program_id,file_id)"
              " DO UPDATE SET last_seen_at=excluded.last_seen_at, hits=hits+1"
            : "INSERT INTO program_file_usage(program_id,file_id,first_seen_at) VALUES(?,?,?)"
              " ON CONFLICT(program_id,file_id) DO NOTHING";
        sqlite3_stmt *st = cached(sql);
        if (!st) return false;
        db_.bind_int64(st, 1, program_id);
        db_.bind_int64(st, 2, file_id);
        db_.bind_text(st, 3, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
        if (opt_.usage_detail) db_.bind_text(st, 4, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
        return db_.step(st) == SQLITE_DONE_;
    }

    bool record_usage(long long program_id, long long folder_id, const std::string &ts) {
        const char *sql = opt_.usage_detail
            ? "INSERT INTO program_folder_usage(program_id,folder_id,first_seen_at,last_seen_at,hits)"
              " VALUES(?,?,?,?,1) ON CONFLICT(program_id,folder_id)"
              " DO UPDATE SET last_seen_at=excluded.last_seen_at, hits=hits+1"
            : "INSERT INTO program_folder_usage(program_id,folder_id,first_seen_at) VALUES(?,?,?)"
              " ON CONFLICT(program_id,folder_id) DO NOTHING";
        sqlite3_stmt *st = cached(sql);
        if (!st) {
            if (g_verbose) logf("[usage] prepare failed: %s", db_.errmsg ? db_.errmsg(db_.db) : "?");
            return false;
        }
        db_.bind_int64(st, 1, program_id);
        db_.bind_int64(st, 2, folder_id);
        db_.bind_text(st, 3, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
        if (opt_.usage_detail) db_.bind_text(st, 4, ts.c_str(), (int)ts.size(), SQLITE_TRANSIENT_);
        int src = db_.step(st);
        if (src != SQLITE_DONE_ && g_verbose)
            logf("[usage] step rc=%d err=%s (pid=%lld fid=%lld)", src, db_.errmsg ? db_.errmsg(db_.db) : "?", program_id, folder_id);
        return src == SQLITE_DONE_;
    }

    struct CacheEntry {
        std::chrono::steady_clock::time_point at;
        std::set<std::wstring> programs;
    };

    Sqlite &db_;
    const Options &opt_;
    std::vector<FolderRow> folders_;
    std::unordered_map<std::wstring, size_t> folder_index_;
    std::wstring self_db_low_;
    std::vector<std::wstring> excludes_low_;
    std::mutex reads_mutex_;
    std::set<std::pair<std::wstring, std::wstring>> pending_reads_;
    std::chrono::steady_clock::time_point last_folder_reload_{};
    std::chrono::steady_clock::time_point last_folder_sig_check_{};
    long long folder_sig_count_ = -1;
    long long folder_sig_max_ = -1;
    std::chrono::steady_clock::time_point last_checkpoint_{};
    std::unordered_map<std::string, long long> program_ids_;
    std::unordered_map<std::string, sqlite3_stmt *> stmt_cache_;
    bool file_tracking_ = false;
    bool all_files_ = false;
    std::vector<std::wstring> subtree_roots_low_;
    std::unordered_map<std::wstring, long long> file_ids_;
    std::unordered_map<long long, CacheEntry> attrib_cache_;
    std::unordered_map<long long, std::chrono::steady_clock::time_point> attrib_fail_;
};

// ------------------------------------------------------------------ ETW Kernel-File 읽기 추적
// Microsoft-Windows-Kernel-File 제공자 (GUID 는 logman query providers 로 확인 가능).
// 키워드: FILENAME(0x10) | READ(0x100). 관리자/서비스(LocalSystem)에서만 세션 시작이 가능하다.
static UsageCollector *g_etw_collector = nullptr;
static std::vector<std::wstring> g_etw_roots_low;
static std::map<std::wstring, wchar_t> g_device_map; // \device\harddiskvolume3 -> 'C'
static std::mutex g_pid_mutex;
static std::unordered_map<DWORD, std::wstring> g_pid_cache;
static volatile LONG64 g_etw_callbacks = 0; // pid 가드 이전 콜백 진입 수
static volatile LONG64 g_etw_buffers = 0;   // 소비자에게 전달된 버퍼 수 (BufferCallback)
static volatile LONG64 g_etw_seen = 0;    // 콜백에 도착한 Kernel-File 이벤트 수(pid>4)
static ULONG WINAPI etw_buffer_callback(PEVENT_TRACE_LOGFILEW) {
    InterlockedIncrement64(&g_etw_buffers);
    return 1; // 계속 소비
}
static volatile LONG64 g_etw_scope = 0;   // 그중 감시 루트/예외 통과분
static volatile LONG64 g_etw_samples = 0; // 샘플 로그 출력 횟수
static volatile LONG64 g_etw_creates_scope = 0;
static volatile LONG64 g_etw_read_hit = 0, g_etw_read_miss = 0;

static bool etw_path_in_scope(const std::wstring &file_low) {
    if (g_etw_collector && g_etw_collector->is_excluded_path(file_low)) return false;
    for (auto &root : g_etw_roots_low) {
        if (file_low.size() > root.size() && file_low.compare(0, root.size(), root) == 0 &&
            (file_low[root.size()] == L'\\' || file_low[root.size()] == L'/'))
            return true;
    }
    return false;
}

static std::wstring pid_exe_name(DWORD pid) {
    {
        std::lock_guard<std::mutex> lk(g_pid_mutex);
        auto it = g_pid_cache.find(pid);
        if (it != g_pid_cache.end()) return it->second;
    }
    std::wstring exe = exe_of_process(pid);
    std::wstring name = exe.empty() ? std::format(L"pid-{}", pid) : basename_of(exe);
    {
        std::lock_guard<std::mutex> lk(g_pid_mutex);
        if (g_pid_cache.size() > 4096) g_pid_cache.clear();
        g_pid_cache[pid] = name;
    }
    return name;
}

static std::wstring dos_from_device(const std::wstring &nt_path) {
    std::wstring low = lower_w(nt_path);
    for (auto &[dev, letter] : g_device_map) {
        if (low.rfind(dev, 0) == 0) {
            std::wstring rest = nt_path.substr(dev.size());
            return std::wstring(1, letter) + L":" + rest;
        }
    }
    return nt_path;
}

// Create(12) 이벤트에서 FileObject -> 파일 경로를 배운다.
// Read(15) 이벤트에는 FileName 이 없고 FileObject 만 있으므로 이 맵으로 경로를 되찾는다.
// 소비자 스레드(etw_callback) 한 곳에서만 접근한다.
static std::unordered_map<unsigned long long, std::wstring> g_fo_names;
static std::deque<unsigned long long> g_fo_order;
static void fo_store(unsigned long long key, const std::wstring &path) {
    if (g_fo_names.find(key) == g_fo_names.end()) g_fo_order.push_back(key);
    g_fo_names[key] = path;
    constexpr size_t kMax = 262144;
    while (g_fo_order.size() > kMax) {
        unsigned long long old = g_fo_order.front();
        g_fo_order.pop_front();
        g_fo_names.erase(old);
    }
}

// 같은 FileObject 는 파일을 닫으면 커널이 재사용한다.
// 범위 밖 파일이 이 핸들을 재사용하면 예전 경로 매핑을 지워야 잘못된 귀속이 없다.
static void fo_remove(unsigned long long key) {
    auto it = g_fo_names.find(key);
    if (it != g_fo_names.end()) it->second.clear(); // 순서 큐는 그대로 두고 빈 값으로 무효화
}

static void WINAPI etw_callback(PEVENT_RECORD rec) {
    try {
        InterlockedIncrement64(&g_etw_callbacks); // pid 가드 이전: 수신 콜백 수
        // pid 0/4(System/Idle)와 -1(프로바이더 메타데이터 이벤트)은 제외
        const DWORD pid = rec->EventHeader.ProcessId;
        if (!g_etw_collector || pid <= 4 || pid >= 0xFFFFFFFE) return;
        const USHORT id = rec->EventHeader.EventDescriptor.Id;
        if (id != 12 && id != 15) return; // Create / Read 만 처리
        InterlockedIncrement64(&g_etw_seen);
        thread_local std::unordered_map<USHORT, std::vector<BYTE>> tdh_cache;
        auto cit = tdh_cache.find(id);
        if (cit == tdh_cache.end()) {
            ULONG buf_size = 0;
        // 주의: Buffer=NULL 로 크기를 물으면 ERROR_INSUFFICIENT_BUFFER(122) 가 정상 반환이다.
        // ERROR_SUCCESS 만 허용하면 모든 이벤트가 여기서 버려진다.
        ULONG trc = TdhGetEventInformation(rec, 0, nullptr, nullptr, &buf_size);
        if ((trc != ERROR_SUCCESS && trc != ERROR_INSUFFICIENT_BUFFER) || buf_size == 0) return;
            std::vector<BYTE> fresh(buf_size);
            if (TdhGetEventInformation(rec, 0, nullptr, reinterpret_cast<PTRACE_EVENT_INFO>(fresh.data()), &buf_size) != ERROR_SUCCESS)
                return;
            cit = tdh_cache.emplace(id, std::move(fresh)).first;
        }
        auto &buf = cit->second; // 이벤트마다 할당하지 않는다 (초당 수천 건)
        auto *info = reinterpret_cast<PTRACE_EVENT_INFO>(buf.data());

        thread_local std::vector<wchar_t> strbuf;
        if (strbuf.size() < 16384) strbuf.resize(16384);
        std::wstring file;
        unsigned long long file_object = 0;
        for (ULONG i = 0; i < info->PropertyCount; ++i) {
            auto &prop = info->EventPropertyInfoArray[i];
            const wchar_t *pname = reinterpret_cast<const wchar_t *>(buf.data() + prop.NameOffset);
            PROPERTY_DATA_DESCRIPTOR desc{};
            desc.PropertyName = reinterpret_cast<ULONGLONG>(pname);
            desc.ArrayIndex = 0;
            if (id == 12 && wcscmp(pname, L"FileName") == 0) {
                ULONG value_size = (ULONG)(strbuf.size() * sizeof(wchar_t));
                if (TdhGetProperty(rec, 0, nullptr, 1, &desc, value_size, reinterpret_cast<PBYTE>(strbuf.data())) == ERROR_SUCCESS) {
                    strbuf.back() = L'\0';
                    file = strbuf.data();
                }
            } else if (wcscmp(pname, L"FileObject") == 0) {
                ULONG value_size = sizeof(file_object);
                if (TdhGetProperty(rec, 0, nullptr, 1, &desc, value_size, reinterpret_cast<PBYTE>(&file_object)) != ERROR_SUCCESS)
                    file_object = 0;
            }
        }
        if (file_object == 0) return;

        if (id == 12) {
            // Create: 감시 범위 안 파일의 경로를 FileObject 에 기억한다 (예외 경로는 버린다)
            if (file.empty()) { fo_remove(file_object); return; }
            std::wstring dos = dos_from_device(file);
            std::wstring low = lower_w(dos);
            if (!etw_path_in_scope(low)) {
                fo_remove(file_object); // 범위 밖 파일로 핸들이 재사용됨 -> 이전 매핑 무효화
                return;
            }
            fo_store(file_object, dos);
            InterlockedIncrement64(&g_etw_creates_scope);
            return;
        }

        // Read: FileObject 로 경로를 찾아 읽은 프로세스에 귀속한다
        auto it = g_fo_names.find(file_object);
        if (it == g_fo_names.end() || it->second.empty()) { InterlockedIncrement64(&g_etw_read_miss); return; }
        InterlockedIncrement64(&g_etw_read_hit);
        // 캐시된 경로도 범위/예외를 다시 확인 (감시 루트/예외는 정적이지만 안전하게)
        if (!etw_path_in_scope(lower_w(it->second))) return;
        InterlockedIncrement64(&g_etw_scope);
        std::wstring exe = pid_exe_name(pid);
        if (InterlockedIncrement64(&g_etw_samples) <= 5)
            logf("etw sample: pid=%lu exe=%ls file=%ls", pid, exe.c_str(), it->second.c_str());
        g_etw_collector->add_read(exe, it->second);
    } catch (...) {
    }
}

// 이전 실행이 강제 종료되며 남긴 home-usage-* 세션을 정리한다.
// 커널 프로바이더는 시스템 로거 세션을 최대 8개까지만 다중화하므로, 쌓이면 새 세션이 제대로 동작하지 않는다.
static void stop_stale_etw_sessions(const std::wstring &keep) {
    struct P {
        EVENT_TRACE_PROPERTIES p;
        wchar_t name[128];
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        ULONG count = 0;
        ULONG rc = QueryAllTracesW(nullptr, 0, &count);
        if (count == 0) return;
        if (rc != ERROR_SUCCESS && rc != ERROR_INSUFFICIENT_BUFFER && rc != ERROR_MORE_DATA) return;
        std::vector<P> arr(count);
        std::vector<PEVENT_TRACE_PROPERTIES> ptrs(count);
        for (ULONG i = 0; i < count; ++i) {
            memset(&arr[i], 0, sizeof(P));
            arr[i].p.Wnode.BufferSize = sizeof(P);
            ptrs[i] = &arr[i].p;
        }
        ULONG got = count;
        if (QueryAllTracesW(ptrs.data(), count, &got) != ERROR_SUCCESS) return;
        for (ULONG i = 0; i < got; ++i) {
            std::wstring n = arr[i].name;
            if (n.rfind(L"home-usage-", 0) != 0 || n == keep) continue;
            P tmp;
            memset(&tmp, 0, sizeof(P));
            tmp.p.Wnode.BufferSize = sizeof(P);
            ULONG src = ControlTraceW(0, n.c_str(), &tmp.p, EVENT_TRACE_CONTROL_STOP);
            logf("stale ETW session stopped: %ls (rc=%lu)", n.c_str(), src);
        }
    }
}

struct EtwReader;
static EtwReader *g_etw_reader = nullptr; // 통계 조회용 (watch_all 에서 사용)
struct EtwReader {
    std::wstring session_name;
    TRACEHANDLE session = 0;
    TRACEHANDLE trace = 0; // TRACEHANDLE 은 ULONG64 타입이다
    HANDLE done_ev = nullptr; // 소비 스레드 종료 신호
    EVENT_TRACE_LOGFILEW logfile{}; // 소비자 구조체 (OpenTrace/ProcessTrace 동안 유효해야 함)
    std::thread thread;
    bool running = false;

    // 세션 커널 측 통계: 프로바이더가 이벤트를 만들었는지(버퍼 기록) / 소비자에게 못 갔는지 확인용
    void query_stats(unsigned long long &buffers_written, unsigned long &events_lost, unsigned long &rt_lost) {
        buffers_written = 0;
        events_lost = 0;
        rt_lost = 0;
        if (!session) return;
        struct Props { EVENT_TRACE_PROPERTIES p; wchar_t name[128]; };
        auto *props = new Props();
        memset(props, 0, sizeof(*props));
        props->p.Wnode.BufferSize = sizeof(Props);
        props->p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        props->p.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        if (ControlTraceW(session, session_name.c_str(), &props->p, EVENT_TRACE_CONTROL_QUERY) == ERROR_SUCCESS) {
            buffers_written = props->p.BuffersWritten;
            events_lost = props->p.EventsLost;
            rt_lost = props->p.RealTimeBuffersLost;
        }
        delete props;
    }

    bool start(const std::wstring &name, UsageCollector *collector) {
        session_name = name;
        g_etw_collector = collector;

        // \Device\HarddiskVolumeN -> 드라이브 문자 매핑 (Kernel-File 이벤트는 NT 경로를 준다)
        g_device_map.clear();
        for (wchar_t c = L'A'; c <= L'Z'; ++c) {
            wchar_t drive[3] = {c, L':', L'\0'};
            wchar_t target[256];
            DWORD n = QueryDosDeviceW(drive, target, 256);
            // 주의: QueryDosDeviceW 반환 길이는 NUL 종결자(들)를 포함한다 (실측: "C:" -> 25, 문자열 23자).
            // 반환 길이로 wstring 을 만들면 키 끝에 NUL 이 붙어 NT 경로 변환이 전부 실패한다.
            if (n > 0) g_device_map[lower_w(std::wstring(target, wcslen(target)))] = c;
        }

        // 이전에 죽은 세션이 남아 있으면 정리한다
        stop_quiet();
        stop_stale_etw_sessions(session_name);

        struct Props {
            EVENT_TRACE_PROPERTIES p;
            wchar_t name[128];
        };
        auto build_props = [&](Props *props, ULONG mode, const GUID &guid) {
            memset(props, 0, sizeof(*props));
            props->p.Wnode.BufferSize = sizeof(Props);
            props->p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
            props->p.Wnode.Guid = guid;
            props->p.Wnode.ClientContext = 1;
            props->p.LogFileMode = mode;
            props->p.FlushTimer = 1;
            props->p.BufferSize = 64;
            props->p.MinimumBuffers = 16;
            props->p.MaximumBuffers = 128;
            props->p.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
            wcsncpy_s(props->name, session_name.c_str(), _TRUNCATE);
        };
        // 커널 프로바이더(Microsoft-Windows-Kernel-File/Process 등)는 시스템 로거 세션에서만 이벤트를 전달한다.
        // 일반 REAL_TIME 세션에서는 EnableTraceEx2 가 성공해도 이벤트가 한 건도 오지 않는다.
        // LogFileMode 에 EVENT_TRACE_SYSTEM_LOGGER_MODE, Wnode.Guid 에는 고유 GUID(0/SystemTraceControlGuid 아님).
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        unsigned long long mix = (unsigned long long)qpc.QuadPart ^ ((unsigned long long)GetCurrentProcessId() << 32) ^ (unsigned long long)GetTickCount64();
        GUID session_guid{};
        session_guid.Data1 = (unsigned long)(mix & 0xFFFFFFFFu);
        session_guid.Data2 = (unsigned short)((mix >> 32) & 0xFFFF);
        session_guid.Data3 = (unsigned short)((GetCurrentThreadId() ^ 0x5A5A) & 0xFFFF);
        for (int i = 0; i < 8; ++i) {
            mix ^= mix << 13; mix ^= mix >> 7; mix ^= mix << 17;
            session_guid.Data4[i] = (unsigned char)(mix & 0xFF);
        }

        auto *props = new Props();
        build_props(props, EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE, session_guid);
        ULONG rc = StartTraceW(&session, session_name.c_str(), &props->p);
        if (rc != ERROR_SUCCESS) {
            logf("ETW start (system logger) failed (%lu), retrying as plain real-time session", rc);
            build_props(props, EVENT_TRACE_REAL_TIME_MODE, session_guid);
            rc = StartTraceW(&session, session_name.c_str(), &props->p);
        }
        delete props;
        if (rc != ERROR_SUCCESS) {
            logf("ETW start failed (%lu) - 관리자/서비스 권한이 필요하며, 변경 이벤트만으로 계속합니다", rc);
            return false;
        }
        static const GUID kernel_file_guid = {0xEDD08927, 0x9CC4, 0x4E65, {0xB9, 0x70, 0xC2, 0x56, 0x0F, 0xB5, 0xC2, 0x89}};
        // 이벤트 12(Create)의 키워드는 CREATE(0x80)|FILEIO(0x20), 15(Read)는 READ(0x100)|FILEIO(0x20).
        // CREATE 와 READ 만 켜면 Create/Read 만 받는다. FILEIO(0x20)까지 켜면 정리/정보조회/FSCTL 등
        // 폭주 이벤트(13,14,16~34)가 초당 수만 건 밀려 대부분 유실된다 (실측: 60초에 22만 건 유실).
        // Create 이벤트로 FileObject->경로를 배우고, Read 이벤트에서 그 경로를 찾는다.
        constexpr ULONGLONG KEYWORD_READ = 0x80ULL | 0x100ULL; // CREATE | READ
        rc = EnableTraceEx2(session, &kernel_file_guid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, 4, KEYWORD_READ, 0, 0, nullptr);
        if (rc != ERROR_SUCCESS) {
            logf("ETW enable failed (%lu) - 관리자/서비스 권한이 필요하며, 변경 이벤트만으로 계속합니다", rc);
            stop_quiet();
            return false;
        }
        // 소비자 구조체는 OpenTrace 이후에도 유효해야 하므로 멤버로 둔다 (지역 변수 수명 문제 방지)
        memset(&logfile, 0, sizeof(logfile));
        logfile.LoggerName = session_name.data();
        logfile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        logfile.EventRecordCallback = &etw_callback;
        logfile.BufferCallback = &etw_buffer_callback;
        trace = OpenTraceW(&logfile);
        if (trace == (TRACEHANDLE)-1) {
            logf("ETW OpenTrace failed (%lu)", GetLastError());
            stop_quiet();
            return false;
        }
        running = true;
        g_etw_reader = this;
        g_etw_callbacks = 0;
        g_etw_buffers = 0;
        g_etw_seen = 0;
        g_etw_scope = 0;
        g_etw_samples = 0;
        g_etw_creates_scope = 0;
        g_etw_read_hit = g_etw_read_miss = 0;
        g_fo_names.clear();
        g_fo_order.clear();
        done_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // 소비 스레드는 로컬 핸들 사본으로 ProcessTrace 를 돌리고, 끝나면 done_ev 를 신호한다.
        // (ProcessTrace 는 세션을 멈춰도 곧바로 돌아오지 않을 수 있어 join 만으로는 멈출 수 없다)
        TRACEHANDLE h = trace;
        thread = std::thread([this, h] {
            TRACEHANDLE local = h;
            ULONG prc = ProcessTrace(&local, 1, nullptr, nullptr);
            logf("etw consumer: ProcessTrace returned %lu (buffers=%lld callbacks=%lld)", prc, (long long)g_etw_buffers, (long long)g_etw_callbacks);
            if (done_ev) SetEvent(done_ev);
        });
        logf("ETW Kernel-File read tracking started (session=%ls)", session_name.c_str());
        return true;
    }

    void stop_quiet() {
        if (session) {
            ControlTraceW(session, session_name.c_str(), nullptr, EVENT_TRACE_CONTROL_STOP);
            session = 0;
        }
    }

    void stop() {
        if (!running) return;
        running = false;
        logf("etw.stop: stopping session");
        stop_quiet();
        DWORD w = done_ev ? WaitForSingleObject(done_ev, 3000) : WAIT_OBJECT_0;
        logf("etw.stop: consumer %s", w == WAIT_OBJECT_0 ? "exited" : "still running");
        if (w != WAIT_OBJECT_0) {
            // ProcessTrace 가 세션 정지로 깨어나지 않는 경우: CloseTrace 로 강제 해제
            logf("etw.stop: forcing CloseTrace");
            if (trace != 0 && trace != (TRACEHANDLE)-1) CloseTrace(trace);
            w = done_ev ? WaitForSingleObject(done_ev, 2000) : WAIT_OBJECT_0;
        }
        if (thread.joinable()) {
            if (w == WAIT_OBJECT_0) {
                thread.join();
                logf("etw.stop: consumer joined");
            } else {
                // 프로세스가 곧 종료되므로 남은 스레드는 떼어낸다 (콜백은 null 가드로 무시됨)
                logf("etw.stop: consumer did not exit, detaching");
                thread.detach();
            }
        }
        if (trace != 0 && trace != (TRACEHANDLE)-1) CloseTrace(trace);
        trace = 0;
        if (done_ev && w == WAIT_OBJECT_0) {
            CloseHandle(done_ev);
            done_ev = nullptr;
        }
        g_etw_collector = nullptr;
        g_etw_reader = nullptr;
    }
};

// ------------------------------------------------------------------ 저부하 설정
static void apply_low_priority() {
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

// ------------------------------------------------------------------ 감시 루프 (다중 루트)
struct RootWatch {
    std::wstring root;
    HANDLE dir = INVALID_HANDLE_VALUE;
    HANDLE ev = nullptr;
    OVERLAPPED ov{};
    std::vector<BYTE> buffer;
};

static const DWORD WATCH_FLAGS = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;

static bool start_read(RootWatch &rw) {
    ResetEvent(rw.ev);
    if (ReadDirectoryChangesW(rw.dir, rw.buffer.data(), (DWORD)rw.buffer.size(), TRUE, WATCH_FLAGS, nullptr, &rw.ov, nullptr))
        return true;
    return GetLastError() == ERROR_IO_PENDING;
}

static int watch_all(UsageCollector &collector, const Options &opt, bool etw_on = false) {
    // 중요: RootWatch 를 vector 값으로 두면 재할당/이동 때 OVERLAPPED 주소가 바뀐다.
    // 커널은 원래 주소에 완료를 기록하므로 GetOverlappedResult 가 ERROR_IO_INCOMPLETE(996) 를 낸다.
    // 힙에 고정해 주소를 불변으로 유지한다.
    std::vector<std::unique_ptr<RootWatch>> roots;
    for (auto &root : opt.roots) {
        auto up = std::make_unique<RootWatch>();
        RootWatch &rw = *up;
        rw.root = root;
        rw.dir = CreateFileW(root.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (rw.dir == INVALID_HANDLE_VALUE) {
            logf("cannot open watch root %ls (%lu)", root.c_str(), GetLastError());
            continue;
        }
        rw.ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        rw.ov.hEvent = rw.ev;
        rw.buffer.resize(256 * 1024); // 버퍼에 여유를 둬 폭주 시 이벤트 유실을 줄인다
        if (!start_read(rw)) {
            CloseHandle(rw.ev);
            CloseHandle(rw.dir);
            continue;
        }
        logf("watching %ls", root.c_str());
        roots.push_back(std::move(up));
    }
    if (roots.empty()) return 1;
    logf("usage_detail=%s, interval=%ds, roots=%zu", opt.usage_detail ? "on" : "off", opt.interval_sec, roots.size());
    svc_set_state(SERVICE_RUNNING, 0); // 루트가 열린 뒤에야 RUNNING 보고

    std::vector<HANDLE> events;
    for (auto &up : roots) events.push_back(up->ev);
    if (g_stop_event) events.push_back(g_stop_event); // 중지 이벤트는 항상 마지막 원소
    auto started = std::chrono::steady_clock::now();
    auto last_stats = started;
    bool running = true;
    int exit_rc = 1; // 중지 요청 없이 끝나면 비정상 종료(1) → SCM 실패 복구로 재시작 유도

    while (running) {
        if (g_stop_requested) { logf("stop already requested (control handler) - leaving watch loop"); exit_rc = 0; break; } // 서비스 중지 요청
        const size_t root_count = roots.size(); // 루트가 제거되면 중지 이벤트 위치도 함께 이동한다
        DWORD w = WaitForMultipleObjects((DWORD)events.size(), events.data(), FALSE, (DWORD)opt.interval_sec * 1000);
        if (g_stop_event && w == WAIT_OBJECT_0 + root_count) {
            logf("stop requested - leaving watch loop");
            exit_rc = 0;
            break; // 중지 이벤트 -> 즉시 종료 (interval 대기와 무관)
        } else if (w == WAIT_TIMEOUT) {
            // 이벤트 없음: 유휴. 종료 조건만 확인한다 (읽기는 계속 pending).
        } else if (w >= WAIT_OBJECT_0 && w < WAIT_OBJECT_0 + root_count) {
            const size_t idx = w - WAIT_OBJECT_0;
            RootWatch &rw = *roots[idx];
            DWORD bytes = 0;
            bool ok = GetOverlappedResult(rw.dir, &rw.ov, &bytes, FALSE) != 0;
            bool lost = false; // 버퍼 넘침으로 이벤트 일부 유실 (핸들은 정상 → 재스캔만 요청하고 계속)
            if (ok) {
                std::set<std::wstring> pending;
                if (bytes == 0) {
                    lost = true;
                } else {
                    BYTE *p = rw.buffer.data();
                    for (;;) {
                        auto *fni = reinterpret_cast<FILE_NOTIFY_INFORMATION *>(p);
                        pending.insert(rw.root + L"\\" + std::wstring(fni->FileName, fni->FileNameLength / sizeof(WCHAR)));
                        if (fni->NextEntryOffset == 0) break;
                        p += fni->NextEntryOffset;
                    }
                }
                // 이벤트 직후 즉시 처리 (파일이 사라지기 전에 귀속). 비용은 폴더 캐시가 제한.
                if (!pending.empty()) collector.on_files_changed(pending);
            } else {
                DWORD err = GetLastError();
                lost = (err == ERROR_NOTIFY_ENUM_DIR); // 122: 통지 버퍼 넘침
                if (!lost) logf("GetOverlappedResult failed on %ls (err=%lu, bytes=%lu)", rw.root.c_str(), err, bytes);
            }
            if (lost) {
                logf("buffer overflow on %ls: events lost, requesting rescan", rw.root.c_str());
                collector.request_scan("events_lost", "ReadDirectoryChangesW buffer overflow - 일부 이벤트 유실, 전체 재스캔 권장");
            }
            if (ok || lost) {
                if (!start_read(rw)) {
                    logf("read failed on %ls (err=%lu), dropping that root", rw.root.c_str(), GetLastError());
                    CloseHandle(rw.ev);
                    CloseHandle(rw.dir);
                    events.erase(events.begin() + idx);
                    roots.erase(roots.begin() + idx);
                    if (roots.empty()) { logf("no watch roots left"); running = false; }
                }
            } else {
                // 핸들이 죽었다: 그 루트만 정리하고 나머지 감시는 계속한다
                CloseHandle(rw.ev);
                CloseHandle(rw.dir);
                events.erase(events.begin() + idx);
                roots.erase(roots.begin() + idx);
                if (roots.empty()) { logf("no watch roots left"); running = false; }
            }
        } else {
            logf("WaitForMultipleObjects returned unexpected w=%lu (err=%lu) - leaving watch loop", w, GetLastError());
            break;
        }
        if (etw_on) collector.flush_reads();
        if (etw_on && std::chrono::steady_clock::now() - last_stats > std::chrono::seconds(60)) {
            last_stats = std::chrono::steady_clock::now();
            unsigned long long bw = 0;
            unsigned long el = 0, rl = 0;
            if (g_etw_reader) g_etw_reader->query_stats(bw, el, rl);
            logf("etw stats: buf_cb=%lld callbacks=%lld seen=%lld in_scope=%lld fo_cache=%zu created_scope=%lld hit=%lld miss=%lld session_buffers=%llu events_lost=%lu rt_lost=%lu (read tracking %s)",
                 (long long)g_etw_buffers, (long long)g_etw_callbacks, (long long)g_etw_seen, (long long)g_etw_scope,
                 g_fo_names.size(), (long long)g_etw_creates_scope,
                 (long long)g_etw_read_hit, (long long)g_etw_read_miss, bw, el, rl, g_etw_scope > 0 ? "active" : "no events");
        }
        if (opt.runtime_sec > 0 && std::chrono::steady_clock::now() - started > std::chrono::seconds(opt.runtime_sec)) {
            running = false;
            exit_rc = 0; // 테스트 실행 종료
        }
    }
    if (etw_on) collector.flush_reads();
    logf("closing %zu watch root(s)", roots.size());
    for (auto &up : roots) {
        RootWatch &rw = *up;
        CancelIo(rw.dir);
        WaitForSingleObject(rw.ev, INFINITE);
        CloseHandle(rw.ev);
        CloseHandle(rw.dir);
    }
    logf("watch roots closed");
    return exit_rc;
}

// ------------------------------------------------------------------ Windows 서비스 모드
static SERVICE_STATUS_HANDLE g_svc_status = nullptr;
static SERVICE_STATUS g_svc_state{};

static void svc_set_state(DWORD state, DWORD wait_hint = 0) {
    if (!g_svc_status) return;
    g_svc_state.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_state.dwCurrentState = state;
    g_svc_state.dwControlsAccepted =
        (state == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    g_svc_state.dwWaitHint = wait_hint;
    g_svc_state.dwCheckPoint = (state == SERVICE_START_PENDING) ? 1 : 0;
    SetServiceStatus(g_svc_status, &g_svc_state);
}

static void WINAPI svc_ctrl_handler(DWORD code) {
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN) {
        svc_set_state(SERVICE_STOP_PENDING, 30000);
        g_stop_requested = true;
        if (g_stop_event) SetEvent(g_stop_event);
    }
}

static int collector_main(int argc, wchar_t **argv);

static int g_svc_argc = 0;
static wchar_t **g_svc_argv = nullptr; // wmain 원본 커맨드라인 (SCM 은 ServiceMain 에 인자를 넘기지 않음)

static void WINAPI svc_main(DWORD argc, wchar_t **argv) {
    // SCM 이 넘겨주는 argv[0] 이 서비스 이름이다 (설치 스크립트의 -Name 과 일치해야 한다)
    const wchar_t *svc_name = (argc > 0 && argv[0] && argv[0][0]) ? argv[0] : L"home-usage";
    logf("svc_main entered (argc=%lu, name=%ls)", argc, svc_name);
    g_svc_status = RegisterServiceCtrlHandlerW(svc_name, svc_ctrl_handler);
    if (!g_svc_status) {
        logf("RegisterServiceCtrlHandlerW failed (%lu)", GetLastError());
        return;
    }
    g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    svc_set_state(SERVICE_START_PENDING, 30000);
    logf("svc_main: START_PENDING reported, calling collector_main");

    // 중요: SCM 은 ImagePath 의 인자(--db 등)를 ServiceMain 에 넘기지 않는다(argc=1).
    // wmain 이 캡처한 원본 argv 를 재구성해 collector_main 에 넘겨야 실제 인수가 적용된다.
    std::vector<wchar_t *> full_argv;
    full_argv.push_back(const_cast<wchar_t *>(svc_name));
    for (int i = 1; i < g_svc_argc; ++i) full_argv.push_back(g_svc_argv[i]);
    int rc = collector_main((int)full_argv.size(), full_argv.data());
    logf("svc_main: collector_main returned %d", rc);

    svc_set_state(SERVICE_STOPPED);
    g_svc_state.dwWin32ExitCode = (DWORD)rc;
    SetServiceStatus(g_svc_status, &g_svc_state);
    if (g_stop_event) CloseHandle(g_stop_event);
}

// ------------------------------------------------------------------ main
static std::wstring g_service_name = L"home-usage"; // --service-name 으로 변경 가능 (테이블 수명 유지)

int wmain(int argc, wchar_t **argv) {
    g_svc_argc = argc;
    g_svc_argv = argv;
    for (int i = 0; i + 1 < argc; ++i)
        if (std::wstring(argv[i]) == L"--service-name") g_service_name = argv[i + 1];
    // 로그는 어떤 경로로 죽든 기록이 남도록 가장 먼저 연다 (--log 인수 우선)
    for (int i = 0; i + 1 < argc; ++i)
        if (std::wstring(argv[i]) == L"--log" || std::wstring(argv[i]) == L"--db") {
            if (std::wstring(argv[i]) == L"--log") {
                std::wstring lp = expand_env(argv[i + 1]);
                size_t pos = lp.find_last_of(L"\\/");
                if (pos != std::wstring::npos) CreateDirectoryW(lp.substr(0, pos).c_str(), nullptr);
                open_log_file(lp);
            }
        }
    logf("process starting (argc=%d)", argc);
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--service") {
            SERVICE_TABLE_ENTRYW table[] = {{g_service_name.data(), svc_main}, {nullptr, nullptr}};
            if (!StartServiceCtrlDispatcherW(table)) {
                DWORD err = GetLastError();
                // 서비스 전용 구조: SCM 밖에서는 서비스 모드로 동작하지 않는다.
                // 콘솔 디버깅이 필요하면 --service 없이 일반 실행할 것.
                logf("--service: StartServiceCtrlDispatcher failed (%lu) - 서비스로만 실행하세요", err);
                return (int)err;
            }
            return 0;
        }
    }
    return collector_main(argc, argv);
}

static int collector_main(int argc, wchar_t **argv) {
    Options opt;
    wchar_t home[MAX_PATH];
    DWORD home_len = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    if (home_len > 0 && home_len < MAX_PATH) opt.root = home;

    // --config 사전 스캔 (기본: %LOCALAPPDATA%\home-folders-db\home-usage.ini)
    // 서비스(LocalSystem)는 LOCALAPPDATA 가 시스템 프로필이라 사용자 ini 를 못 찾는다.
    // 그래서 --root 아래(<root>\AppData\Local\home-folders-db\home-usage.ini)의 사용자 설정도 찾아 읽는다.
    std::wstring config_path, root_hint;
    for (int i = 1; i + 1 < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--config" && config_path.empty()) config_path = argv[i + 1];
        else if (a == L"--root" && root_hint.empty()) root_hint = expand_env(argv[i + 1]);
    }
    if (config_path.empty()) {
        wchar_t localapp[MAX_PATH] = L"";
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localapp, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::wstring p = std::wstring(localapp) + L"\\home-folders-db\\home-usage.ini";
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) config_path = p;
        }
        if (config_path.empty() && !root_hint.empty()) {
            std::wstring p = root_hint + L"\\AppData\\Local\\home-folders-db\\home-usage.ini";
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) config_path = p;
        }
        if (config_path.empty()) config_path = (n > 0 && n < MAX_PATH) ? std::wstring(localapp) + L"\\home-folders-db\\home-usage.ini" : L"";
    }
    IniConfig cfg = config_path.empty() ? IniConfig{} : load_ini(config_path);
    if (!cfg.db.empty()) opt.db_path = cfg.db;
    if (!cfg.root.empty()) opt.root = cfg.root;
    if (!cfg.log.empty()) opt.log_path = cfg.log;
    if (cfg.usage_detail == 1) opt.usage_detail = true;
    if (cfg.subtree_enabled >= 0) opt.subtree_enabled = cfg.subtree_enabled == 1;
    if (cfg.track_files >= 0) opt.track_files = cfg.track_files == 1;
    if (cfg.track_all_files >= 0) opt.track_all_files = cfg.track_all_files == 1;
    opt.subtrees = cfg.subtrees;
    std::vector<std::wstring> excludes = cfg.excludes;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return (i + 1 < argc) ? argv[++i] : L""; };
        if (a == L"--db") opt.db_path = next();
        else if (a == L"--root") opt.roots.push_back(next()); // 반복 가능: 드라이브 단위 등 여러 루트
        else if (a == L"--config") { ++i; }
        else if (a == L"--usage-detail") opt.usage_detail = true;
        else if (a == L"--no-etw") opt.use_etw = false;
        else if (a == L"--no-subtree") opt.subtree_enabled = false;
        else if (a == L"--track-files") opt.track_files = true;
        else if (a == L"--no-track-files") opt.track_files = false;
        else if (a == L"--track-all-files") opt.track_all_files = true;
        else if (a == L"--no-track-all-files") opt.track_all_files = false;
        else if (a == L"--subtree") opt.subtrees.push_back(normalize_path_key(next()));
        else if (a == L"--exclude") excludes.push_back(normalize_path_key(next()));
        else if (a == L"--hide") opt.hide_console = true;
        else if (a == L"--log") opt.log_path = expand_env(next());
        else if (a == L"--runtime") opt.runtime_sec = _wtoi(next().c_str());
        else if (a == L"--interval") opt.interval_sec = (std::max)(1, (int)_wtoi(next().c_str()));
        else if (a == L"--verbose") g_verbose = true;
        else if (a == L"--help" || a == L"-h") {
            std::fwprintf(stdout,
                          L"home-usage [--config ini] [--db db] [--root dir] [--exclude path]... "
                          L"[--usage-detail] [--no-subtree] [--subtree dir]... [--track-files|--no-track-files] "
                          L"[--hide] [--log file] [--runtime sec] [--interval sec] [--verbose]\n");
            return 0;
        }
    }
    if (opt.roots.empty() && !opt.root.empty()) opt.roots.push_back(opt.root);
    // 기본 추적 subtree: <root>\AppData\Local\copilot.
    // 서비스(LocalSystem)는 LOCALAPPDATA 가 시스템 프로필이라 --root 기준으로 계산해야 한다.
    if (opt.subtree_enabled && opt.subtrees.empty() && !opt.root.empty())
        opt.subtrees.push_back(normalize_path_key(opt.root + L"\\AppData\\Local\\copilot"));
    // 예외 경로가 하나도 없으면 Windows 기본 임시 디렉토리와 자격증명 폴더를 제외한다
    if (excludes.empty()) {
        for (const wchar_t *def : {L"%TEMP%", L"%TMP%", L"C:\\Windows\\Temp"})
            excludes.push_back(normalize_path_key(def));
        if (!opt.root.empty()) {
            for (const wchar_t *sub : {L"\\.ssh", L"\\.azure", L"\\.gnupg"})
                excludes.push_back(normalize_path_key(opt.root + sub));
        }
    }
    opt.excludes = excludes;
    if (!opt.log_path.empty()) {
        size_t pos = opt.log_path.find_last_of(L"\\/");
        if (pos != std::wstring::npos) CreateDirectoryW(opt.log_path.substr(0, pos).c_str(), nullptr);
        open_log_file(opt.log_path);
    }
    if (opt.hide_console && GetConsoleWindow()) ShowWindow(GetConsoleWindow(), SW_HIDE);

    // 단일 인스턴스: 서비스(세션 0)와 사용자 실행(세션 1+)을 모두 막기 위해 Global 뮤텍스를 쓴다.
    // Global 생성 권한이 없으면 세션 내 Local 뮤텍스로 폴백한다.
    // (로그 파일을 연 뒤에 검사해야 종료 사유가 서비스 로그에 남는다)
    HANDLE instance = CreateMutexW(nullptr, FALSE, L"Global\\home-usage-collector");
    if (!instance) instance = CreateMutexW(nullptr, FALSE, L"home-usage-collector");
    if (instance && GetLastError() == ERROR_ALREADY_EXISTS) {
        logf("another home-usage collector is already running; exiting (exit=1 so SCM failure-restart can retry)");
        return 1; // 0이 아닌 코드: SCM 실패 재시작(60초 후)이 발동되어 eventually 서비스가 맡는다
    }
    (void)instance; // 프로세스 종료 시 OS가 해제한다

    if (opt.root.empty()) {
        logf("USERPROFILE not set; pass --root");
        return 2;
    }

    apply_low_priority();
    // 상대 DB 경로는 현재 디렉터리(서비스=C:\Windows\System32)가 아닌 exe 폴더 기준으로 해석한다
    if (!opt.db_path.empty() && opt.db_path[0] != L'\\' &&
        !(opt.db_path.size() > 1 && opt.db_path[1] == L':')) {
        wchar_t exe_path[MAX_PATH * 2];
        DWORD n = GetModuleFileNameW(nullptr, exe_path, MAX_PATH * 2);
        if (n > 0) {
            std::wstring dir(exe_path, n);
            size_t pos = dir.find_last_of(L'\\');
            if (pos != std::wstring::npos) opt.db_path = dir.substr(0, pos + 1) + opt.db_path;
        }
    }
    logf("collector_main: opening db %ls (usage_detail=%d subtree_enabled=%d subtrees=%zu track_files=%d track_all_files=%d)",
         opt.db_path.c_str(), opt.usage_detail ? 1 : 0, opt.subtree_enabled ? 1 : 0, opt.subtrees.size(),
         opt.track_files ? 1 : 0, opt.track_all_files ? 1 : 0);
    Sqlite db;
    if (!db.open(opt.db_path)) {
        logf("cannot open database");
        return 2;
    }
    logf("collector_main: db opened, initializing collector");
    UsageCollector collector(db, opt);
    collector.set_self_db_path(opt.db_path);
    collector.set_excludes(opt.excludes);
    if (!collector.init()) {
        logf("cannot initialize tables");
        return 2;
    }
    logf("collector_main: init done (folders loaded), roots=%zu", opt.roots.size());
    EtwReader etw;
    bool etw_on = false;
    if (opt.use_etw) {
        g_etw_roots_low.clear();
        for (auto &r : opt.roots) g_etw_roots_low.push_back(normalize_path_key(r));
        std::wstring session = L"home-usage-" + std::to_wstring(GetCurrentProcessId());
        etw_on = etw.start(session, &collector);
    }
    int rc = watch_all(collector, opt, etw_on);
    etw.stop();
    collector.finalize_cache();
    if (db.close) db.close(db.db);
    logf("stopped (rc=%d)", rc);
    return rc;
}
