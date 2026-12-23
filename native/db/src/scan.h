// scan 서브커맨드와 그 공용 헬퍼.
#pragma once
#include <set>
#include <string>
#include <vector>

#include "common.h"
#include "json.h"

int cmd_scan(int argc, wchar_t **argv);

namespace hdb {

// known_mappings.json 의 한 행
struct KMap {
    std::string pattern, program, publisher, kind, action, note;
};

// ------------------------------------------------------------------ 프로그램/연결
inline long long ensure_program(Sqlite &db, const std::wstring &name, const std::wstring &publisher = L"",
                                const std::wstring &version = L"", const std::wstring &install = L"",
                                const std::string &source = "exe_version", const std::string &ts = "") {
    if (name.empty()) return -1;
    Stmt ins(db,
             "INSERT INTO programs(name,publisher,version,install_location,source,first_seen_at,last_seen_at)"
             " VALUES(?,?,?,?,?,?,?) ON CONFLICT(name,version,install_location)"
             " DO UPDATE SET last_seen_at=excluded.last_seen_at RETURNING id");
    ins.text(1, utf8_from_w(name)).text(2, utf8_from_w(publisher)).text(3, utf8_from_w(version))
       .text(4, utf8_from_w(install)).text(5, source).text(6, ts).text(7, ts);
    if (ins.step()) return ins.col_i64(0);
    return -1;
}

struct RegProgram {
    std::wstring name, publisher, version, install_location, uninstall, icon;
};

inline long long ensure_registry_program(Sqlite &db, const RegProgram &p, const std::string &ts) {
    Stmt ins(db,
             "INSERT INTO programs(name,publisher,version,install_location,uninstall_string,display_icon,source,"
             "first_seen_at,last_seen_at) VALUES(?,?,?,?,?,?,'registry_uninstall',?,?)"
             " ON CONFLICT(name,version,install_location) DO UPDATE SET publisher=excluded.publisher,"
             " uninstall_string=excluded.uninstall_string, display_icon=excluded.display_icon,"
             " last_seen_at=excluded.last_seen_at RETURNING id");
    ins.text(1, utf8_from_w(p.name)).text(2, utf8_from_w(p.publisher)).text(3, utf8_from_w(p.version))
       .text(4, utf8_from_w(p.install_location)).text(5, utf8_from_w(p.uninstall)).text(6, utf8_from_w(p.icon))
       .text(7, ts).text(8, ts);
    return ins.step() ? ins.col_i64(0) : -1;
}

inline void link(Sqlite &db, long long folder_id, long long program_id, int confidence,
                 const std::string &match_type, const std::string &evidence, const std::string &ts) {
    if (program_id <= 0) return;
    Stmt st(db,
            "INSERT INTO folder_programs(folder_id,program_id,confidence,match_type,evidence,created_at)"
            " VALUES(?,?,?,?,?,?) ON CONFLICT(folder_id,program_id,match_type) DO UPDATE SET"
            " confidence=excluded.confidence, evidence=excluded.evidence");
    st.i64(1, folder_id).i64(2, program_id).i64(3, confidence).text(4, match_type).text(5, evidence).text(6, ts);
    if (!st.done())
        logf("[db] link failed folder=%lld program=%lld type=%s: %s",
             folder_id, program_id, match_type.c_str(), db.error().c_str());
}

inline void record_usage(Sqlite &db, long long program_id, long long folder_id, const std::string &ts, bool detail) {
    if (detail) {
        Stmt st(db,
                "INSERT INTO program_folder_usage(program_id,folder_id,first_seen_at,last_seen_at,hits)"
                " VALUES(?,?,?,?,1) ON CONFLICT(program_id,folder_id)"
                " DO UPDATE SET last_seen_at=excluded.last_seen_at, hits=hits+1");
        st.i64(1, program_id).i64(2, folder_id).text(3, ts).text(4, ts);
        if (!st.done())
            logf("[db] record_usage(detail) failed program=%lld folder=%lld: %s",
                 program_id, folder_id, db.error().c_str());
    } else {
        Stmt st(db,
                "INSERT INTO program_folder_usage(program_id,folder_id,first_seen_at) VALUES(?,?,?)"
                " ON CONFLICT(program_id,folder_id) DO NOTHING");
        st.i64(1, program_id).i64(2, folder_id).text(3, ts);
        if (!st.done())
            logf("[db] record_usage failed program=%lld folder=%lld: %s",
                 program_id, folder_id, db.error().c_str());
    }
}

// 사용중 판정: 폴더의 최근 수정 파일(최대 3개)을 Restart Manager 로 조회해
// 그 파일을 열고 있는 프로세스를 기록한다 (scan.cpp 구현).
void mark_in_use(Sqlite &db, long long fid, const std::wstring &path,
                 const std::vector<std::wstring> &probe_files, const std::string &ts, bool usage_detail);

// ------------------------------------------------------------------ 폴더 upsert
struct FolderStats {
    long long size = 0, files = 0, dirs = 0;
    std::string newest, oldest;
    std::vector<std::string> samples;
    std::map<std::string, int> exts;
    std::vector<std::wstring> exes;        // 폴더 안 실행파일 (정체 판별용)
    std::vector<std::wstring> probe_files; // 최근 수정 파일 최대 3개 (사용중 판정용)
};

inline long long upsert_folder(Sqlite &db, const std::wstring &path, const std::wstring &name,
                               const std::string &root_type, const FolderStats &info,
                               const std::string &kind, const std::string &action,
                               const std::string &ts, long long run_id, bool is_reparse) {
    Json::Object ext_obj;
    for (auto &[k, v] : info.exts) ext_obj[k] = Json((long long)v);
    Json::Array samples;
    for (auto &s : info.samples) samples.push_back(Json(s));
    std::string samples_json = json_dump(Json(samples));
    std::string ext_json = json_dump(Json(ext_obj));
    std::wstring parent = path;
    size_t pos = parent.find_last_of(L'\\');
    if (pos != std::wstring::npos) parent = parent.substr(0, pos);

    Stmt st(db,
            "INSERT INTO folders(path,name,parent_path,root_type,size_bytes,file_count,dir_count,newest_mtime,"
            "oldest_mtime,sample_files,top_extensions,is_present,is_reparse,folder_kind,cleanup_action,"
            "first_seen_at,last_seen_at,scan_run_id) VALUES(?,?,?,?,?,?,?,?,?,?,?,1,?,?,?,?,?,?)"
            " ON CONFLICT(path) DO UPDATE SET size_bytes=excluded.size_bytes,file_count=excluded.file_count,"
            " dir_count=excluded.dir_count,newest_mtime=excluded.newest_mtime,oldest_mtime=excluded.oldest_mtime,"
            " sample_files=excluded.sample_files,top_extensions=excluded.top_extensions,is_present=1,"
            " is_reparse=excluded.is_reparse,last_seen_at=excluded.last_seen_at,scan_run_id=excluded.scan_run_id"
            " RETURNING id");
    st.text(1, utf8_from_w(path)).text(2, utf8_from_w(name)).text(3, utf8_from_w(parent)).text(4, root_type)
      .i64(5, info.size).i64(6, info.files).i64(7, info.dirs);
    if (info.newest.empty()) st.text(8, ""); else st.text(8, info.newest);
    if (info.oldest.empty()) st.text(9, ""); else st.text(9, info.oldest);
    st.text(10, samples_json).text(11, ext_json).i64(12, is_reparse ? 1 : 0);
    if (kind.empty()) st.text(13, ""); else st.text(13, kind);
    st.text(14, action).text(15, ts).text(16, ts).i64(17, run_id);
    long long id = st.step() ? st.col_i64(0) : -1;
    if (id < 0)
        logf("[db] folder upsert failed path=%s: %s", utf8_from_w(path).c_str(), db.error().c_str());
    return id;
}

// ------------------------------------------------------------------ 분류
inline std::string classify_kind(const std::wstring &name, const std::string &root_type, bool linked) {
    (void)linked;
    std::wstring low = lower_w(name);
    static const std::set<std::wstring> standard = {
        L"desktop", L"documents", L"downloads", L"pictures", L"music", L"videos", L"onedrive",
        L"saved games", L"contacts", L"favorites", L"links", L"searches", L"3d objects"};
    std::string kind = root_type.rfind("appdata", 0) == 0 ? "program_data" : "user_data";
    if (root_type == "home" && low.rfind(L".", 0) != 0 && !standard.count(low)) kind = "user_project";
    if (low.rfind(L".", 0) == 0) kind = "dev_tool";
    if (low.find(L"cache") != std::wstring::npos || low.find(L"tmp") != std::wstring::npos) kind = "cache";
    if (low.find(L"temp") != std::wstring::npos) kind = "temp";
    return kind;
}

inline std::string classify_action(const std::string &kind, const std::string &root_type, bool linked,
                                   const std::string &newest, long long size) {
    std::string action = "review";
    if (kind == "cache" || kind == "temp") action = "cache_candidate";
    if (root_type.rfind("appdata", 0) == 0 && linked) action = "do_not_delete";
    if (root_type.rfind("appdata", 0) == 0 && !linked && !newest.empty() && size >= 50LL * 1024 * 1024) {
        char cutoff[16];
        time_t t = time(nullptr) - 180LL * 86400;
        std::tm tm{};
        localtime_s(&tm, &t);
        std::strftime(cutoff, sizeof cutoff, "%Y-%m-%d", &tm);
        if (newest.substr(0, 10) <= cutoff) action = "stale_candidate";
    }
    return action;
}

// ------------------------------------------------------------------ 재생성 디렉터리 탐색
inline bool ends_with_w(const std::wstring &s, const std::wstring &suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline void find_regenerable(const std::wstring &top,
                             std::vector<std::pair<std::wstring, std::pair<std::wstring, std::string>>> &out) {
    static const std::map<std::wstring, std::pair<std::wstring, std::string>> rules = {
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
    std::vector<std::pair<std::wstring, int>> stack{{top, 0}};
    while (!stack.empty()) {
        auto [dir, depth] = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            std::wstring name = lower_w(fd.cFileName);
            if (name == L".git") continue;
            std::wstring full = dir + L"\\" + fd.cFileName;
            auto it = rules.find(name);
            if (it != rules.end() && depth + 1 <= 4) {
                out.push_back({full, it->second});
                continue;
            }
            if (name.rfind(L".venv", 0) == 0 && depth + 1 <= 4) {
                out.push_back({full, {L"Python", "가상환경 (.venv*) — 재생성 시 패키지 재설치 필요"}});
                continue;
            }
            if (depth + 1 <= 4) stack.push_back({full, depth + 1});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

// ------------------------------------------------------------------ dot 폴더 하위
inline void collect_dot_subdirs(const std::wstring &top, std::vector<std::wstring> &out) {
    static const std::set<std::wstring> container = {L"share", L"state", L"lib", L"registry",
                                                     L"extensions", L"install", L"bin"};
    std::wstring tname = lower_w(top.substr(top.find_last_of(L'\\') + 1));
    auto dirs_of = [](const std::wstring &p) {
        std::vector<std::wstring> dirs;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((p + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return dirs;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            dirs.push_back(p + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        std::sort(dirs.begin(), dirs.end());
        return dirs;
    };
    for (auto &child : dirs_of(top)) {
        std::wstring cname = lower_w(child.substr(child.find_last_of(L'\\') + 1));
        if (container.count(cname) || tname == L".local" || tname == L".cargo") {
            for (auto &g : dirs_of(child)) out.push_back(g);
        } else {
            out.push_back(child);
        }
    }
}

// ------------------------------------------------------------------ FTS 재구축
inline void rebuild_fts(Sqlite &db) {
    db.run("DROP TABLE IF EXISTS folder_search");
    db.run("CREATE VIRTUAL TABLE folder_search USING fts5(folder_name, path, program_name, publisher, note_kr, content = '')");
    std::vector<KMap> mappings;
    {
        Stmt st(db, "SELECT pattern, program_name, publisher, folder_kind, cleanup_action, note_kr FROM known_mappings");
        while (st.step()) mappings.push_back({st.col_text(0), st.col_text(1), st.col_text(2), st.col_text(3), st.col_text(4), st.col_text(5)});
    }
    struct Row { long long id; std::string name, path, root, progs, pubs; };
    std::vector<Row> rows;
    {
        Stmt st(db, "SELECT f.id, f.name, f.path, f.root_type,"
                    " (SELECT group_concat(p.name,' ') FROM folder_programs fp JOIN programs p ON p.id=fp.program_id WHERE fp.folder_id=f.id),"
                    " (SELECT group_concat(p.publisher,' ') FROM folder_programs fp JOIN programs p ON p.id=fp.program_id WHERE fp.folder_id=f.id)"
                    // subtree 하위 폴더는 FTS 검색 노이즈가 크고 행 수가 많아 제외한다 (folders 테이블에는 그대로 있음)
                    " FROM folders f WHERE f.is_present=1 AND f.root_type NOT IN ('subtree','subtree_root')");
        while (st.step()) rows.push_back({st.col_i64(0), st.col_text(1), st.col_text(2), st.col_text(3), st.col_text(4), st.col_text(5)});
    }
    Stmt ins(db, "INSERT INTO folder_search(rowid,folder_name,path,program_name,publisher,note_kr) VALUES(?,?,?,?,?,?)");
    for (auto &r : rows) {
        std::string note;
        std::wstring path_low = lower_w(w_from_utf8(r.path));
        std::wstring name_low = lower_w(w_from_utf8(r.name));
        std::wstring rt_low = lower_w(w_from_utf8(r.root));
        for (auto &m : mappings) {
            std::wstring pat = lower_w(w_from_utf8(m.pattern));
            size_t colon = pat.find(L':');
            if (colon != std::wstring::npos) {
                std::wstring rt = pat.substr(0, colon);
                if ((rt == L"home" || rt == L"appdata_local" || rt == L"appdata_roaming" || rt == L"appdata_locallow")) {
                    if (rt == rt_low && pat.substr(colon + 1) == name_low) { note = m.note; break; }
                    continue;
                }
            }
            if (!pat.empty() && path_low.find(pat) != std::wstring::npos) { note = m.note; break; }
        }
        ins.reset();
        ins.i64(1, r.id).text(2, r.name).text(3, r.path).text(4, r.progs).text(5, r.pubs).text(6, note);
        ins.done();
    }
}

} // namespace hdb
