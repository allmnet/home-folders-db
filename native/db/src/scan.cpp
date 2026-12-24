// home-db scan: Home/AppData 폴더 -> 프로그램 연결 DB 수집기
#include "common.h"

#include <tlhelp32.h>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "json.h"
#include "query.h"
#include "scan.h"

using namespace hdb;

namespace {

constexpr DWORD REPARSE = FILE_ATTRIBUTE_REPARSE_POINT;

const std::set<std::wstring> HOME_SKIP = {
    L"appdata", L"application data", L"cookies", L"local settings", L"my documents", L"nethood",
    L"printhood", L"recent", L"sendto", L"templates", L"start menu"};
const std::set<std::wstring> STANDARD_HOME = {
    L"desktop", L"documents", L"downloads", L"pictures", L"music", L"videos", L"onedrive",
    L"saved games", L"contacts", L"favorites", L"links", L"searches", L"3d objects"};
const std::vector<std::wstring> EDITOR_EXT_ROOTS = {
    L".vscode\\extensions", L".vscode-insiders\\extensions", L".vscodium\\extensions",
    L".cursor\\extensions", L".windsurf\\extensions"};
const std::set<std::wstring> DOT_CONTAINER_SEGMENTS = {L"share", L"state", L"lib", L"registry",
                                                      L"extensions", L"install", L"bin"};
const std::set<std::wstring> DOT_SKIP_ROOTS = {L".ssh", L".azure", L".gnupg", L".aws", L".password-store", L".kube"};
const std::map<std::wstring, std::pair<std::wstring, std::string>> REGENERABLE = {
    {L"node_modules", {L"Node.js", "의존성 패키지 — npm/pnpm install로 재생성"}},
    {L".venv", {L"Python", "가상환경 — 재생성 시 패키지 재설치 필요"}},
    {L"venv", {L"Python", "가상환경 — 재생성 시 패키지 재설치 필요"}},
    {L".pytest_cache", {L"Python", "pytest 캐시"}},
    {L".mypy_cache", {L"Python", "mypy 캐시"}},
    {L".tox", {L"Python", "tox 테스트 환경"}},
    {L"target", {L"Rust", "Cargo 컴파일 산출물 — cargo build로 재생성"}},
    {L".next", {L"Next.js", "프레임워크 캐시/산출물"}},
    {L".nuxt", {L"Nuxt", "프레임워크 캐시/산출물"}},
    {L".svelte-kit", {L"SvelteKit", "프레임워크 캐시"}},
    {L".dart_tool", {L"Flutter", "pub 캐시 — flutter pub get으로 재생성"}},
    {L"coverage", {L"", "커버리지 산출물"}},
    {L"htmlcov", {L"Python", "커버리지 리포트"}},
    {L".cache", {L"", "프로젝트 로컬 캐시"}},
    {L"build", {L"", "빌드 산출물 (내용 확인 권장)"}},
    {L"dist", {L"", "배포 산출물 (내용 확인 권장)"}},
    {L"out", {L"", "빌드 산출물 (내용 확인 권장)"}},
};

using RegProg = hdb::RegProgram;

using FolderInfo = hdb::FolderStats;

// ------------------------------------------------------------------ Restart Manager 선언
// (SDK 에 rstrtmgr.h 가 없는 환경이 있어 필요한 부분만 직접 선언. rstrtmgr.lib/dll 은 시스템에 있음)
#define RM_MAX_APP_NAME 255
#define RM_MAX_SVC_NAME 63
#define RM_SESSION_KEY_LEN (RM_MAX_APP_NAME + RM_MAX_SVC_NAME)
struct RM_UNIQUE_PROCESS {
    DWORD dwProcessId;
    FILETIME ProcessStartTime;
};
enum RM_APP_TYPE { RmUnknownApp = 0, RmMainWindow = 1, RmOtherWindow = 2, RmService = 3, RmExplorer = 4, RmConsole = 5, RmCritical = 1000 };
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

std::wstring exe_of_pid(DWORD pid);

// 이 파일을 열고 있는 프로세스 이름 목록 (Restart Manager — 안전하고 유한 시간)
std::vector<std::wstring> processes_using(const std::wstring &file) {
    std::vector<std::wstring> out;
    DWORD session = 0;
    wchar_t key[RM_SESSION_KEY_LEN + 1] = {};
    if (RmStartSession(&session, 0, key) != ERROR_SUCCESS) return out;
    const wchar_t *files[] = {file.c_str()};
    if (RmRegisterResources(session, 1, files, 0, nullptr, 0, nullptr) == ERROR_SUCCESS) {
        UINT needed = 0, count = 0;
        DWORD reason = RmRebootReasonNone_;
        DWORD rc = RmGetList(session, &needed, &count, nullptr, &reason);
        if (rc == ERROR_MORE_DATA && needed > 0) {
            std::vector<RM_PROCESS_INFO> info(needed);
            count = needed;
            if (RmGetList(session, &needed, &count, info.data(), &reason) == ERROR_SUCCESS) {
                for (UINT i = 0; i < count; ++i) {
                    DWORD pid = info[i].Process.dwProcessId;
                    if (pid <= 4) continue;
                    std::wstring exe = exe_of_pid(pid);
                    std::wstring name = exe.empty() ? std::wstring(info[i].strAppName)
                                                   : exe.substr(exe.find_last_of(L'\\') + 1);
                    if (!name.empty()) out.push_back(name);
                }
            }
        }
    }
    RmEndSession(session);
    return out;
}

// ------------------------------------------------------------------ 문자열
std::wstring norm_w(const std::wstring &in) {
    std::wstring s = lower_w(in);
    std::wstring out;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c == L'(') { // (버전) 괄호 내용 제거
            size_t close = s.find(L')', i);
            if (close != std::wstring::npos) { i = close; continue; }
        }
        if (iswalnum(c) || c >= 0x80) out += c;
    }
    return out;
}

// ------------------------------------------------------------------ 폴더 스캔
// 대소문자 무시 접미사 비교 (할당 없이 .exe 판정)
static bool ends_with_ci(const wchar_t *s, const wchar_t *suffix) {
    size_t n = wcslen(s), m = wcslen(suffix);
    return n >= m && _wcsicmp(s + n - m, suffix) == 0;
}

using StopPredicate = std::function<bool(const std::wstring &full_low, const wchar_t *name_low)>;
using StoppedDir = std::pair<std::wstring, FolderInfo>;

static FolderInfo scan_folder_ex(const std::wstring &top, const StopPredicate &stop,
                                 std::vector<StoppedDir> *stopped, int guard);

FolderInfo scan_folder(const std::wstring &top) { return scan_folder_ex(top, {}, nullptr, 0); }

// stop 이 참인 디렉터리는 내려가지 않고 따로 스캔한 뒤, 그 통계를 부모에 합산한다.
// (부모 워크와 하위 스캔이 같은 파일을 두 번 걷지 않도록)
static FolderInfo scan_folder_ex(const std::wstring &top, const StopPredicate &stop,
                                 std::vector<StoppedDir> *stopped, int guard) {
    FolderInfo fi;
    ULARGE_INTEGER newest{}, oldest{};
    bool has_new = false, has_old = false;
    std::string child_newest, child_oldest;
    // 사용중 판정용: 가장 최근 수정된 파일 3개만 유지
    std::vector<std::pair<ULONGLONG, std::wstring>> probes;
    std::vector<std::pair<std::wstring, int>> stack{{top, 0}};
    while (!stack.empty()) {
        auto [dir, depth] = stack.back();
        stack.pop_back();
        std::wstring pattern = dir + L"\\*";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (fd.dwFileAttributes & REPARSE) continue;
                fi.dirs++;
                std::wstring child = dir + L"\\" + fd.cFileName;
                if (stop && guard < 32 && stop(lower_w(child), fd.cFileName)) {
                    std::vector<StoppedDir> nested;
                    FolderInfo ci = scan_folder_ex(child, stop, stopped ? &nested : nullptr, guard + 1);
                    fi.size += ci.size;
                    fi.files += ci.files;
                    fi.dirs += ci.dirs;
                    if (!ci.newest.empty() && (child_newest.empty() || ci.newest > child_newest)) child_newest = ci.newest;
                    if (!ci.oldest.empty() && (child_oldest.empty() || ci.oldest < child_oldest)) child_oldest = ci.oldest;
                    for (auto &[k, v] : ci.exts) fi.exts[k] += v;
                    for (auto &s : ci.samples) { if (fi.samples.size() >= 40) break; fi.samples.push_back(s); }
                    for (auto &x : ci.exes) { if (fi.exes.size() >= 30) break; fi.exes.push_back(x); }
                    for (auto &p : ci.probe_files) { if (fi.probe_files.size() >= 32) break; fi.probe_files.push_back(p); }
                    // 재생성 디렉터리 안쪽에 중첩된 다른 재생성 디렉터리는 행으로 만들지 않는다 (가장 바깥쪽만)
                    if (stopped && guard == 0) {
                        for (auto &row : nested) stopped->push_back(std::move(row));
                        stopped->push_back({child, std::move(ci)});
                    }
                } else {
                    stack.push_back({child, depth + 1});
                }
            } else {
                fi.size += ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                fi.files++;
                ULARGE_INTEGER t;
                t.LowPart = fd.ftLastWriteTime.dwLowDateTime;
                t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                if (!has_new || t.QuadPart > newest.QuadPart) { newest = t; has_new = true; }
                if (!has_old || t.QuadPart < oldest.QuadPart) { oldest = t; has_old = true; }
                // 전체 경로는 probe 후보/exe 일 때만 만든다 (파일당 할당 제거)
                bool need_path = probes.size() < 3;
                if (!need_path) {
                    size_t min_i = 0;
                    for (size_t i = 1; i < 3; ++i)
                        if (probes[i].first < probes[min_i].first) min_i = i;
                    need_path = t.QuadPart > probes[min_i].first;
                }
                bool want_exe = depth <= 4 && fi.exes.size() < 30 && ends_with_ci(fd.cFileName, L".exe");
                if (need_path || want_exe) {
                    std::wstring full = dir + L"\\" + fd.cFileName;
                    if (need_path) {
                        if (probes.size() < 3) {
                            probes.push_back({t.QuadPart, full});
                        } else {
                            size_t min_i = 0;
                            for (size_t i = 1; i < 3; ++i)
                                if (probes[i].first < probes[min_i].first) min_i = i;
                            probes[min_i] = {t.QuadPart, full};
                        }
                    }
                    if (want_exe) fi.exes.push_back(std::move(full));
                }
                if (const wchar_t *dot = wcsrchr(fd.cFileName, L'.'); dot && dot[1]) {
                    std::wstring ext(dot);
                    CharLowerBuffW(ext.data(), (DWORD)ext.size());
                    fi.exts[utf8_from_w(ext)]++;
                }
                if (depth <= 1 && fi.samples.size() < 40) fi.samples.push_back(utf8_from_w(fd.cFileName));
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (has_new) { FILETIME ft{newest.LowPart, (DWORD)newest.HighPart}; fi.newest = filetime_to_local_iso(ft); }
    if (has_old) { FILETIME ft{oldest.LowPart, (DWORD)oldest.HighPart}; fi.oldest = filetime_to_local_iso(ft); }
    if (!child_newest.empty() && (fi.newest.empty() || child_newest > fi.newest)) fi.newest = child_newest;
    if (!child_oldest.empty() && (fi.oldest.empty() || child_oldest < fi.oldest)) fi.oldest = child_oldest;
    for (auto &[ft, path] : probes) fi.probe_files.push_back(path);
    return fi;
}

// ------------------------------------------------------------------ 레지스트리
std::vector<RegProg> registry_programs() {
    std::vector<RegProg> out;
    std::set<std::wstring> seen;
    struct Hive { HKEY hive; const wchar_t *path; };
    const Hive keys[] = {
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
    };
    for (auto &k : keys) {
        HKEY root;
        if (RegOpenKeyExW(k.hive, k.path, 0, KEY_READ, &root) != ERROR_SUCCESS) continue;
        for (DWORD i = 0;; ++i) {
            wchar_t sub[512];
            DWORD sub_len = 512;
            if (RegEnumKeyExW(root, i, sub, &sub_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            HKEY sk;
            if (RegOpenKeyExW(root, sub, 0, KEY_READ, &sk) != ERROR_SUCCESS) continue;
            auto val = [&](const wchar_t *n) -> std::wstring {
                wchar_t buf[4096];
                DWORD size = sizeof(buf), type = 0;
                if (RegQueryValueExW(sk, n, nullptr, &type, (BYTE *)buf, &size) == ERROR_SUCCESS &&
                    (type == REG_SZ || type == REG_EXPAND_SZ) && size >= 2)
                    return trim_w(std::wstring(buf, size / sizeof(wchar_t) - 1));
                return {};
            };
            RegProg p;
            p.name = val(L"DisplayName");
            if (!p.name.empty()) {
                p.publisher = val(L"Publisher");
                p.version = val(L"DisplayVersion");
                p.install_location = val(L"InstallLocation");
                p.uninstall = val(L"UninstallString");
                p.icon = val(L"DisplayIcon");
                std::wstring key = lower_w(p.name + L"|" + p.version + L"|" + p.install_location);
                if (!seen.count(key)) {
                    seen.insert(key);
                    out.push_back(std::move(p));
                }
            }
            RegCloseKey(sk);
        }
        RegCloseKey(root);
    }
    return out;
}

// ------------------------------------------------------------------ 에디터 확장
void list_dirs(const std::wstring &path, std::vector<std::wstring> &out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."))
            out.push_back(path + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

bool read_file_utf8(const std::wstring &path, std::string &out) {
    FILE *f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

// schema.sql 탐색: exe 폴더에서 위로 6단계(예: native/db/build/Release -> 레포 루트) + 현재 디렉터리 폴백.
// 작업 디렉터리에만 의존하면 다른 위치에서 실행한 스캔이 조용히 스키마 없이 진행된다.
// 실행 파일이 있는 디렉터리 (MSIX 처럼 CWD 가 다른 곳일 때 데이터 파일 탐색 기준)
std::wstring exe_dir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0) return {};
    std::wstring dir(buf, n);
    size_t pos = dir.find_last_of(L'\\');
    if (pos != std::wstring::npos) dir.resize(pos);
    return dir;
}

bool load_schema(std::string &out) {
    std::wstring dir = exe_dir();
    for (int i = 0; i < 6 && !dir.empty(); ++i) {
        if (read_file_utf8(dir + L"\\schema.sql", out)) return true;
        size_t pos = dir.find_last_of(L'\\');
        if (pos == std::wstring::npos) break;
        dir.resize(pos);
    }
    return read_file_utf8(L"schema.sql", out);
}

bool folders_path_is_nocase(Sqlite &db) {
    Stmt st(db, "SELECT sql FROM sqlite_master WHERE type='table' AND name='folders'");
    if (!st.step()) return true; // 테이블이 아직 없으면 스키마 생성에 맡긴다
    std::string low = st.col_text(0);
    for (auto &c : low) c = (char)tolower((unsigned char)c);
    return low.find("collate nocase") != std::string::npos;
}

// 기존 DB의 folders.path 를 대소문자 무시 UNIQUE 로 바꾼다.
// Windows 경로는 대소문자를 구분하지 않으므로 BINARY collation 에서는 중복 행이 생길 수 있다.
// 대소문자만 다른 중복 행이 있으면 가장 작은 id 를 정규 행으로 남기고 자식 참조를 그쪽으로 옮긴다.
void migrate_folders_path_nocase(Sqlite &db) {
    if (scalar_i64(db, "SELECT count(*) FROM sqlite_master WHERE name='folders'") == 0) return;
    if (folders_path_is_nocase(db)) return;
    logf("[migrate] folders.path 를 COLLATE NOCASE 로 변환합니다");
    db.run("DROP TABLE IF EXISTS temp.dupmap;");
    db.run("PRAGMA foreign_keys=OFF;");
    // DROP TABLE 후 RENAME 시점에 뷰(v_*)가 folders 를 참조하면 SQLite 가 뷰를 검증해 실패하므로
    // rename 동안만 레거시 동작(뷰/자식 FK 이름 미갱신)으로 바꿔 둔다.
    db.run("PRAGMA legacy_alter_table=ON;");
    if (!db.run("BEGIN IMMEDIATE;")) {
        db.run("PRAGMA legacy_alter_table=OFF;");
        db.run("PRAGMA foreign_keys=ON;");
        return;
    }
    bool ok = true;
    auto run_ok = [&](const std::string &sql) {
        if (ok && !db.run(sql)) ok = false;
    };
    run_ok("CREATE TEMP TABLE dupmap(old_id INTEGER PRIMARY KEY, new_id INTEGER NOT NULL);");
    run_ok("INSERT INTO dupmap SELECT f.id,"
           " (SELECT min(f2.id) FROM folders f2 WHERE lower(f2.path)=lower(f.path))"
           " FROM folders f"
           " WHERE EXISTS (SELECT 1 FROM folders f3 WHERE lower(f3.path)=lower(f.path) AND f3.id<>f.id)"
           " AND f.id <> (SELECT min(f4.id) FROM folders f4 WHERE lower(f4.path)=lower(f.path));");
    long long dups = ok ? scalar_i64(db, "SELECT count(*) FROM dupmap") : 0;
    if (ok && dups > 0) {
        for (const char *t : {"executables", "folder_programs", "folder_notes", "program_folder_usage",
                              "folder_seen_runs", "folder_program_seen_runs", "folder_flags", "files",
                              "recycled_items", "tistory_posts"}) {
            run_ok(std::string("UPDATE OR IGNORE ") + t +
                   " SET folder_id=(SELECT new_id FROM dupmap WHERE old_id=" + t + ".folder_id)"
                   " WHERE folder_id IN (SELECT old_id FROM dupmap);");
            run_ok(std::string("DELETE FROM ") + t + " WHERE folder_id IN (SELECT old_id FROM dupmap);");
        }
        run_ok("DELETE FROM folders WHERE id IN (SELECT old_id FROM dupmap);");
        logf("[migrate] 대소문자 중복 폴더 행 %lld개를 정규 행으로 통합했습니다", dups);
    }
    run_ok("DROP TABLE IF EXISTS folders_new;");
    run_ok("CREATE TABLE folders_new ("
           " id INTEGER PRIMARY KEY,"
           " path TEXT NOT NULL UNIQUE COLLATE NOCASE,"
           " name TEXT NOT NULL,"
           " parent_path TEXT,"
           " root_type TEXT NOT NULL,"
           " size_bytes INTEGER NOT NULL DEFAULT 0,"
           " file_count INTEGER NOT NULL DEFAULT 0,"
           " dir_count INTEGER NOT NULL DEFAULT 0,"
           " newest_mtime TEXT,"
           " oldest_mtime TEXT,"
           " sample_files TEXT,"
           " top_extensions TEXT,"
           " is_present INTEGER NOT NULL DEFAULT 1,"
           " is_reparse INTEGER NOT NULL DEFAULT 0,"
           " in_use_now INTEGER NOT NULL DEFAULT 0,"
           " in_use_by TEXT,"
           " folder_kind TEXT,"
           " cleanup_action TEXT NOT NULL DEFAULT 'review',"
           " first_seen_at TEXT NOT NULL,"
           " last_seen_at TEXT NOT NULL,"
           " scan_run_id INTEGER REFERENCES scan_runs(id)"
           ");");
    run_ok("INSERT INTO folders_new(id,path,name,parent_path,root_type,size_bytes,file_count,dir_count,"
           "newest_mtime,oldest_mtime,sample_files,top_extensions,is_present,is_reparse,in_use_now,in_use_by,"
           "folder_kind,cleanup_action,first_seen_at,last_seen_at,scan_run_id)"
           " SELECT id,path,name,parent_path,root_type,size_bytes,file_count,dir_count,"
           "newest_mtime,oldest_mtime,sample_files,top_extensions,is_present,is_reparse,in_use_now,in_use_by,"
           "folder_kind,cleanup_action,first_seen_at,last_seen_at,scan_run_id FROM folders;");
    run_ok("DROP TABLE folders;");
    run_ok("ALTER TABLE folders_new RENAME TO folders;");
    run_ok("CREATE INDEX IF NOT EXISTS idx_folders_root ON folders(root_type, is_present);");
    run_ok("CREATE INDEX IF NOT EXISTS idx_folders_size ON folders(size_bytes DESC);");
    run_ok("DROP TABLE IF EXISTS temp.dupmap;");
    if (!ok) {
        logf("[migrate] WARNING: folders.path 변환 실패 - 변경을 롤백합니다");
        db.run("ROLLBACK;");
        db.run("DROP TABLE IF EXISTS temp.dupmap;");
    } else {
        db.run("COMMIT;");
    }
    db.run("PRAGMA legacy_alter_table=OFF;");
    db.run("PRAGMA foreign_keys=ON;");
    if (ok && !folders_path_is_nocase(db))
        logf("[migrate] WARNING: folders.path collation 변환이 적용되지 않았습니다");
}

std::vector<RegProg> editor_extensions() {
    std::vector<RegProg> out;
    std::set<std::wstring> seen;
    std::wstring home = home_dir();
    for (auto &rel : EDITOR_EXT_ROOTS) {
        std::vector<std::wstring> dirs;
        list_dirs(home + L"\\" + rel, dirs);
        for (auto &d : dirs) {
            std::wstring base = d.substr(d.find_last_of(L'\\') + 1);
            if (seen.count(lower_w(base))) continue;
            seen.insert(lower_w(base));
            RegProg p;
            std::string pkg;
            if (read_file_utf8(d + L"\\package.json", pkg)) {
                try {
                    Json j = JsonParser(pkg).parse();
                    std::string disp = j.get_str("displayName");
                    p.name = w_from_utf8(disp.find('%') == std::string::npos && !disp.empty() ? disp : j.get_str("name"));
                    p.publisher = w_from_utf8(j.get_str("publisher"));
                    const Json &ver = j.get("version");
                    if (ver.is_str()) p.version = w_from_utf8(ver.str());
                    else if (ver.is_num()) p.version = std::to_wstring((long long)ver.num());
                } catch (...) {
                }
            }
            if (p.name.empty()) {
                std::wstring b = base;
                size_t dash = b.find(L'-');
                std::wstring pub_name = dash == std::wstring::npos ? b : b.substr(0, dash);
                size_t dot = pub_name.find(L'.');
                if (dot != std::wstring::npos) {
                    p.publisher = pub_name.substr(0, dot);
                    p.name = pub_name.substr(dot + 1);
                } else {
                    p.name = pub_name;
                }
            }
            if (!p.name.empty()) {
                p.install_location = d;
                out.push_back(std::move(p));
            }
        }
    }
    return out;
}

// ------------------------------------------------------------------ 프로세스
struct ProcInfo {
    std::wstring name;
    std::wstring exe;
};

std::vector<ProcInfo> running_processes() {
    std::vector<ProcInfo> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!h) continue;
            wchar_t path[MAX_PATH * 2];
            DWORD size = MAX_PATH * 2;
            if (QueryFullProcessImageNameW(h, 0, path, &size)) out.push_back({pe.szExeFile, std::wstring(path, size)});
            CloseHandle(h);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

std::wstring exe_of_pid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t path[MAX_PATH * 2];
    DWORD size = MAX_PATH * 2;
    std::wstring result;
    if (QueryFullProcessImageNameW(h, 0, path, &size)) result.assign(path, size);
    CloseHandle(h);
    return result;
}

// ------------------------------------------------------------------ ini/옵션
struct ScanOptions {
    std::wstring db_path = L"data\\home_folders.db";
    bool no_home = false, quick = false, known_only = false, usage_detail = false, no_probe = false;
    // 하위 폴더 트리 추적(기본: %LOCALAPPDATA%\copilot 아래 모든 디렉터리)
    bool subtree_enabled = true;
    bool track_files = false; // opt-in: subtree 아래 개별 파일 행/사용 기록 저장
    bool track_all_files = false; // opt-in: Home 전체 파일 인벤토리를 files 에 저장 (수집기 파일 사용 기록도 전체로)
    // Home 프로젝트 하위 재생성 디렉터리 / dot 폴더 하위 디렉터리 행을 만들 최소 크기(MB). 0 = 크기 무관 전부 추적
    long long subdir_min_mb = 10;
    long long dot_subdir_min_mb = 1;
    std::vector<std::wstring> subtrees;
    std::wstring mappings = L"known_mappings.json";
    std::wstring local_mappings = L"known_mappings_local.json";
};

std::vector<KMap> load_mappings(const std::wstring &path) {
    std::vector<KMap> out;
    std::string content;
    if (!read_file_utf8(path, content)) return out;
    try {
        Json j = JsonParser(content).parse();
        for (auto &item : j.arr()) {
            KMap m;
            m.pattern = item.get_str("pattern");
            m.program = item.get_str("program_name");
            m.publisher = item.get_str("publisher");
            m.kind = item.get_str("folder_kind");
            m.action = item.get_str("cleanup_action");
            m.note = item.get_str("note_kr");
            if (!m.pattern.empty()) out.push_back(std::move(m));
        }
    } catch (const std::exception &e) {
        logf("mappings parse error: %s", e.what());
    }
    return out;
}

bool read_ini(const std::wstring &path, ScanOptions &opt) {
    std::string content;
    if (!read_file_utf8(path, content)) return false;
    size_t start = 0;
    while (start <= content.size()) {
        size_t end = content.find('\n', start);
        std::string line = content.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start = end == std::string::npos ? content.size() + 1 : end + 1;
        std::wstring w = trim_w(w_from_utf8(line));
        if (w.empty() || w[0] == L'#' || w[0] == L';') continue;
        size_t eq = w.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = lower_w(trim_w(w.substr(0, eq)));
        std::wstring val = trim_w(w.substr(eq + 1));
        if (key == L"db") opt.db_path = expand_env(val);
        else if (key == L"mappings") opt.mappings = expand_env(val);
        else if (key == L"local_mappings") opt.local_mappings = expand_env(val);
        else if (key == L"subtree_enabled") opt.subtree_enabled = (val == L"1" || lower_w(val) == L"true");
        else if (key == L"track_files") opt.track_files = (val == L"1" || lower_w(val) == L"true");
        else if (key == L"track_all_files") opt.track_all_files = (val == L"1" || lower_w(val) == L"true");
        else if (key == L"subdir_min_mb") opt.subdir_min_mb = (std::max)(0LL, std::wcstoll(val.c_str(), nullptr, 10));
        else if (key == L"dot_subdir_min_mb") opt.dot_subdir_min_mb = (std::max)(0LL, std::wcstoll(val.c_str(), nullptr, 10));
        else if (key == L"subtree") opt.subtrees.push_back(expand_env(val));
    }
    return true;
}

// subtree 경로 정규화: 환경변수 확장, 후행 슬래시 제거, 원래 표기(대소문자) 보존
std::wstring clean_dir_path(const std::wstring &raw) {
    std::wstring s = trim_w(expand_env(raw));
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    std::replace(s.begin(), s.end(), L'/', L'\\');
    return s;
}

// ------------------------------------------------------------------ 하위 폴더 트리 스캔
// 지정한 subtree 루트(기본 %LOCALAPPDATA%\copilot) 아래의 모든 디렉터리를
// 한 번의 재귀 순회로 훑어 각 디렉터리의 재귀 통계(용량/파일 수/하위 폴더 수)를
// bottom-up 으로 집계한다. reparse point(심볼릭 링크/정션)는 따라가지 않는다.
constexpr int SUBTREE_MAX_DEPTH = 64;

struct SubtreeFile {
    std::wstring path, name;
    long long size = 0;
    std::string mtime;
};

struct SubtreeDir {
    std::wstring path, name, parent_path;
    FolderStats stats;
    std::vector<SubtreeFile> direct_files; // track_files=1 일 때만 채운다
    std::vector<std::unique_ptr<SubtreeDir>> children;
};

bool collect_direct_files(const std::wstring &dir, std::vector<SubtreeFile> &out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        SubtreeFile f;
        f.name = fd.cFileName;
        f.path = dir + L"\\" + fd.cFileName;
        f.size = ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        FILETIME ft = fd.ftLastWriteTime;
        f.mtime = filetime_to_local_iso(ft);
        out.push_back(std::move(f));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

std::unique_ptr<SubtreeDir> scan_tree_dir(const std::wstring &dir, const std::wstring &name,
                                          const std::wstring &parent_path, bool track_files, int depth) {
    auto node = std::make_unique<SubtreeDir>();
    node->path = dir;
    node->name = name;
    node->parent_path = parent_path;
    bool has_new = false, has_old = false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (fd.dwFileAttributes & REPARSE) continue;
                if (depth + 1 > SUBTREE_MAX_DEPTH) continue;
                std::wstring cname = fd.cFileName;
                std::wstring cpath = dir + L"\\" + cname;
                auto child = scan_tree_dir(cpath, cname, dir, track_files, depth + 1);
                if (!child) continue;
                // 자식의 재귀 통계를 부모에 합산
                node->stats.size += child->stats.size;
                node->stats.files += child->stats.files;
                node->stats.dirs += 1 + child->stats.dirs;
                if (!child->stats.newest.empty() &&
                    (node->stats.newest.empty() || child->stats.newest > node->stats.newest))
                    node->stats.newest = child->stats.newest;
                if (!child->stats.oldest.empty() &&
                    (node->stats.oldest.empty() || child->stats.oldest < node->stats.oldest))
                    node->stats.oldest = child->stats.oldest;
                for (auto &[k, v] : child->stats.exts) node->stats.exts[k] += v;
                for (auto &s : child->stats.samples) {
                    if (node->stats.samples.size() >= 40) break;
                    node->stats.samples.push_back(s);
                }
                node->children.push_back(std::move(child));
            } else {
                long long sz = ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                node->stats.size += sz;
                node->stats.files++;
                std::string mt = filetime_to_local_iso(fd.ftLastWriteTime);
                if (!mt.empty()) {
                    if (!has_new || mt > node->stats.newest) { node->stats.newest = mt; has_new = true; }
                    if (!has_old || mt < node->stats.oldest) { node->stats.oldest = mt; has_old = true; }
                }
                std::wstring fname = fd.cFileName;
                size_t dot = fname.find_last_of(L'.');
                if (dot != std::wstring::npos && dot + 1 < fname.size())
                    node->stats.exts[utf8_from_w(lower_w(fname.substr(dot)))]++;
                if (node->stats.samples.size() < 20) node->stats.samples.push_back(utf8_from_w(fname));
                if (track_files) {
                    SubtreeFile f;
                    f.name = fname;
                    f.path = dir + L"\\" + fname;
                    f.size = sz;
                    f.mtime = mt;
                    node->direct_files.push_back(std::move(f));
                }
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    // 자식은 이름순으로 고정 (UI 트리 순서는 UI에서 크기순으로 다시 정렬)
    std::sort(node->children.begin(), node->children.end(), [](const auto &a, const auto &b) {
        return lower_w(a->name) < lower_w(b->name);
    });
    return node;
}

void persist_subtree_node(Sqlite &db, SubtreeDir &node, long long inherit_pid, int inherit_conf,
                          const std::wstring &root_name, const std::string &ts, long long run_id,
                          bool track_files, std::set<std::wstring> &seen_paths,
                          std::set<std::wstring> &scanned_dirs,
                          long long &folders_written, long long &files_written) {
    std::string kind = classify_kind(node.name, "appdata_local", true);
    std::string action = classify_action(kind, "subtree", false, node.stats.newest, node.stats.size);
    long long fid = upsert_folder(db, node.path, node.name, "subtree", node.stats, kind, action, ts, run_id, false);
    if (fid <= 0) return;
    {
        Stmt up(db, "UPDATE folders SET parent_path=?, folder_kind=?, cleanup_action=?, in_use_now=0, in_use_by=NULL WHERE id=?");
        std::wstring parent = node.parent_path;
        up.text(1, utf8_from_w(parent)).text(2, kind).text(3, action).i64(4, fid);
        if (!up.done())
            logf("[db] subtree folder update failed id=%lld: %s", fid, db.error().c_str());
    }
    {
        Stmt del(db, "DELETE FROM folder_programs WHERE folder_id=?");
        del.i64(1, fid);
        if (!del.done())
            logf("[db] subtree link delete failed id=%lld: %s", fid, db.error().c_str());
    }
    if (inherit_pid > 0)
        link(db, fid, inherit_pid, inherit_conf, "parent_inherit",
             "subtree " + utf8_from_w(root_name) + " parent=" + utf8_from_w(node.parent_path), ts);
    seen_paths.insert(lower_w(node.path));
    scanned_dirs.insert(lower_w(node.path)); // 이 디렉터리는 실제로 훑었다 (파일 stale 판정용)
    folders_written++;

    if (track_files) {
        Stmt ins(db,
                 "INSERT INTO files(folder_id,path,name,size_bytes,mtime,is_present,first_seen_at,last_seen_at,scan_run_id)"
                 " VALUES(?,?,?,?,?,1,?,?,?) ON CONFLICT(path) DO UPDATE SET folder_id=excluded.folder_id,"
                 " name=excluded.name,size_bytes=excluded.size_bytes,mtime=excluded.mtime,is_present=1,"
                 " last_seen_at=excluded.last_seen_at,scan_run_id=excluded.scan_run_id");
        for (auto &f : node.direct_files) {
            ins.reset();
            ins.i64(1, fid).text(2, utf8_from_w(f.path)).text(3, utf8_from_w(f.name)).i64(4, f.size)
               .text(5, f.mtime).text(6, ts).text(7, ts).i64(8, run_id);
            if (ins.done()) files_written++;
            else logf("[db] file insert failed path=%s: %s", utf8_from_w(f.path).c_str(), db.error().c_str());
        }
    }
    for (auto &ch : node.children)
        persist_subtree_node(db, *ch, inherit_pid, inherit_conf, root_name, ts, run_id, track_files,
                             seen_paths, scanned_dirs, folders_written, files_written);
}

void scan_subtrees(Sqlite &db, const ScanOptions &opt, const std::string &ts, long long run_id,
                   std::set<std::wstring> &seen_paths) {
    if (!opt.subtree_enabled) {
        logf("[subtree] disabled");
        return;
    }
    if (opt.subtrees.empty()) return;
    bool tx = db.run("BEGIN IMMEDIATE;");
    long long folders_written = 0, files_written = 0;
    std::set<std::wstring> scanned_dirs; // 이번 스캔에서 실제로 훑은 subtree 디렉터리
    for (auto &raw : opt.subtrees) {
        std::wstring root = clean_dir_path(raw);
        if (root.empty()) continue;
        std::wstring root_low = lower_w(root);
        std::wstring root_name = root.substr(root.find_last_of(L'\\') + 1);
        DWORD attr = GetFileAttributesW(root.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & REPARSE)) {
            logf("[subtree] skip (not found or reparse): %ls", root.c_str());
            continue;
        }
        long long root_fid = 0, root_pid = -1;
        int root_conf = 65;
        {
            Stmt sel(db, "SELECT id FROM folders WHERE lower(path)=lower(?) LIMIT 1");
            sel.text(1, utf8_from_w(root));
            if (sel.step()) root_fid = sel.col_i64(0);
        }
        if (root_fid <= 0) {
            // 일반 스캔 루트 밖의 임의 subtree 라면 루트 행도 만든다
            FolderInfo ri = scan_folder(root);
            if (opt.no_probe) ri.probe_files.clear();
            root_fid = upsert_folder(db, root, root_name, "subtree_root", ri, "program_data", "review", ts, run_id, false);
            if (root_fid > 0) folders_written++;
            logf("[subtree] created root row %ls id=%lld", root.c_str(), root_fid);
        }
        if (root_fid <= 0) continue;
        seen_paths.insert(root_low);
        scanned_dirs.insert(root_low);
        {
            Stmt sel(db, "SELECT program_id, confidence FROM folder_programs WHERE folder_id=?"
                         " ORDER BY confidence DESC, program_id LIMIT 1");
            sel.i64(1, root_fid);
            if (sel.step()) {
                root_pid = sel.col_i64(0);
                root_conf = (int)sel.col_i64(1);
            }
        }
        int inherit_conf = root_pid > 0 ? (std::min)(root_conf, 65) : 65;
        logf("[subtree] %ls (root_id=%lld, inherit_program=%lld)", root.c_str(), root_fid, root_pid);

        // 루트 바로 아래 개별 파일 (track_files=1 일 때만)
        if (opt.track_files) {
            std::vector<SubtreeFile> direct;
            collect_direct_files(root, direct);
            Stmt ins(db,
                     "INSERT INTO files(folder_id,path,name,size_bytes,mtime,is_present,first_seen_at,last_seen_at,scan_run_id)"
                     " VALUES(?,?,?,?,?,1,?,?,?) ON CONFLICT(path) DO UPDATE SET folder_id=excluded.folder_id,"
                     " name=excluded.name,size_bytes=excluded.size_bytes,mtime=excluded.mtime,is_present=1,"
                     " last_seen_at=excluded.last_seen_at,scan_run_id=excluded.scan_run_id");
            for (auto &f : direct) {
                ins.reset();
                ins.i64(1, root_fid).text(2, utf8_from_w(f.path)).text(3, utf8_from_w(f.name)).i64(4, f.size)
                   .text(5, f.mtime).text(6, ts).text(7, ts).i64(8, run_id);
                if (ins.done()) files_written++;
                else logf("[db] root file insert failed path=%s: %s", utf8_from_w(f.path).c_str(), db.error().c_str());
            }
        }
        // 루트의 직계 하위 디렉터리
        std::vector<std::pair<std::wstring, std::wstring>> children; // name, path
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                if (fd.dwFileAttributes & REPARSE) continue;
                std::wstring cname = fd.cFileName;
                children.push_back({cname, root + L"\\" + cname});
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::sort(children.begin(), children.end(),
                  [](const auto &a, const auto &b) { return lower_w(a.first) < lower_w(b.first); });
        for (auto &[cname, cpath] : children) {
            auto node = scan_tree_dir(cpath, cname, root, opt.track_files, 0);
            if (!node) continue;
            persist_subtree_node(db, *node, root_pid, inherit_conf, root_name, ts, run_id, opt.track_files,
                                 seen_paths, scanned_dirs, folders_written, files_written);
        }
    }
    if (opt.track_files) {
        // 이번 스캔에서 실제로 훑은 디렉터리 아래 파일만 '사라짐'으로 표시한다.
        // subtree 루트가 권한/일시 오류로 건너뛰어졌다면 그 안의 파일 기록을 지우지 않는다.
        std::vector<std::pair<long long, std::wstring>> missing;
        {
            Stmt st(db, "SELECT id, path FROM files WHERE is_present=1 AND (scan_run_id IS NULL OR scan_run_id<>?)");
            st.i64(1, run_id);
            while (st.step()) missing.push_back({st.col_i64(0), lower_w(w_from_utf8(st.col_text(1)))});
        }
        long long marked = 0;
        for (auto &[id, low] : missing) {
            size_t slash = low.find_last_of(L'\\');
            if (slash == std::wstring::npos || !scanned_dirs.count(low.substr(0, slash))) continue;
            Stmt up(db, "UPDATE files SET is_present=0 WHERE id=?");
            up.i64(1, id);
            up.done();
            ++marked;
        }
        if (!missing.empty())
            logf("[subtree] missing files marked=%lld kept=%lld (unscanned dirs)",
                 marked, (long long)missing.size() - marked);
    }
    if (tx) db.run("COMMIT;");
    logf("[subtree] folders=%lld files=%lld track_files=%s", folders_written, files_written,
         opt.track_files ? "on" : "off");
}

// 전체 파일 인벤토리(opt-in, track_all_files=1): 스캔 루트 아래 모든 파일을 files 행으로 저장한다.
// 폴더 귀속은 DB 에 있는 가장 깊은 추적 폴더를 쓴다. 민감 dot 루트(.ssh 등) 아래는 내려가지 않는다.
// 오래된 파일 목록은 이 인벤토리 위에서 쿼리 시점에 계산한다 (별도 스냅샷 불필요).
void scan_all_files(Sqlite &db, const ScanOptions &opt, const std::string &ts, long long run_id) {
    std::unordered_map<std::wstring, long long> folder_by_path;
    {
        Stmt q(db, "SELECT id, path FROM folders WHERE is_present=1");
        while (q.step()) folder_by_path[lower_w(w_from_utf8(q.col_text(1)))] = q.col_i64(0);
    }
    if (folder_by_path.empty()) return;

    // DB 파일 자체는 인벤토리에서 제외한다
    std::wstring db_dir_low, db_name_low;
    {
        wchar_t dbfull[MAX_PATH * 2];
        if (GetFullPathNameW(opt.db_path.c_str(), MAX_PATH * 2, dbfull, nullptr)) {
            std::wstring full(dbfull);
            size_t slash = full.find_last_of(L'\\');
            if (slash != std::wstring::npos) {
                db_dir_low = lower_w(full.substr(0, slash));
                db_name_low = lower_w(full.substr(slash + 1));
            }
        }
    }

    // FILETIME -> 로컬 ISO 변환을 캐시한 오프셋으로 직접 계산한다 (파일당 API 호출 제거).
    // DST 경계 날짜는 최대 1시간 오차가 생길 수 있다 (인벤토리 mtime 표기용).
    long long tz_off_min = 0;
    {
        TIME_ZONE_INFORMATION tzi{};
        DWORD r = GetTimeZoneInformation(&tzi);
        int bias = tzi.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tzi.DaylightBias : tzi.StandardBias);
        tz_off_min = -bias;
    }
    auto ft_to_iso = [&](const FILETIME &ft) -> std::string {
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        if (u.QuadPart == 0) return {};
        long long ticks = (long long)(u.QuadPart + (ULONGLONG)(tz_off_min * 60LL * 10000000LL));
        // civil-from-days (Hinnant), epoch 1601-01-01 기준 일수
        long long days = ticks / 864000000000LL;
        long long rem = ticks % 864000000000LL;
        long long z = days - 134774LL + 719468LL;
        long long era = (z >= 0 ? z : z - 146096) / 146097;
        long long doe = z - era * 146097;
        long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        long long y = yoe + era * 400;
        long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        long long mp = (5 * doy + 2) / 153;
        long long d = doy - (153 * mp + 2) / 5 + 1;
        long long m = mp < 10 ? mp + 3 : mp - 9;
        y += (m <= 2);
        long long hh = rem / 36000000000LL;
        long long mm = (rem / 600000000LL) % 60;
        long long ss = (rem / 10000000LL) % 60;
        char buf[64];
        std::snprintf(buf, sizeof buf, "%04lld-%02lld-%02lldT%02lld:%02lld:%02lld%+03lld:%02lld",
                      y, m, d, hh, mm, ss, tz_off_min / 60, tz_off_min < 0 ? -(tz_off_min % 60) : (tz_off_min % 60));
        return buf;
    };

    std::vector<std::wstring> roots;
    if (!opt.no_home) roots.push_back(home_dir());
    roots.push_back(env_w(L"LOCALAPPDATA"));
    roots.push_back(env_w(L"APPDATA"));
    roots.push_back(home_dir() + L"\\AppData\\LocalLow");
    std::wstring home_low = opt.no_home ? L"" : lower_w(home_dir());

    bool tx = db.run("BEGIN IMMEDIATE;");
    Stmt ins(db,
             "INSERT INTO files(folder_id,path,name,size_bytes,mtime,is_present,first_seen_at,last_seen_at,scan_run_id)"
             " VALUES(?,?,?,?,?,1,?,?,?) ON CONFLICT(path) DO UPDATE SET folder_id=excluded.folder_id,"
             " name=excluded.name,size_bytes=excluded.size_bytes,mtime=excluded.mtime,is_present=1,"
             " last_seen_at=excluded.last_seen_at,scan_run_id=excluded.scan_run_id");
    long long written = 0, skipped = 0;
    struct DirCtx {
        std::wstring path;
        std::wstring low;
        long long fid;
    };
    for (auto &root : roots) {
        if (root.empty()) continue;
        std::wstring root_low = lower_w(root);
        long long root_fid = 0;
        {
            auto it = folder_by_path.find(root_low);
            if (it != folder_by_path.end()) root_fid = it->second;
        }
        std::vector<DirCtx> stack{{root, root_low, root_fid}};
        while (!stack.empty()) {
            DirCtx cur = std::move(stack.back());
            stack.pop_back();
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((cur.path + L"\\*").c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (fd.dwFileAttributes & REPARSE) continue;
                    bool skip = false;
                    for (auto &s : DOT_SKIP_ROOTS)
                        if (_wcsicmp(fd.cFileName, s.c_str()) == 0) { skip = true; break; }
                    if (skip) continue;
                    // Home 루트 워크는 AppData 를 건너뛴다 (별도 루트로 이미 걷는다 - 이중 워크 방지)
                    if (!home_low.empty() && cur.low == home_low) {
                        for (auto &s : HOME_SKIP)
                            if (_wcsicmp(fd.cFileName, s.c_str()) == 0) { skip = true; break; }
                        if (skip) continue;
                    }
                    std::wstring child_path = cur.path + L"\\" + fd.cFileName;
                    std::wstring child_low = lower_w(child_path);
                    long long child_fid = cur.fid;
                    auto it = folder_by_path.find(child_low);
                    if (it != folder_by_path.end()) child_fid = it->second;
                    stack.push_back({child_path, child_low, child_fid});
                    continue;
                }
                if (fd.dwFileAttributes & REPARSE) continue;
                if (cur.fid <= 0) { skipped++; continue; }
                if (cur.low == db_dir_low && lower_w(fd.cFileName) == db_name_low) { skipped++; continue; }
                std::wstring full = cur.path + L"\\" + fd.cFileName;
                std::string path_u8 = utf8_from_w(full);
                size_t slash = path_u8.find_last_of('\\');
                std::string name_u8 = slash == std::string::npos ? path_u8 : path_u8.substr(slash + 1);
                long long sz = ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                ins.reset();
                ins.i64(1, cur.fid).text(2, path_u8).text(3, name_u8).i64(4, sz)
                   .text(5, ft_to_iso(fd.ftLastWriteTime)).text(6, ts).text(7, ts).i64(8, run_id);
                if (ins.done()) written++;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    // 이번 인벤토리에서 보지 못한 파일은 사라진 것으로 표시한다 (전체 스캔이므로 전역 판정)
    {
        Stmt up(db, "UPDATE files SET is_present=0 WHERE is_present=1 AND (scan_run_id IS NULL OR scan_run_id<>?)");
        up.i64(1, run_id);
        up.done();
    }
    if (tx) db.run("COMMIT;");
    logf("[all-files] files=%lld skipped=%lld", written, skipped);
}

} // namespace

// 사용 기록에서 제외할 잡음 프로세스: 자기 도구, 보안/인덱서, 시스템 작업, 이름 미확인 pid.
// 이런 프로세스가 파일을 읽었다고 해서 "사용자가 그 폴더를 썼다"는 뜻은 아니다.
// (native/core/src/main.cpp 의 is_noise_exe 목록과 같게 유지)
static const wchar_t *kNoisePrograms[] = {
    L"home-db.exe", L"home-usage.exe", L"home-cleanup-ui.exe",
    L"msmpeng.exe", L"searchindexer.exe", L"searchprotocolhost.exe", L"searchfilterhost.exe",
    L"svchost.exe", L"taskhostw.exe", L"ctfmon.exe", L"dllhost.exe", L"tiworker.exe",
    L"srtasks.exe", L"wmiprvse.exe", L"lsass.exe", L"csrss.exe", L"wininit.exe",
    L"services.exe", L"winlogon.exe", L"smss.exe", L"fontdrvhost.exe", L"dwm.exe",
    L"conhost.exe", L"backgroundtaskhost.exe", L"runtimebroker.exe",
    L"system", L"registry", L"system idle process",
};

static bool is_noise_program(const std::wstring &name) {
    std::wstring n = lower_w(name);
    for (auto *p : kNoisePrograms)
        if (n == p) return true;
    return n.rfind(L"pid-", 0) == 0;
}

// SQL IN (...) 용 작은따옴표 목록
static std::string noise_program_sql_list() {
    std::string s;
    for (auto *p : kNoisePrograms) {
        if (!s.empty()) s += ",";
        s += "'" + utf8_from_w(p) + "'";
    }
    return s;
}

// 폴더의 최근 파일들을 Restart Manager 로 조회해 '지금 사용 중' 여부를 기록한다.
void hdb::mark_in_use(Sqlite &db, long long fid, const std::wstring &path,
                      const std::vector<std::wstring> &probe_files, const std::string &ts, bool usage_detail) {
    (void)path;
    // 비용 가드: 최근 15분 안에 수정된 파일이 없으면 Restart Manager 조회를 생략한다.
    // (오래된 파일을 오래 열어둔 앱은 놓칠 수 있으므로 기존 in_use 값은 지우지 않는다)
    ULARGE_INTEGER now_u{};
    {
        FILETIME now_ft;
        GetSystemTimeAsFileTime(&now_ft);
        now_u.LowPart = now_ft.dwLowDateTime;
        now_u.HighPart = now_ft.dwHighDateTime;
    }
    const ULONGLONG recent_ticks = 15ULL * 60 * 10000000ULL;
    bool recent = false;
    for (auto &f : probe_files) {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &a)) continue;
        ULARGE_INTEGER t{};
        t.LowPart = a.ftLastWriteTime.dwLowDateTime;
        t.HighPart = a.ftLastWriteTime.dwHighDateTime;
        if (now_u.QuadPart - t.QuadPart < recent_ticks) { recent = true; break; }
    }
    if (!recent) return;

    std::set<std::wstring> users;
    for (size_t i = 0; i < probe_files.size() && i < 3 && users.empty(); ++i)
        for (auto &u : processes_using(probe_files[i])) users.insert(u);
    for (auto it = users.begin(); it != users.end();)
    {
        if (is_noise_program(*it)) it = users.erase(it);
        else ++it;
    }
    std::string joined;
    for (auto &u : users) {
        if (!joined.empty()) joined += ",";
        joined += utf8_from_w(u);
    }
    if (joined.size() > 400) joined = joined.substr(0, 400);
    if (joined.empty()) {
        Stmt up(db, "UPDATE folders SET in_use_now=0, in_use_by=NULL WHERE id=?");
        up.i64(1, fid);
        up.done();
    } else {
        Stmt up(db, "UPDATE folders SET in_use_now=1, in_use_by=? WHERE id=?");
        up.text(1, joined).i64(2, fid);
        up.done();
    }
    for (auto &u : users) {
        long long pid = ensure_program(db, u, L"", L"", L"", "process_path", ts);
        if (pid > 0) record_usage(db, pid, fid, ts, usage_detail);
    }
}

// ------------------------------------------------------------------ main
int cmd_scan(int argc, wchar_t **argv) {
    ScanOptions opt;
    std::wstring config = env_w(L"LOCALAPPDATA") + L"\\home-folders-db\\home-usage.ini";
    for (int i = 2; i < argc; ++i)
        if (std::wstring(argv[i]) == L"--config" && i + 1 < argc) config = argv[i + 1];
    read_ini(config, opt);

    for (int i = 2; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--db") opt.db_path = next();
        else if (a == L"--no-home") opt.no_home = true;
        else if (a == L"--quick") opt.quick = true;
        else if (a == L"--known-only") opt.known_only = true;
        else if (a == L"--usage-detail") opt.usage_detail = true;
        else if (a == L"--no-probe") opt.no_probe = true;
        else if (a == L"--no-subtree") opt.subtree_enabled = false;
        else if (a == L"--track-files") opt.track_files = true;
        else if (a == L"--no-track-files") opt.track_files = false;
        else if (a == L"--track-all-files") opt.track_all_files = true;
        else if (a == L"--no-track-all-files") opt.track_all_files = false;
        else if (a == L"--subtree") opt.subtrees.push_back(next());
        else if (a == L"--subdir-min-mb") opt.subdir_min_mb = (std::max)(0LL, std::wcstoll(next().c_str(), nullptr, 10));
        else if (a == L"--dot-subdir-min-mb") opt.dot_subdir_min_mb = (std::max)(0LL, std::wcstoll(next().c_str(), nullptr, 10));
        else if (a == L"--mappings") opt.mappings = next();
        else if (a == L"--local-mappings") opt.local_mappings = next();
        else if (a == L"--config") ++i;
        else if (a == L"--help" || a == L"-h") {
            std::wprintf(L"home-db scan [--db db] [--no-home] [--quick] [--known-only] [--usage-detail] "
                         L"[--no-probe] [--no-subtree] [--subtree dir] [--track-files] [--no-track-files] [--track-all-files] "
                         L"[--mappings json] [--local-mappings json] [--config ini]\n");
            return 0;
        }
    }
    // 기본 추적 subtree: %LOCALAPPDATA%\copilot (ini 에 subtree= 가 있으면 그 목록 사용)
    // exe 옆에 함께 배포된 데이터 파일(MSIX 등)을 현재 디렉터리 대신 찾는다
    auto resolve_near_exe = [](std::wstring &p) {
        if (p.find(L'\\') != std::wstring::npos) return;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return;
        std::wstring alt = exe_dir() + L"\\" + p;
        if (GetFileAttributesW(alt.c_str()) != INVALID_FILE_ATTRIBUTES) p = alt;
    };
    resolve_near_exe(opt.mappings);
    resolve_near_exe(opt.local_mappings);
    if (opt.subtree_enabled && opt.subtrees.empty()) {
        std::wstring local = env_w(L"LOCALAPPDATA");
        if (!local.empty()) opt.subtrees.push_back(local + L"\\copilot");
    }

    std::string schema;
    bool have_schema = load_schema(schema);
    if (have_schema && schema.rfind("\xEF\xBB\xBF", 0) == 0) schema = schema.substr(3);

    Sqlite db;
    if (!db.open(opt.db_path)) {
        logf("cannot open database");
        return 2;
    }
    bool has_folders = scalar_i64(db, "SELECT count(*) FROM sqlite_master WHERE name='folders'") > 0;
    if (!schema.empty()) db.run(schema); // IF NOT EXISTS 라 매번 안전
    else if (!has_folders) {
        logf("schema.sql 을 찾을 수 없습니다 (exe 폴더 또는 상위 폴더에 두세요)");
        return 2;
    }
    migrate_folders_path_nocase(db);

    std::vector<KMap> mappings = load_mappings(opt.mappings);
    auto local = load_mappings(opt.local_mappings);
    mappings.insert(mappings.end(), local.begin(), local.end());
    logf("[mappings] loaded=%zu", mappings.size());

    std::string ts = now_iso();

    // known_mappings 적재 + 적용
    for (auto &m : mappings) {
        Stmt st(db, "INSERT INTO known_mappings(pattern,program_name,publisher,folder_kind,cleanup_action,note_kr,created_at,updated_at)"
                    " VALUES(?,?,?,?,?,?,?,?) ON CONFLICT(pattern) DO UPDATE SET program_name=excluded.program_name,"
                    " publisher=excluded.publisher, folder_kind=excluded.folder_kind, cleanup_action=excluded.cleanup_action,"
                    " note_kr=excluded.note_kr, updated_at=excluded.updated_at");
        st.text(1, m.pattern).text(2, m.program);
        if (m.publisher.empty()) st.text(3, ""); else st.text(3, m.publisher);
        st.text(4, m.kind).text(5, m.action).text(6, m.note).text(7, ts).text(8, ts);
        st.done();
    }

    auto known_rows = [&]() {
        std::vector<KMap> rows;
        Stmt st(db, "SELECT pattern,program_name,publisher,folder_kind,cleanup_action,note_kr FROM known_mappings");
        while (st.step())
            rows.push_back({st.col_text(0), st.col_text(1), st.col_text(2), st.col_text(3), st.col_text(4), st.col_text(5)});
        return rows;
    }();
    auto known_match = [&](const std::string &root_type_utf8, const std::wstring &folder_name,
                           const std::wstring &path) -> const KMap * {
        std::wstring path_low = lower_w(path);
        std::wstring name_low = lower_w(folder_name);
        std::wstring rt_low = lower_w(w_from_utf8(root_type_utf8));
        for (auto &r : known_rows) {
            std::wstring pat = lower_w(w_from_utf8(r.pattern));
            size_t colon = pat.find(L':');
            if (colon != std::wstring::npos) {
                std::wstring rt = pat.substr(0, colon);
                if (rt == L"home" || rt == L"appdata_local" || rt == L"appdata_roaming" || rt == L"appdata_locallow") {
                    if (rt == rt_low && pat.substr(colon + 1) == name_low) return &r;
                    continue;
                }
            }
            if (!pat.empty() && path_low.find(pat) != std::wstring::npos) return &r;
        }
        return nullptr;
    };

    if (opt.known_only) {
        int applied = 0;
        Stmt folders(db, "SELECT id,path,name,root_type FROM folders WHERE is_present=1");
        struct F { long long id; std::wstring path, name, rt; };
        std::vector<F> list;
        while (folders.step()) list.push_back({folders.col_i64(0), w_from_utf8(folders.col_text(1)),
                                              w_from_utf8(folders.col_text(2)), w_from_utf8(folders.col_text(3))});
        for (auto &f : list) {
            const KMap *km = known_match(utf8_from_w(f.rt), f.name, f.path);
            if (!km || km->program.empty()) continue;
            long long pid = -1;
            {
                Stmt sel(db, "SELECT id FROM programs WHERE name=? ORDER BY id LIMIT 1");
                sel.text(1, km->program);
                if (sel.step()) pid = sel.col_i64(0);
            }
            if (pid < 0) {
                Stmt ins(db, "INSERT INTO programs(name,publisher,source,first_seen_at,last_seen_at) VALUES(?,?,'curated',?,?)");
                ins.text(1, km->program).text(2, km->publisher).text(3, ts).text(4, ts);
                if (!ins.done()) continue;
                pid = ins.last_id();
            }
            Stmt ln(db, "INSERT INTO folder_programs(folder_id,program_id,confidence,match_type,evidence,created_at)"
                        " VALUES(?,?,75,'curated',?,?) ON CONFLICT(folder_id,program_id,match_type) DO UPDATE SET"
                        " confidence=excluded.confidence, evidence=excluded.evidence");
            ln.i64(1, f.id).i64(2, pid).text(3, "known_mapping pattern=" + km->pattern).text(4, ts);
            ln.done();
            // 빈 문자열이면 기존 값을 유지 (COALESCE 는 '' 를 NULL 로 보지 않으므로 CASE 사용)
            Stmt up(db, "UPDATE folders SET folder_kind=CASE WHEN ?1='' THEN folder_kind ELSE ?1 END, cleanup_action=?2 WHERE id=?3");
            up.text(1, km->kind).text(2, km->action.empty() ? "review" : km->action).i64(3, f.id);
            up.done();
            applied++;
        }
        rebuild_fts(db);
        logf("[known-only] applied=%d mappings=%zu", applied, mappings.size());
        return 0;
    }

    // 이전 실행이 중간에 죽어 'running' 으로 남은 기록을 마감한다 (프로세스가 강제 종료된 경우)
    {
        Stmt stale(db, "UPDATE scan_runs SET status='failed', finished_at=? WHERE status='running'");
        stale.text(1, ts);
        stale.done();
    }

    // 스캔 실행 기록
    long long run_id;
    {
        Stmt st(db, "INSERT INTO scan_runs(started_at,host,user_profile,roots_json,status) VALUES(?,?,?,?, 'running')");
        st.text(1, ts).text(2, utf8_from_w(env_w(L"COMPUTERNAME"))).text(3, utf8_from_w(home_dir()))
          .text(4, opt.no_home ? "[\"appdata\"]" : "[\"home\",\"appdata\"]");
        st.done();
        run_id = st.last_id();
    }
    // 예외로 중단되면 실행 기록을 'failed' 로 마감한다 (정상 종료 시 finished=true)
    struct RunGuard {
        Sqlite *db;
        long long id;
        bool finished = false;
        ~RunGuard() {
            if (finished || id <= 0) return;
            try {
                Stmt up(*db, "UPDATE scan_runs SET status='failed', finished_at=? WHERE id=? AND status='running'");
                up.text(1, now_iso()).i64(2, id);
                up.done();
            } catch (...) {
            }
        }
    } run_guard{&db, run_id};

    // 프로그램/확장/프로세스/핸들
    auto progs = registry_programs();
    logf("[registry] programs=%zu", progs.size());
    std::unordered_map<long long, RegProg> prog_by_id;
    std::unordered_map<std::wstring, std::vector<long long>> by_norm_name;
    for (auto &p : progs) {
        long long pid = ensure_registry_program(db, p, ts);
        prog_by_id[pid] = p;
        by_norm_name[norm_w(p.name)].push_back(pid);
    }
    auto exts = editor_extensions();
    for (auto &p : exts) {
        long long pid = ensure_program(db, p.name, p.publisher, p.version, p.install_location, "vscode_extension", ts);
        if (pid > 0) {
            prog_by_id[pid] = p;
            by_norm_name[norm_w(p.name)].push_back(pid);
        }
    }
    logf("[extensions] editor extensions=%zu", exts.size());
    auto processes = running_processes();
    logf("[process] running=%zu", processes.size());

    std::set<std::wstring> seen_paths;

    struct RootDef { std::string root_type; std::wstring path; bool use_skip; };
    std::vector<RootDef> roots;
    if (!opt.no_home) roots.push_back({"home", home_dir(), true});
    roots.push_back({"appdata_local", env_w(L"LOCALAPPDATA"), false});
    roots.push_back({"appdata_roaming", env_w(L"APPDATA"), false});
    roots.push_back({"appdata_locallow", home_dir() + L"\\AppData\\LocalLow", false});

    for (auto &root : roots) {
        std::vector<std::wstring> tops;
        list_dirs(root.path, tops);
        std::sort(tops.begin(), tops.end());
        logf("[%s] %zu folders ...", root.root_type.c_str(), tops.size());
        for (auto &top : tops) {
            std::wstring tname = top.substr(top.find_last_of(L'\\') + 1);
            if (root.use_skip && HOME_SKIP.count(lower_w(tname))) continue;
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            bool exists = GetFileAttributesExW(top.c_str(), GetFileExInfoStandard, &fad) != 0;
            bool is_rep = exists && (fad.dwFileAttributes & REPARSE);
            std::wstring path_str = top;
            seen_paths.insert(lower_w(path_str));

            FolderInfo info;
            std::vector<StoppedDir> regen_rows, dot_rows;
            bool track_regen = root.root_type == "home" && tname.rfind(L".", 0) != 0 &&
                               !STANDARD_HOME.count(lower_w(tname)) && !is_rep;
            bool track_dot = root.root_type == "home" && tname.rfind(L".", 0) == 0 &&
                             !DOT_SKIP_ROOTS.count(lower_w(tname)) && !is_rep;
            if (!is_rep) {
                auto t0 = std::chrono::steady_clock::now();
                if (track_regen) {
                    info = scan_folder_ex(top, [](const std::wstring &, const wchar_t *name) {
                        return REGENERABLE.count(lower_w(name)) > 0;
                    }, &regen_rows, 0);
                } else if (track_dot) {
                    std::vector<std::wstring> dot_dirs;
                    collect_dot_subdirs(top, dot_dirs);
                    std::set<std::wstring> dot_low;
                    for (auto &d : dot_dirs) dot_low.insert(lower_w(d));
                    info = scan_folder_ex(top, [&](const std::wstring &low, const wchar_t *) {
                        return dot_low.count(low) > 0;
                    }, &dot_rows, 0);
                } else {
                    info = scan_folder(top);
                }
                if (opt.no_probe) info.probe_files.clear();
                double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                logf("  %ls: %lld files, %.1f MB (%.1fs)", tname.c_str(), info.files, info.size / 1e6, sec);
            }

            const KMap *km = known_match(root.root_type, tname, path_str);
            long long fid = upsert_folder(db, path_str, top, root.root_type, info, km ? km->kind : "",
                                          km && !km->action.empty() ? km->action : "review", ts, run_id, is_rep);
            Stmt del(db, "DELETE FROM folder_programs WHERE folder_id=?");
            del.i64(1, fid);
            del.done();
            mark_in_use(db, fid, path_str, info.probe_files, ts, opt.usage_detail);

            std::vector<std::wstring> linked_names;
            std::wstring folder_low = lower_w(path_str);
            std::wstring folder_norm = norm_w(tname);
            bool auto_link_ok = root.root_type.rfind("appdata", 0) == 0 || tname.rfind(L".", 0) == 0;

            // A) InstallLocation 포함 관계
            for (auto &[pid, p] : prog_by_id) {
                if (p.install_location.empty()) continue;
                std::wstring il = lower_w(p.install_location);
                while (!il.empty() && il.back() == L'\\') il.pop_back();
                if (il.empty()) continue;
                int depth = -1;
                if (folder_low == il) depth = 0;
                else if (folder_low.rfind(il + L"\\", 0) == 0) depth = 0;
                else if (il.rfind(folder_low + L"\\", 0) == 0) {
                    std::wstring rest = il.substr(folder_low.size() + 1);
                    depth = (int)std::count(rest.begin(), rest.end(), L'\\') + 1;
                }
                if (depth < 0) continue;
                int conf = depth <= 1 ? 95 : 70;
                link(db, fid, pid, conf, "install_path",
                     "InstallLocation=" + utf8_from_w(p.install_location) + " (depth=" + std::to_string(depth) + ")", ts);
                linked_names.push_back(p.name);
            }

            // B) 실행 중 프로세스 exe
            if (auto_link_ok) {
                const std::set<std::wstring> generic = {L"python", L"pythonw", L"node", L"bun", L"deno"};
                for (auto &pr : processes) {
                    if (pr.exe.empty()) continue;
                    std::wstring low_exe = lower_w(pr.exe);
                    if (low_exe.rfind(folder_low + L"\\", 0) != 0) continue;
                    std::wstring pname = pr.name;
                    if (ends_with_w(lower_w(pname), L".exe")) pname = pname.substr(0, pname.size() - 4);
                    long long pid = ensure_program(db, pname, L"", L"", L"", "process_path", ts);
                    if (pid > 0) {
                        prog_by_id[pid] = RegProg{pname, L"", L"", L"", L"", L""};
                        int conf = (generic.count(lower_w(pname)) || low_exe.find(L"\\cache\\") != std::wstring::npos) ? 50 : 90;
                        link(db, fid, pid, conf, "process_path", "running exe=" + utf8_from_w(pr.exe), ts);
                        linked_names.push_back(pname);
                    }
                }
            }

            // C) 폴더 안 exe 버전정보
            if (!opt.quick) {
                for (size_t ei = 0; ei < info.exes.size(); ++ei) {
                    auto &exe = info.exes[ei];
                    VersionInfo vi = pe_version_info(exe);
                    {
                        Stmt ins(db, "INSERT INTO executables(folder_id,path,name,product_name,company_name,file_description,file_version)"
                                     " VALUES(?,?,?,?,?,?,?) ON CONFLICT(path) DO UPDATE SET folder_id=excluded.folder_id,"
                                     " product_name=excluded.product_name, company_name=excluded.company_name,"
                                     " file_description=excluded.file_description, file_version=excluded.file_version");
                        ins.i64(1, fid).text(2, utf8_from_w(exe)).text(3, utf8_from_w(exe.substr(exe.find_last_of(L'\\') + 1)))
                           .text(4, vi.product_name).text(5, vi.company_name).text(6, vi.file_description).text(7, vi.file_version);
                        ins.done();
                    }
                    if (vi.product_name.empty() || !auto_link_ok) continue;
                    std::wstring pname = w_from_utf8(vi.product_name);
                    long long pid = ensure_program(db, pname, w_from_utf8(vi.company_name), w_from_utf8(vi.file_version), L"", "exe_version", ts);
                    if (pid > 0) {
                        int conf = (norm_w(pname) == folder_norm || by_norm_name.count(norm_w(pname))) ? 85 : 70;
                        link(db, fid, pid, conf, "exe_version",
                             "exe=" + utf8_from_w(exe) + " ProductName=" + vi.product_name, ts);
                        linked_names.push_back(pname);
                    }
                }
            }

            // D) 이름 정규화 일치
            if (auto_link_ok) {
                auto it = by_norm_name.find(folder_norm);
                if (it != by_norm_name.end())
                    for (long long pid : it->second) {
                        link(db, fid, pid, 80, "name_match", "folder='" + utf8_from_w(tname) + "'", ts);
                        linked_names.push_back(prog_by_id[pid].name);
                    }
            }

            // E) 큐레이션
            if (km && !km->program.empty()) {
                long long pid = ensure_program(db, w_from_utf8(km->program), w_from_utf8(km->publisher), L"", L"", "curated", ts);
                if (pid > 0) {
                    link(db, fid, pid, 75, "curated", "known_mapping pattern=" + km->pattern, ts);
                    linked_names.push_back(w_from_utf8(km->program));
                }
            }

            std::string kind = classify_kind(tname, root.root_type, !linked_names.empty());
            std::string action = classify_action(kind, root.root_type, !linked_names.empty(), info.newest, info.size);
            if (km) {
                if (!km->kind.empty()) kind = km->kind;
                if (!km->action.empty()) action = km->action;
            }
            {
                Stmt up(db, "UPDATE folders SET folder_kind=?, cleanup_action=? WHERE id=?");
                up.text(1, kind).text(2, action).i64(3, fid);
                up.done();
            }

            // Home 프로젝트 하위 재생성 디렉터리
            if (root.root_type == "home" && tname.rfind(L".", 0) != 0 &&
                !STANDARD_HOME.count(lower_w(tname)) && !is_rep) {
                for (auto &[sub, si] : regen_rows) {
                    auto rit = REGENERABLE.find(lower_w(sub.substr(sub.find_last_of(L'\\') + 1)));
                    if (rit == REGENERABLE.end()) continue;
                    auto &rule = rit->second;
                    if (opt.no_probe) si.probe_files.clear();
                    if (opt.subdir_min_mb > 0 && si.size < opt.subdir_min_mb * 1024 * 1024) continue;
                    std::wstring spath = sub;
                    seen_paths.insert(lower_w(spath));
                    logf("  [subdir] %ls: %.1f MB", spath.substr(spath.find_last_of(L'\\') + 1).c_str(), si.size / 1e6);
                    long long sfid = upsert_folder(db, spath, sub.substr(sub.find_last_of(L'\\') + 1), "home_subdir", si,
                                                   "cache", "cache_candidate", ts, run_id, false);
                    Stmt d2(db, "DELETE FROM folder_programs WHERE folder_id=?");
                    d2.i64(1, sfid);
                    d2.done();
                    mark_in_use(db, sfid, spath, si.probe_files, ts, opt.usage_detail);
                    if (!rule.first.empty()) {
                        long long pid = ensure_program(db, rule.first, L"", L"", L"", "curated", ts);
                        if (pid > 0) link(db, sfid, pid, 70, "curated",
                                          "regenerable_subdir rule: " + utf8_from_w(sub.substr(sub.find_last_of(L'\\') + 1)) +
                                              " (" + rule.second + ")", ts);
                    }
                    std::string note = "재생성 가능 디렉터리: " + rule.second;
                    if (scalar_i64(db, "SELECT count(*) FROM folder_notes WHERE folder_id=? AND note=?", {"", ""}) >= 0) {
                        Stmt chk(db, "SELECT 1 FROM folder_notes WHERE folder_id=? AND note=?");
                        chk.i64(1, sfid).text(2, note);
                        if (!chk.step()) {
                            Stmt ins(db, "INSERT INTO folder_notes(folder_id,note,source,created_at) VALUES(?,?,'scan_rule',?)");
                            ins.i64(1, sfid).text(2, note).text(3, ts);
                            ins.done();
                        }
                    }
                }
            }

            // Home dot 폴더 하위 디렉터리
            if (root.root_type == "home" && tname.rfind(L".", 0) == 0 && !DOT_SKIP_ROOTS.count(lower_w(tname)) && !is_rep) {
                for (auto &[sub, si] : dot_rows) {
                    if (opt.no_probe) si.probe_files.clear();
                    if (opt.dot_subdir_min_mb > 0 && si.size < opt.dot_subdir_min_mb * 1024 * 1024) continue;
                    std::wstring spath = sub;
                    std::wstring sname = sub.substr(sub.find_last_of(L'\\') + 1);
                    seen_paths.insert(lower_w(spath));
                    logf("  [dot-sub] %ls/%ls: %.1f MB", tname.c_str(), sname.c_str(), si.size / 1e6);
                    std::wstring slow = lower_w(sname);
                    bool is_cache = slow.find(L"cache") != std::wstring::npos || slow.find(L"temp") != std::wstring::npos ||
                                    slow.find(L"tmp") != std::wstring::npos || slow.find(L"log") != std::wstring::npos ||
                                    slow.find(L"crash") != std::wstring::npos ||
                                    lower_w(spath).find(L"\\cache\\") != std::wstring::npos;
                    std::wstring parent_low = lower_w(tname);
                    std::string kind2 = is_cache ? "cache"
                                        : (parent_low == L".config" || parent_low == L".local") ? "config" : "dev_tool";
                    long long sfid = upsert_folder(db, spath, sname, "home_dot_subdir", si, kind2,
                                                   is_cache ? "cache_candidate" : "keep", ts, run_id, false);
                    Stmt d2(db, "DELETE FROM folder_programs WHERE folder_id=?");
                    d2.i64(1, sfid);
                    d2.done();
                    mark_in_use(db, sfid, spath, si.probe_files, ts, opt.usage_detail);
                    std::wstring spath_low = lower_w(spath);
                    for (auto &[pid, p] : prog_by_id) {
                        if (p.install_location.empty()) continue;
                        std::wstring il = lower_w(p.install_location);
                        while (!il.empty() && il.back() == L'\\') il.pop_back();
                        if (!il.empty() && il == spath_low)
                            link(db, sfid, pid, 95, "install_path", "InstallLocation=" + utf8_from_w(p.install_location), ts);
                    }
                    for (auto &r : known_rows) {
                        std::wstring pat = lower_w(w_from_utf8(r.pattern));
                        if (pat.find(L':') == std::wstring::npos && !pat.empty() &&
                            spath_low.find(pat) != std::wstring::npos && !r.program.empty()) {
                            long long pid = ensure_program(db, w_from_utf8(r.program), w_from_utf8(r.publisher), L"", L"", "curated", ts);
                            if (pid > 0) {
                                prog_by_id[pid] = RegProg{w_from_utf8(r.program), L"", L"", L"", L"", L""};
                                link(db, sfid, pid, 75, "curated", "known_mapping pattern=" + r.pattern, ts);
                            }
                            break;
                        }
                    }
                    std::wstring snorm = norm_w(sname);
                    auto itn = by_norm_name.find(snorm);
                    if (itn != by_norm_name.end())
                        for (long long pid : itn->second)
                            link(db, sfid, pid, 80, "name_match", "folder='" + utf8_from_w(sname) + "'", ts);
                    if (snorm.size() >= 6 && snorm != L"cache" && snorm != L"temp" && snorm != L"share" &&
                        snorm != L"state" && snorm != L"registry" && snorm != L"toolchains" && snorm != L"studio") {
                        for (auto &[pnorm, pids] : by_norm_name) {
                            if (pnorm.size() > snorm.size() && pnorm.rfind(snorm, 0) == 0) {
                                for (long long pid : pids)
                                    link(db, sfid, pid, 75, "name_match",
                                         "folder='" + utf8_from_w(sname) + "' prefix of program='" +
                                             utf8_from_w(prog_by_id[pid].name) + "'", ts);
                            }
                        }
                    }
                    bool has_link = scalar_i64(db, "SELECT count(*) FROM folder_programs WHERE folder_id=?", {std::to_string(sfid)}) > 0;
                    if (!has_link && parent_low != L".local" && parent_low != L".config" && parent_low != L".cache") {
                        Stmt pp(db, "SELECT program_id, confidence FROM folder_programs WHERE folder_id=? ORDER BY confidence DESC LIMIT 1");
                        pp.i64(1, fid);
                        if (pp.step()) {
                            long long ppid = pp.col_i64(0);
                            long long pconf = pp.col_i64(1);
                            link(db, sfid, ppid, 65, "parent_inherit",
                                 "parent folder " + utf8_from_w(tname) + " (confidence=" + std::to_string(pconf) + ")", ts);
                        }
                    }
                }
            }
        }
    }

    // 지정 subtree(기본 AppData\Local\copilot) 아래 모든 하위 폴더를 별도 행으로 추적
    scan_subtrees(db, opt, ts, run_id, seen_paths);
    if (opt.track_all_files) scan_all_files(db, opt, ts, run_id);

    // 사라진 폴더 표시
    {
        std::vector<std::pair<long long, std::wstring>> present;
        Stmt st(db, "SELECT id, path FROM folders WHERE is_present=1");
        while (st.step()) present.push_back({st.col_i64(0), lower_w(w_from_utf8(st.col_text(1)))});
        for (auto &[id, low] : present) {
            if (!seen_paths.count(low)) {
                Stmt up(db, "UPDATE folders SET is_present=0 WHERE id=?");
                up.i64(1, id);
                up.done();
            }
        }
        db.run("DELETE FROM folder_programs WHERE folder_id IN (SELECT id FROM folders WHERE is_present=0)");
    }

    // 스냅샷 이력
    {
        Stmt st(db, "INSERT OR IGNORE INTO program_seen_runs(scan_run_id,program_id)"
                    " SELECT ?, id FROM programs WHERE source IN ('registry_uninstall','vscode_extension') AND last_seen_at=?");
        st.i64(1, run_id).text(2, ts);
        st.done();
        Stmt fs(db, "INSERT OR IGNORE INTO folder_seen_runs(scan_run_id,folder_id)"
                    " SELECT ?, id FROM folders WHERE is_present=1 AND scan_run_id=?");
        fs.i64(1, run_id).i64(2, run_id);
        fs.done();
        Stmt fp(db, "INSERT OR IGNORE INTO folder_program_seen_runs(scan_run_id,folder_id,program_id,confidence,match_type)"
                    " SELECT ?, fp.folder_id, fp.program_id, fp.confidence, fp.match_type FROM folder_programs fp"
                    " JOIN folders f ON f.id=fp.folder_id WHERE f.is_present=1");
        fp.i64(1, run_id);
        fp.done();
    }

    // 삭제 후보 판정 캐시 (query.cpp 의 동일 로직)
    {
        Json orphans = compute_orphan_candidates(db);
        db.run("DELETE FROM folder_flags");
        for (auto &o : orphans.arr()) {
            Stmt ins(db, "INSERT INTO folder_flags(folder_id,orphan_tier,reasons_kr,updated_at) VALUES(?,?,?,?)");
            ins.i64(1, o.get_int("folder_id")).text(2, o.get_str("tier")).text(3, o.get_str("reasons_kr_joined")).text(4, ts);
            ins.done();
        }
    }

    rebuild_fts(db);
    long long fcount = scalar_i64(db, "SELECT count(*) FROM folders WHERE is_present=1");
    {
        Stmt up(db, "UPDATE scan_runs SET finished_at=?, folder_count=?, status='done' WHERE id=?");
        up.text(1, now_iso()).i64(2, fcount).i64(3, run_id);
        up.done();
    }
    long long linked = scalar_i64(db, "SELECT count(DISTINCT folder_id) FROM folder_programs");

    // 보존 정책: DB 무한 성장 방지 - 사라진 파일 기록은 90일, 스캔 스냅샷은 최근 30회만 유지
    {
        db.run("DELETE FROM program_file_usage WHERE file_id IN (SELECT id FROM files WHERE is_present=0"
               " AND julianday(COALESCE(last_seen_at, first_seen_at)) < julianday('now','-90 days'))");
        db.run("DELETE FROM files WHERE is_present=0"
               " AND julianday(COALESCE(last_seen_at, first_seen_at)) < julianday('now','-90 days')");
        for (const char *t : {"program_seen_runs", "folder_seen_runs", "folder_program_seen_runs"})
            db.run(std::string("DELETE FROM ") + t +
                   " WHERE scan_run_id NOT IN (SELECT id FROM scan_runs ORDER BY id DESC LIMIT 30)");
        // scan_runs 를 지우기 전에 folders/files 의 참조를 끊는다 (folders.scan_run_id FK)
        db.run("UPDATE folders SET scan_run_id=NULL WHERE scan_run_id IS NOT NULL"
               " AND scan_run_id NOT IN (SELECT id FROM scan_runs ORDER BY id DESC LIMIT 30)");
        db.run("UPDATE files SET scan_run_id=NULL WHERE scan_run_id IS NOT NULL"
               " AND scan_run_id NOT IN (SELECT id FROM scan_runs ORDER BY id DESC LIMIT 30)");
        db.run("DELETE FROM scan_runs WHERE id NOT IN (SELECT id FROM scan_runs ORDER BY id DESC LIMIT 30)");
        db.run("DELETE FROM old_file_snapshots WHERE id NOT IN (SELECT id FROM old_file_snapshots ORDER BY id DESC LIMIT 10)");
        // 잡음 프로그램(자기 도구·보안/인덱서·시스템 작업·이름 미확인 pid)의 과거 사용 기록 제거:
        // "마지막 사용"을 오염시킨다
        std::string noise = noise_program_sql_list();
        db.run("DELETE FROM program_file_usage WHERE program_id IN (SELECT id FROM programs WHERE"
               " lower(name) IN (" + noise + ") OR name LIKE 'pid-%')");
        db.run("DELETE FROM program_folder_usage WHERE program_id IN (SELECT id FROM programs WHERE"
               " lower(name) IN (" + noise + ") OR name LIKE 'pid-%')");
    }
    // 여유 페이지가 전체의 1/3을 넘으면 VACUUM (보존 정책 삭제 후 비대해진 파일 회수)
    {
        long long free_pages = 0, total_pages = 0;
        {
            Stmt st(db, "PRAGMA freelist_count");
            if (st.step()) free_pages = st.col_i64(0);
            Stmt st2(db, "PRAGMA page_count");
            if (st2.step()) total_pages = st2.col_i64(0);
        }
        if (total_pages > 0 && free_pages > total_pages / 3) {
            logf("[vacuum] freelist=%lld/%lld - VACUUM", free_pages, total_pages);
            db.run("PRAGMA wal_checkpoint(TRUNCATE);");
            if (db.run("VACUUM;")) logf("[vacuum] done");
        }
    }
    logf("[done] folders=%lld linked=%lld unknown=%lld", fcount, linked, fcount - linked);
    run_guard.finished = true;
    return 0;
}
