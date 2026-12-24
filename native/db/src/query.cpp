// home-db query: DB 조회 CLI 와 삭제 후보 판정
#include <ctime>
#include <set>

#include "common.h"
#include "json.h"
#include "query.h"

namespace {

// ------------------------------------------------------------------ 행 -> JSON
Json row_json(Sqlite &db, Stmt &st) {
    Json::Object o;
    int n = db.column_count ? db.column_count(st.raw()) : 0;
    for (int i = 0; i < n; ++i) {
        std::string name = db.column_name ? db.column_name(st.raw(), i) : ("c" + std::to_string(i));
        if (st.col_null(i)) {
            o[name] = Json();
            continue;
        }
        int t = db.column_type ? db.column_type(st.raw(), i) : 3;
        if (t == 1) o[name] = Json((long long)st.col_i64(i));
        else if (t == 2) o[name] = Json(db.column_double ? db.column_double(st.raw(), i) : 0.0);
        else o[name] = Json(st.col_text(i));
    }
    Json j(std::move(o));
    const Json &sz = j.get("size_bytes");
    if (sz.is_num()) j.set("size_human", Json(human_size((long long)sz.num())));
    return j;
}

std::vector<Json> collect_rows(Sqlite &db, const std::string &sql) {
    std::vector<Json> out;
    Stmt st(db, sql);
    while (st.step()) out.push_back(row_json(db, st));
    return out;
}

Json collect_rows(Sqlite &db, const std::string &sql, const std::vector<std::string> &params) {
    std::vector<Json> out;
    Stmt st(db, sql);
    for (size_t i = 0; i < params.size(); ++i) {
        if (params[i] == "\x01NULL") continue; // null 자리표시
        st.text((int)i + 1, params[i]);
    }
    while (st.step()) out.push_back(row_json(db, st));
    return Json(out);
}

// ------------------------------------------------------------------ 이름 정규화 (프로그램 존재 판정)
std::string alias_norm(const std::string &name) {
    std::string s;
    bool in_paren = false;
    for (char c : name) {
        if (c == '(') { in_paren = true; continue; }
        if (c == ')') { in_paren = false; continue; }
        if (in_paren) continue;
        unsigned char u = (unsigned char)c;
        if (std::isalnum(u) || u >= 0x80) s += (char)std::tolower(u);
    }
    return s;
}

int codepoints(const std::string &s) {
    int n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80) ++n;
    return n;
}

std::set<std::string> tokens(const std::vector<std::string> &texts) {
    std::set<std::string> out;
    for (auto &t : texts) {
        std::string cur;
        for (unsigned char c : t) {
            if (std::isalnum(c) || c >= 0x80) {
                cur += (char)std::tolower(c);
            } else {
                if (codepoints(cur) >= 4) out.insert(cur);
                cur.clear();
            }
        }
        if (codepoints(cur) >= 4) out.insert(cur);
    }
    out.erase("cache");
    out.erase("캐시");
    return out;
}

struct Existence {
    std::set<std::string> alive_norms;  // 레지스트리(최신 스냅샷)+설치경로존재+exe존재 정규화 이름
    std::set<std::string> alive_tokens;
};

Existence program_existence(Sqlite &db) {
    Existence ex;
    std::set<std::string> registry_norms, install_norms, exe_norms;
    std::set<long long> latest_seen;
    bool has_latest = false;
    if (scalar_i64(db, "SELECT count(*) FROM sqlite_master WHERE name='program_seen_runs'") > 0) {
        has_latest = true;
        Stmt st(db, "SELECT program_id FROM program_seen_runs WHERE scan_run_id=(SELECT max(id) FROM scan_runs WHERE status='done')");
        while (st.step()) latest_seen.insert(st.col_i64(0));
    }
    struct P { long long id; std::string name, publisher, source, install; };
    std::vector<P> programs;
    {
        Stmt st(db, "SELECT id,name,publisher,source,install_location FROM programs");
        while (st.step()) programs.push_back({st.col_i64(0), st.col_text(1), st.col_text(2), st.col_text(3), st.col_text(4)});
    }
    for (auto &p : programs) {
        std::string an = alias_norm(p.name);
        if (an.empty()) continue;
        bool is_registry = (p.source == "registry_uninstall" || p.source == "vscode_extension") &&
                           (!has_latest || latest_seen.count(p.id));
        bool install_ok = !p.install.empty() && GetFileAttributesW(w_from_utf8(p.install).c_str()) != INVALID_FILE_ATTRIBUTES;
        if (is_registry) registry_norms.insert(an);
        if (install_ok) install_norms.insert(an);
        if (is_registry || install_ok) {
            auto t = tokens({p.name, p.publisher, p.install});
            ex.alive_tokens.insert(t.begin(), t.end());
        }
    }
    {
        Stmt st(db, "SELECT DISTINCT p.name, e.path FROM executables e"
                    " JOIN folder_programs fp ON fp.folder_id=e.folder_id"
                    " JOIN programs p ON p.id=fp.program_id");
        while (st.step()) {
            std::string pname = st.col_text(0), epath = st.col_text(1);
            if (GetFileAttributesW(w_from_utf8(epath).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            std::string an = alias_norm(pname);
            if (!an.empty()) exe_norms.insert(an);
            auto t = tokens({pname});
            ex.alive_tokens.insert(t.begin(), t.end());
        }
    }
    ex.alive_norms.insert(registry_norms.begin(), registry_norms.end());
    ex.alive_norms.insert(install_norms.begin(), install_norms.end());
    ex.alive_norms.insert(exe_norms.begin(), exe_norms.end());
    return ex;
}

bool program_alive(const Existence &ex, const std::string &name) {
    if (ex.alive_norms.count(alias_norm(name))) return true;
    auto t = tokens({name});
    for (auto &x : t)
        if (ex.alive_tokens.count(x)) return true;
    return false;
}

// ------------------------------------------------------------------ 삭제 후보 판정
Json orphans_impl(Sqlite &db, double min_size_mb) {
    Existence ex = program_existence(db);

    std::map<long long, std::set<std::string>> history;
    try {
        Stmt st(db, "SELECT folder_id, removed_program FROM v_orphan_history");
        while (st.step()) history[st.col_i64(0)].insert(st.col_text(1));
    } catch (...) {
    }

    struct M { std::string pattern, note; };
    std::vector<M> mappings;
    {
        Stmt st(db, "SELECT pattern, note_kr FROM known_mappings");
        while (st.step()) mappings.push_back({st.col_text(0), st.col_text(1)});
    }
    auto mapping_note = [&](const std::string &root, const std::string &name, const std::string &path) {
        std::string path_low = path, name_low = name, rt_low = root;
        for (auto &c : path_low) c = (char)std::tolower((unsigned char)c);
        for (auto &c : name_low) c = (char)std::tolower((unsigned char)c);
        for (auto &c : rt_low) c = (char)std::tolower((unsigned char)c);
        for (auto &m : mappings) {
            std::string pat = m.pattern;
            for (auto &c : pat) c = (char)std::tolower((unsigned char)c);
            size_t colon = pat.find(':');
            if (colon != std::string::npos) {
                std::string rt = pat.substr(0, colon);
                if (rt == "home" || rt == "appdata_local" || rt == "appdata_roaming" || rt == "appdata_locallow") {
                    if (rt == rt_low && pat.substr(colon + 1) == name_low) return m.note;
                    continue;
                }
            }
            if (!pat.empty() && path_low.find(pat) != std::string::npos) return m.note;
        }
        return std::string();
    };

    static const std::set<std::string> containers = {"programs", "packages", "microsoft", "google", "common files"};
    static const std::set<std::string> platform = {"steam", "epicgameslauncher", "battlenet", "riotclientservices"};

    // 90일 컷오프
    char cutoff90[16];
    {
        time_t t = time(nullptr) - 90LL * 86400;
        std::tm tm{};
        localtime_s(&tm, &t);
        std::strftime(cutoff90, sizeof cutoff90, "%Y-%m-%d", &tm);
    }

    Json::Array out;
    long long min_bytes = (long long)(min_size_mb * 1024 * 1024);
    Stmt folders(db, "SELECT * FROM folders WHERE is_present=1 AND (root_type LIKE 'appdata%' OR name LIKE '.%')");
    while (folders.step()) {
        std::string name = folders.col_text(folders.col_index("name"));
        long long fid = folders.col_i64(folders.col_index("id"));
        long long size = folders.col_i64(folders.col_index("size_bytes"));
        std::string root = folders.col_text(folders.col_index("root_type"));
        std::string path = folders.col_text(folders.col_index("path"));
        std::string kind = folders.col_text(folders.col_index("folder_kind"));
        std::string action = folders.col_text(folders.col_index("cleanup_action"));
        std::string newest = folders.col_text(folders.col_index("newest_mtime"));
        bool in_use = folders.col_i64(folders.col_index("in_use_now")) != 0;
        if (size < min_bytes) continue;
        std::string name_low = name;
        for (auto &c : name_low) c = (char)std::tolower((unsigned char)c);
        if (containers.count(name_low)) continue;
        if (in_use) continue;

        std::vector<std::string> link_names;
        {
            Stmt ln(db, "SELECT p.name FROM folder_programs fp JOIN programs p ON p.id=fp.program_id WHERE fp.folder_id=?");
            ln.i64(1, fid);
            while (ln.step()) link_names.push_back(ln.col_text(0));
        }
        if (link_names.empty()) continue;
        bool shared = false;
        for (auto &n : link_names) {
            std::string low = n;
            for (auto &c : low) c = (char)std::tolower((unsigned char)c);
            if (n.find("공용") != std::string::npos || low.rfind("xdg", 0) == 0) shared = true;
        }
        if (shared) continue;
        std::vector<std::string> absent;
        for (auto &n : link_names)
            if (!program_alive(ex, n)) absent.push_back(n);
        if (absent.empty() || absent.size() < link_names.size()) continue;

        bool exe_present = false;
        {
            Stmt st(db, "SELECT path FROM executables WHERE folder_id=? LIMIT 10");
            st.i64(1, fid);
            while (st.step()) {
                if (GetFileAttributesW(w_from_utf8(st.col_text(0)).c_str()) != INVALID_FILE_ATTRIBUTES) {
                    exe_present = true;
                    break;
                }
            }
        }
        bool is_updater = name_low.find("updater") != std::string::npos;
        if (exe_present && !is_updater) continue;

        bool snapshot_removed = history.count(fid) > 0;
        bool stale90 = newest.empty() || newest.substr(0, 10) <= cutoff90;
        bool cache_named = true;
        for (auto &n : link_names) {
            std::string low = n;
            for (auto &c : low) c = (char)std::tolower((unsigned char)c);
            if (low.find("cache") == std::string::npos && n.find("캐시") == std::string::npos) cache_named = false;
        }
        bool eligible_current = (root == "appdata_local" || root == "appdata_roaming") &&
                                kind != "game_data" && stale90 && !cache_named && !platform.count(name_low);
        if (!snapshot_removed && !eligible_current) continue;

        Json::Array reasons;
        reasons.push_back(Json("연결 프로그램이 현재 설치돼 있지 않음: " + [&] {
            std::string s;
            for (auto &a : absent) { if (!s.empty()) s += ", "; s += a; }
            return s;
        }()));
        std::string tier = "orphan_review";
        if (snapshot_removed && root.rfind("appdata", 0) == 0 && kind != "game_data" &&
            kind != "user_data" && kind != "user_project" && !(exe_present && !is_updater)) {
            tier = "orphan_high";
            reasons.push_back(Json("스냅샷 이력으로 삭제가 확정된 프로그램의 폴더"));
        }
        if (root == "home" || kind == "game_data" || kind == "user_data" || kind == "user_project")
            reasons.push_back(Json("게임 세이브·사용자 데이터 폴더 — 삭제 시 데이터 소실 가능, 직접 확인 필요"));
        if (is_updater) reasons.push_back(Json("업데이터 캐시 폴더"));
        if (exe_present && is_updater) reasons.push_back(Json("폴더 안 설치 파일(updater)이 남아 있음"));
        if (snapshot_removed) {
            std::string joined;
            for (auto &h : history[fid]) { if (!joined.empty()) joined += ", "; joined += h; }
            reasons.push_back(Json("이전 스캔에 있던 프로그램이 사라짐: " + joined));
        }
        if (newest.empty()) reasons.push_back(Json("파일 없음(빈 폴더)"));

        Json::Array absent_arr, linked_arr;
        for (auto &a : absent) absent_arr.push_back(Json(a));
        for (auto &l : link_names) linked_arr.push_back(Json(l));
        std::string reasons_joined;
        for (auto &r : reasons) { if (!reasons_joined.empty()) reasons_joined += " | "; reasons_joined += r.str(); }

        Json::Object o;
        o["folder_id"] = Json(fid);
        o["path"] = Json(path);
        o["name"] = Json(name);
        o["root_type"] = Json(root);
        o["size_bytes"] = Json(size);
        o["size_human"] = Json(human_size(size));
        o["newest_mtime"] = newest.empty() ? Json() : Json(newest);
        o["folder_kind"] = Json(kind);
        o["cleanup_action"] = Json(action);
        o["tier"] = Json(tier);
        o["absent_programs"] = Json(absent_arr);
        o["linked_programs"] = Json(linked_arr);
        o["reasons_kr"] = Json(reasons);
        o["reasons_kr_joined"] = Json(reasons_joined);
        o["mapping_note"] = Json(mapping_note(root, name, path));
        o["suggested_action_kr"] = Json(tier == "orphan_high" ? "삭제 후보 — 프로그램 흔적만 남음"
                                                              : "확인 후 삭제 판단 (게임 세이브/업데이터 등)");
        out.push_back(Json(o));
    }
    std::sort(out.begin(), out.end(), [](const Json &a, const Json &b) {
        return a.get("size_bytes").num() > b.get("size_bytes").num();
    });
    return Json(out);
}

// ---------------------------------------------------------------------- 조회 명령들
Json q_stats(Sqlite &db) {
    Json::Object o;
    o["folders"] = Json(scalar_i64(db, "SELECT count(*) FROM folders WHERE is_present=1"));
    o["folders_missing"] = Json(scalar_i64(db, "SELECT count(*) FROM folders WHERE is_present=0"));
    o["programs"] = Json(scalar_i64(db, "SELECT count(*) FROM programs"));
    o["links"] = Json(scalar_i64(db, "SELECT count(*) FROM folder_programs"));
    o["unknown_folders"] = Json(scalar_i64(db, "SELECT count(*) FROM v_unknown_folders"));
    o["stale_candidates"] = Json(scalar_i64(db, "SELECT count(*) FROM v_stale_candidates"));
    o["total_size_human"] = Json(human_size(scalar_i64(db, "SELECT COALESCE(sum(size_bytes),0) FROM folders WHERE is_present=1")));
    Json::Array by_root;
    {
        Stmt st(db, "SELECT root_type, count(*), sum(size_bytes) FROM folders WHERE is_present=1 GROUP BY root_type");
        while (st.step()) {
            Json::Object r;
            r["root_type"] = Json(st.col_text(0));
            r["folders"] = Json((long long)st.col_i64(1));
            r["size_bytes"] = Json((long long)st.col_i64(2));
            r["size_human"] = Json(human_size(st.col_i64(2)));
            by_root.push_back(Json(r));
        }
    }
    o["by_root"] = Json(by_root);
    try {
        o["tracked_files"] = Json(scalar_i64(db, "SELECT count(*) FROM files WHERE is_present=1"));
        o["tracked_files_missing"] = Json(scalar_i64(db, "SELECT count(*) FROM files WHERE is_present=0"));
        o["tracked_file_usage"] = Json(scalar_i64(db, "SELECT count(*) FROM program_file_usage"));
    } catch (...) {
    }
    {
        Stmt st(db, "SELECT * FROM scan_runs ORDER BY id DESC LIMIT 1");
        o["last_scan"] = st.step() ? row_json(db, st) : Json();
    }
    return Json(o);
}

std::string like_param(const std::string &text) { return "%" + text + "%"; }

Json q_lookup(Sqlite &db, const std::string &text, int limit) {
    const char *sql =
        "SELECT f.id AS folder_id, f.path, f.name, f.root_type, f.size_bytes, f.file_count,"
        " f.newest_mtime, f.folder_kind, f.cleanup_action, p.name AS program_name, p.publisher,"
        " fp.confidence, fp.match_type, fp.evidence"
        " FROM folders f LEFT JOIN folder_programs fp ON fp.folder_id=f.id"
        " LEFT JOIN programs p ON p.id=fp.program_id"
        " WHERE f.is_present=1 AND (f.path LIKE ? OR f.name LIKE ? OR p.name LIKE ?)"
        " ORDER BY f.size_bytes DESC LIMIT ?";
    std::vector<Json> out;
    Stmt st(db, sql);
    std::string like = like_param(text);
    st.text(1, like).text(2, like).text(3, like).i64(4, limit);
    while (st.step()) out.push_back(row_json(db, st));
    return Json(out);
}

Json q_detail(Sqlite &db, long long folder_id, const std::string &path) {
    long long fid = folder_id;
    if (fid <= 0) {
        if (!path.empty()) {
            Stmt st(db, "SELECT id FROM folders WHERE lower(path)=lower(?)");
            st.text(1, path);
            if (st.step()) fid = st.col_i64(0);
        }
        if (fid <= 0 && !path.empty()) {
            Stmt st(db, "SELECT id FROM folders WHERE path LIKE ? ORDER BY length(path) LIMIT 1");
            st.text(1, "%" + path + "%");
            if (st.step()) fid = st.col_i64(0);
        }
    }
    if (fid <= 0) {
        Json::Object e;
        e["error"] = Json("folder not found");
        return Json(e);
    }
    Json detail;
    {
        Stmt st(db, "SELECT * FROM folders WHERE id=?");
        st.i64(1, fid);
        if (!st.step()) {
            Json::Object e;
            e["error"] = Json("folder not found");
            return Json(e);
        }
        detail = row_json(db, st);
    }
    // sample_files / top_extensions 는 저장된 JSON을 다시 객체로
    for (const char *key : {"sample_files", "top_extensions"}) {
        const Json &raw = detail.get(key);
        if (raw.is_str() && !raw.str().empty()) {
            try { detail.set(key, JsonParser(raw.str()).parse()); } catch (...) {}
        }
    }
    auto add_list = [&](const char *key, const std::string &sql) {
        std::vector<Json> list;
        Stmt st(db, sql);
        st.i64(1, fid);
        while (st.step()) list.push_back(row_json(db, st));
        detail.set(key, Json(list));
    };
    add_list("programs",
             "SELECT p.id AS program_id, p.name, p.publisher, p.version, p.install_location, p.source,"
             " fp.confidence, fp.match_type, fp.evidence FROM folder_programs fp JOIN programs p ON p.id=fp.program_id"
             " WHERE fp.folder_id=? ORDER BY fp.confidence DESC");
    add_list("executables",
             "SELECT path,name,product_name,company_name,file_description,file_version FROM executables"
             " WHERE folder_id=? LIMIT 30");
    add_list("notes", "SELECT note,source,created_at FROM folder_notes WHERE folder_id=? ORDER BY id");
    add_list("usage",
             "SELECT p.name AS program_name, u.first_seen_at, u.last_seen_at, u.hits FROM program_folder_usage u"
             " JOIN programs p ON p.id=u.program_id WHERE u.folder_id=? ORDER BY u.last_seen_at DESC, u.first_seen_at DESC");
    add_list("tistory_posts",
             "SELECT post_id,blog_url,title,visibility,url,published_at FROM tistory_posts WHERE folder_id=?");
    return detail;
}

Json q_largest(Sqlite &db, int limit, const std::string &root_type) {
    std::string sql = "SELECT * FROM v_largest_folders";
    if (!root_type.empty()) sql += " WHERE root_type='" + root_type + "'";
    sql += " LIMIT " + std::to_string(limit);
    return collect_rows(db, sql);
}

Json q_unknown(Sqlite &db, int limit, double min_mb) {
    return collect_rows(db, "SELECT * FROM v_unknown_folders WHERE size_bytes >= " +
                                std::to_string((long long)(min_mb * 1024 * 1024)) +
                                " ORDER BY size_bytes DESC LIMIT " + std::to_string(limit));
}

Json q_stale(Sqlite &db, int limit) {
    return collect_rows(db, "SELECT * FROM v_stale_candidates ORDER BY size_bytes DESC LIMIT " + std::to_string(limit));
}

Json q_program(Sqlite &db, const std::string &name) {
    std::vector<Json> out;
    Stmt st(db,
            "SELECT p.name AS program_name, p.publisher, p.version, p.install_location, f.path,"
            " f.name AS folder_name, f.size_bytes, f.newest_mtime, fp.confidence, fp.match_type"
            " FROM folder_programs fp JOIN programs p ON p.id=fp.program_id JOIN folders f ON f.id=fp.folder_id"
            " WHERE p.name LIKE ? AND f.is_present=1"
            " ORDER BY fp.confidence DESC, f.size_bytes DESC LIMIT 50");
    st.text(1, like_param(name));
    while (st.step()) out.push_back(row_json(db, st));
    return Json(out);
}

Json q_search(Sqlite &db, const std::string &query, int limit) {
    try {
        std::vector<Json> out;
        Stmt st(db,
                "SELECT f.id AS folder_id, f.path, f.name, f.root_type, f.size_bytes, v.best_program,"
                " v.best_confidence, f.newest_mtime, f.cleanup_action"
                " FROM folder_search fs JOIN folders f ON f.id=fs.rowid"
                " LEFT JOIN v_folder_detail v ON v.folder_id=f.id"
                " WHERE folder_search MATCH ? AND f.is_present=1 ORDER BY f.size_bytes DESC LIMIT ?");
        st.text(1, query).i64(2, limit);
        while (st.step()) out.push_back(row_json(db, st));
        if (!out.empty()) return Json(out);
    } catch (...) {
    }
    return q_lookup(db, query, limit);
}

Json q_removed(Sqlite &db) {
    // 최신 스냅샷에 살아있는 확장의 설치경로 접두(버전 제외) — "업데이트로 교체된 구버전"과 구분하기 위함
    std::set<std::string> live_ext_prefixes;
    {
        Stmt lv(db,
                "SELECT install_location FROM programs WHERE source='vscode_extension' AND install_location<>''"
                " AND id IN (SELECT program_id FROM program_seen_runs WHERE scan_run_id=(SELECT max(id) FROM scan_runs WHERE status='done'))");
        while (lv.step()) {
            std::string path = lv.col_text(0);
            for (auto &ch : path) ch = (char)std::tolower((unsigned char)ch);
            size_t dash = path.find_last_of('-');
            if (dash != std::string::npos) live_ext_prefixes.insert(path.substr(0, dash));
        }
    }
    std::vector<Json> out;
    Stmt st(db,
            "SELECT p.id AS program_id, p.name, p.publisher, p.version, p.install_location, p.last_seen_run_at"
            " FROM v_removed_programs p ORDER BY p.name");
    while (st.step()) {
        std::string install = st.col_text(4);
        Json row = row_json(db, st);
        std::string change = "removed";
        std::string low = install;
        for (auto &ch : low) ch = (char)std::tolower((unsigned char)ch);
        size_t dash = low.find_last_of('-');
        if (dash != std::string::npos && live_ext_prefixes.count(low.substr(0, dash))) change = "updated";
        row.set("change_kind", Json(change));
        out.push_back(row);
    }
    return Json(out);
}

Json q_history(Sqlite &db, long long folder_id, const std::string &text) {
    long long fid = folder_id;
    if (fid <= 0) {
        for (const char *sql : {"SELECT id FROM folders WHERE lower(path)=lower(?)",
                                "SELECT id FROM folders WHERE name=? ORDER BY size_bytes DESC LIMIT 1",
                                "SELECT id FROM folders WHERE path LIKE ? ORDER BY length(path) LIMIT 1"}) {
            Stmt st(db, sql);
            st.text(1, sql == std::string("SELECT id FROM folders WHERE path LIKE ? ORDER BY length(path) LIMIT 1")
                           ? like_param(text) : text);
            if (st.step()) { fid = st.col_i64(0); break; }
        }
        if (fid <= 0) {
            Json::Object e;
            e["error"] = Json("folder not found");
            return Json(e);
        }
    }
    Json info;
    std::string path, name, last_seen_at;
    long long is_present = 0;
    {
        Stmt st(db, "SELECT * FROM folders WHERE id=?");
        st.i64(1, fid);
        if (!st.step()) {
            Json::Object e;
            e["error"] = Json("folder not found");
            return Json(e);
        }
        info = row_json(db, st);
        path = st.col_text(st.col_index("path"));
        name = st.col_text(st.col_index("name"));
        last_seen_at = st.col_text(st.col_index("last_seen_at"));
        is_present = st.col_i64(st.col_index("is_present"));
    }
    std::map<long long, std::string> done_runs;
    {
        Stmt st(db, "SELECT id, started_at FROM scan_runs WHERE status='done' ORDER BY id");
        while (st.step()) done_runs[st.col_i64(0)] = st.col_text(1);
    }
    std::set<long long> seen_runs, link_runs;
    try {
        Stmt st(db, "SELECT scan_run_id FROM folder_seen_runs WHERE folder_id=? ORDER BY scan_run_id");
        st.i64(1, fid);
        while (st.step()) seen_runs.insert(st.col_i64(0));
    } catch (...) {
    }
    try {
        Stmt st(db, "SELECT DISTINCT scan_run_id FROM folder_program_seen_runs WHERE folder_id=? ORDER BY scan_run_id");
        st.i64(1, fid);
        while (st.step()) link_runs.insert(st.col_i64(0));
    } catch (...) {
    }
    long long era_start = -1;
    try {
        era_start = scalar_i64(db, "SELECT min(scan_run_id) FROM folder_seen_runs");
    } catch (...) {
    }
    std::set<long long> present(seen_runs);
    for (long long rid : link_runs) {
        if (era_start > 0 && rid >= era_start) continue;
        auto it = done_runs.find(rid);
        if (it != done_runs.end() && !last_seen_at.empty() && it->second <= last_seen_at) present.insert(rid);
        else if (era_start <= 0) present.insert(rid);
    }
    long long last_present = present.empty() ? -1 : *present.rbegin();
    long long first_missing = -1;
    if (last_present > 0)
        for (auto &[rid, _] : done_runs)
            if (rid > last_present && !present.count(rid)) { first_missing = rid; break; }

    Json::Array runs;
    for (long long rid : present) {
        Json::Object r;
        r["scan_run_id"] = Json(rid);
        auto it = done_runs.find(rid);
        r["started_at"] = it == done_runs.end() ? Json() : Json(it->second);
        runs.push_back(Json(r));
    }
    Json::Array deleted_between;
    if (!is_present) {
        deleted_between.push_back(Json(last_present > 0 ? done_runs[last_present] : last_seen_at));
        deleted_between.push_back(first_missing > 0 ? Json(done_runs[first_missing]) : Json());
    }
    info.set("present_in_runs", Json(runs));
    info.set("last_present_run", Json(last_present));
    info.set("first_missing_run", Json(first_missing));
    info.set("deleted_between", is_present ? Json() : Json(deleted_between));
    info.set("status_kr", Json(is_present ? "존재 중" : "삭제됨 (스캔에서 없음)"));
    {
        std::vector<Json> notes;
        Stmt st(db, "SELECT note, source, created_at FROM folder_notes WHERE folder_id=? ORDER BY id");
        st.i64(1, fid);
        while (st.step()) notes.push_back(row_json(db, st));
        info.set("notes", Json(notes));
    }
    return info;
}

// 개별 파일 추적(opt-in, track_files=1) 결과: 폴더 아래 파일과 프로그램별 사용 기록
Json q_files(Sqlite &db, long long folder_id, const std::string &path, int limit, bool recursive) {
    try {
        long long fid = folder_id;
        std::string folder_path;
        if (fid > 0) {
            Stmt st(db, "SELECT path FROM folders WHERE id=?");
            st.i64(1, fid);
            if (st.step()) folder_path = st.col_text(0);
        }
        if (fid <= 0 && !path.empty()) {
            Stmt st(db, "SELECT id, path FROM folders WHERE lower(path)=lower(?)");
            st.text(1, path);
            if (st.step()) { fid = st.col_i64(0); folder_path = st.col_text(1); }
            if (fid <= 0) {
                Stmt st2(db, "SELECT id, path FROM folders WHERE path LIKE ? ORDER BY length(path) LIMIT 1");
                st2.text(1, "%" + path + "%");
                if (st2.step()) { fid = st2.col_i64(0); folder_path = st2.col_text(1); }
            }
        }
        if (fid <= 0) {
            Json::Object e;
            e["error"] = Json("folder not found");
            return Json(e);
        }
        std::string sql =
            "SELECT fi.id AS file_id, fi.path, fi.name, fi.size_bytes, fi.mtime, fi.is_present,"
            " fi.first_seen_at, fi.last_seen_at,"
            " (SELECT group_concat(p.name || ' (x' || u.hits || ', ' || COALESCE(u.last_seen_at, u.first_seen_at) || ')', ', ')"
            "    FROM program_file_usage u JOIN programs p ON p.id=u.program_id WHERE u.file_id=fi.id) AS used_by"
            " FROM files fi WHERE ";
        if (recursive && !folder_path.empty())
            // 폴더 트리에서 하위 폴더 id 를 구해 folder_id 로 조회한다 (path LIKE 는 NOCASE 인덱스를 못 탄다)
            sql += "fi.folder_id IN (SELECT fo.id FROM folders fo WHERE lower(fo.path)=lower(?)"
                   " OR (length(fo.path) > length(?) AND lower(substr(fo.path,1,length(?)+1)) = lower(?) || '\\'))";
        else sql += "fi.folder_id=?";
        sql += " ORDER BY fi.size_bytes DESC, fi.path LIMIT " + std::to_string(limit > 0 ? limit : 100);
        std::vector<Json> out;
        Stmt st(db, sql);
        if (recursive && !folder_path.empty())
            st.text(1, folder_path).text(2, folder_path).text(3, folder_path).text(4, folder_path);
        else st.i64(1, fid);
        while (st.step()) out.push_back(row_json(db, st));
        return Json(out);
    } catch (const std::exception &e) {
        Json::Object o;
        o["error"] = Json(std::string("files table not available (run scan with track_files=1): ") + e.what());
        return Json(o);
    }
}

// 일정 기간 이상 접근 흔적이 없는 파일 (파일 인벤토리 위에서 쿼리 시점에 계산)
// 마지막 활동 = 프로그램 사용 기록 중 가장 최근 시각, 기록이 없으면 파일 수정 시각.
// save_snapshot=true 면 계산 결과를 old_file_snapshots 로 저장해 둔다.
Json q_stale_files(Sqlite &db, int days, double min_mb, int limit, bool save_snapshot = false) {
    if (days <= 0) days = 90;
    try {
        // 1단계: 사용 집계를 한 번에 조인해 후보를 고른다 (행별 상관 서브쿼리 제거)
        std::string sql =
            "SELECT * FROM ("
            " SELECT fi.id AS file_id, fi.path, fi.name, fi.size_bytes, fi.mtime, fi.is_present,"
            " fi.first_seen_at, fi.last_seen_at AS scan_last_seen,"
            " u.last_used_at AS last_used_at, u.hits AS hits,"
            " COALESCE(u.last_used_at, fi.mtime) AS last_activity_at,"
            " CASE WHEN u.last_used_at IS NOT NULL THEN 1 ELSE 0 END AS has_observation"
            " FROM files fi"
            " LEFT JOIN (SELECT file_id, max(COALESCE(last_seen_at, first_seen_at)) AS last_used_at, sum(hits) AS hits"
            "            FROM program_file_usage GROUP BY file_id) u ON u.file_id = fi.id"
            " WHERE fi.is_present=1"
            ") WHERE julianday(last_activity_at) < julianday('now', ?)";
        if (min_mb > 0) sql += " AND size_bytes >= ?";
        sql += " ORDER BY julianday(last_activity_at) ASC, size_bytes DESC LIMIT " +
               std::to_string(limit > 0 ? limit : 100);
        Stmt st(db, sql);
        st.text(1, "-" + std::to_string(days) + " days");
        if (min_mb > 0) st.i64(2, (long long)(min_mb * 1024 * 1024));
        std::vector<Json> out;
        while (st.step()) out.push_back(row_json(db, st));
        // 2단계: 표시 대상 행에 대해서만 사용 프로그램 목록을 붙인다
        if (!out.empty()) {
            std::map<long long, std::string> used_by;
            for (size_t base = 0; base < out.size(); base += 400) {
                size_t chunk = (std::min)(out.size(), base + 400);
                std::string in_sql = "SELECT u.file_id, group_concat(p.name, ', ')"
                                     " FROM program_file_usage u JOIN programs p ON p.id=u.program_id"
                                     " WHERE u.file_id IN (";
                for (size_t i = base; i < chunk; ++i) { if (i > base) in_sql += ","; in_sql += "?"; }
                in_sql += ") GROUP BY u.file_id";
                Stmt q2(db, in_sql);
                for (size_t i = base; i < chunk; ++i) q2.i64((int)(i - base + 1), out[i].get_int("file_id"));
                while (q2.step()) used_by[q2.col_i64(0)] = q2.col_text(1);
            }
            for (auto &r : out) {
                auto it = used_by.find(r.get_int("file_id"));
                r.set("used_by", it == used_by.end() ? Json() : Json(it->second));
            }
        }
        if (!save_snapshot) return Json(out);
        long long total_bytes = 0;
        for (auto &r : out) total_bytes += r.get_int("size_bytes");
        long long snap_id = 0;
        {
            Stmt ins(db, "INSERT INTO old_file_snapshots(created_at,criteria_days,criteria_min_mb,total_count,total_bytes)"
                         " VALUES(?,?,?,?,?)");
            ins.text(1, now_iso()).i64(2, days).i64(3, (long long)min_mb).i64(4, (long long)out.size()).i64(5, total_bytes);
            if (!ins.done())
                logf("[stale-files] snapshot insert failed: %s", db.error().c_str());
            snap_id = ins.last_id();
        }
        if (snap_id > 0) {
            Stmt item(db, "INSERT INTO old_file_snapshot_items(snapshot_id,file_id,path,size_bytes,mtime,last_activity_at,has_observation)"
                          " VALUES(?,?,?,?,?,?,?)");
            for (auto &r : out) {
                item.reset();
                item.i64(1, snap_id).i64(2, r.get_int("file_id")).text(3, r.get_str("path"))
                    .i64(4, r.get_int("size_bytes")).text(5, r.get_str("mtime"))
                    .text(6, r.get_str("last_activity_at")).i64(7, r.get_int("has_observation"));
                item.done();
            }
        }
        Json::Object wrap;
        wrap["snapshot_id"] = Json(snap_id);
        wrap["count"] = Json((long long)out.size());
        wrap["total_bytes"] = Json(total_bytes);
        wrap["items"] = Json(out);
        return Json(wrap);
    } catch (const std::exception &e) {
        Json::Object o;
        o["error"] = Json(std::string("files table not available (run scan with track_files=1): ") + e.what());
        return Json(o);
    }
}

Json q_usage(Sqlite &db, const std::string &sort, int limit, const std::string &program) {
    std::string order;
    if (sort == "last") order = "u.last_seen_at IS NULL, u.last_seen_at DESC, u.first_seen_at DESC";
    else if (sort == "hits") order = "u.hits DESC, u.last_seen_at DESC";
    else if (sort == "first") order = "u.first_seen_at DESC";
    else {
        Json::Object e;
        e["error"] = Json("sort must be one of: last, hits, first");
        return Json(e);
    }
    std::string sql =
        "SELECT p.name AS program_name, f.path AS folder_path, f.name AS folder_name, f.root_type, f.size_bytes,"
        " f.in_use_now, f.in_use_by, u.first_seen_at, u.last_seen_at, u.hits,"
        " CASE WHEN u.last_seen_at IS NULL THEN '(최초 관찰만 기록)' ELSE u.last_seen_at END AS last_used_display"
        " FROM program_folder_usage u JOIN programs p ON p.id=u.program_id JOIN folders f ON f.id=u.folder_id";
    if (!program.empty()) sql += " WHERE p.name LIKE ?";
    sql += " ORDER BY " + order + " LIMIT " + std::to_string(limit);
    std::vector<Json> out;
    Stmt st(db, sql);
    if (!program.empty()) st.text(1, like_param(program));
    while (st.step()) out.push_back(row_json(db, st));
    return Json(out);
}

} // namespace

// query.h 로 노출되는 공개 함수 (내부 구현은 익명 네임스페이스)
Json compute_orphan_candidates(Sqlite &db, double min_size_mb) { return orphans_impl(db, min_size_mb); }

// ---------------------------------------------------------------------- MCP 공용 도구
Json query_tool(Sqlite &db, const std::string &name, const Json &args) {
    if (name == "db_stats") return q_stats(db);
    if (name == "lookup_folder") return q_lookup(db, args.get_str("text"), (int)args.get_int("limit", 20));
    if (name == "folder_detail") return q_detail(db, args.get_int("folder_id", 0), args.get_str("path"));
    if (name == "largest_folders")
        return q_largest(db, (int)args.get_int("limit", 30), args.get_str("root_type"));
    if (name == "unknown_folders")
        return q_unknown(db, (int)args.get_int("limit", 50), (double)args.get_int("min_size_mb", 0));
    if (name == "stale_candidates") return q_stale(db, (int)args.get_int("limit", 30));
    if (name == "orphan_candidates") return compute_orphan_candidates(db, (double)args.get_int("min_size_mb", 0));
    if (name == "removed_programs") return q_removed(db);
    if (name == "program_folders") return q_program(db, args.get_str("program_name"));
    if (name == "search_folders") return q_search(db, args.get_str("query"), (int)args.get_int("limit", 30));
    if (name == "folder_history") return q_history(db, args.get_int("folder_id", 0), args.get_str("text"));
    if (name == "usage_report")
        return q_usage(db, args.get_str("sort", "last"), (int)args.get_int("limit", 50), args.get_str("program_name"));
    if (name == "folder_files")
        return q_files(db, args.get_int("folder_id", 0), args.get_str("path"), (int)args.get_int("limit", 100),
                       args.get_int("recursive", 0) != 0);
    if (name == "stale_files")
        return q_stale_files(db, (int)args.get_int("days", 90), (double)args.get_int("min_mb", 0),
                             (int)args.get_int("limit", 100));
    if (name == "add_folder_note") {
        long long fid = args.get_int("folder_id", 0);
        std::string note = args.get_str("note");
        if (fid <= 0 || note.empty()) {
            Json::Object e;
            e["error"] = Json("folder_id and note are required");
            return Json(e);
        }
        Stmt st(db, "INSERT INTO folder_notes(folder_id,note,source,created_at) VALUES(?,?,?,?)");
        st.i64(1, fid).text(2, note).text(3, args.get_str("source", "ai")).text(4, now_iso());
        st.done();
        Json::Object o;
        o["ok"] = Json(true);
        o["folder_id"] = Json(fid);
        return Json(o);
    }
    if (name == "set_cleanup_action") {
        long long fid = args.get_int("folder_id", 0);
        std::string action = args.get_str("action");
        static const std::set<std::string> allowed = {"keep", "review", "cache_candidate", "stale_candidate", "do_not_delete"};
        if (fid <= 0 || !allowed.count(action)) {
            Json::Object e;
            e["error"] = Json("folder_id and action(keep|review|cache_candidate|stale_candidate|do_not_delete) are required");
            return Json(e);
        }
        Stmt st(db, "UPDATE folders SET cleanup_action=? WHERE id=?");
        st.text(1, action).i64(2, fid);
        st.done();
        Json::Object o;
        o["ok"] = Json(true);
        o["folder_id"] = Json(fid);
        o["cleanup_action"] = Json(action);
        return Json(o);
    }
    Json::Object e;
    e["error"] = Json("unknown tool: " + name);
    return Json(e);
}

// ---------------------------------------------------------------------- CLI
int cmd_query(int argc, wchar_t **argv) {
    if (argc < 3) {
        std::fwprintf(stderr,
                      L"home-db query <cmd> ...\n"
                      L"  stats | lookup <text> | detail [--id N] [path] | largest [--limit N] [--root R]\n"
                      L"  unknown [--limit N] [--min-mb N] | stale [--limit N] | program <name>\n"
                      L"  search <query> | orphans [--min-mb N] | removed | history <text> | usage [--sort last|hits|first]\n"
                      L"  files [--id N | path] [--limit N] [--recursive]   (track_files=1 스캔 결과)\n"
                      L"  stale-files [--days N] [--min-mb N] [--limit N] [--save]  (N일 이상 접근 없는 파일, --save 시 스냅샷 저장)\n");
        return 2;
    }
    std::wstring db_path = env_w(L"LOCALAPPDATA") + L"\\home-folders-db\\home_folders.db";
    std::wstring sub = argv[2];
    std::vector<std::wstring> rest;
    for (int i = 3; i < argc; ++i) rest.push_back(argv[i]);
    // 전역 옵션 --db 는 어디에나 올 수 있다 (값은 1개)
    for (size_t i = 0; i < rest.size();) {
        if (rest[i] == L"--db" && i + 1 < rest.size()) {
            db_path = rest[i + 1];
            rest.erase(rest.begin() + i, rest.begin() + i + 2);
        } else {
            ++i;
        }
    }
    auto find_opt = [&](const wchar_t *name, std::wstring def) {
        for (size_t i = 0; i + 1 < rest.size(); ++i)
            if (rest[i] == name) return rest[i + 1];
        return def;
    };
    auto has_opt = [&](const wchar_t *name) {
        for (auto &r : rest)
            if (r == name) return true;
        return false;
    };
    auto positional = [&](size_t idx, std::wstring def) {
        size_t seen = 0;
        for (auto &r : rest) {
            if (r.rfind(L"--", 0) == 0) continue;
            if (seen++ == idx) return r;
        }
        return def;
    };
    // -- 옵션 값은 positional 에서 제외
    std::vector<std::wstring> cleaned;
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i].rfind(L"--", 0) == 0) { i++; continue; }
        cleaned.push_back(rest[i]);
    }

    Sqlite db;
    bool read_only = !(sub == L"stale-files" && has_opt(L"--save"));
    if (!db.open(db_path, read_only)) {
        logf("cannot open database: %s", utf8_from_w(db_path).c_str());
        return 2;
    }

    Json result;
    try {
        if (sub == L"stats") result = q_stats(db);
        else if (sub == L"lookup") {
            std::wstring text = cleaned.empty() ? L"" : cleaned[0];
            result = q_lookup(db, utf8_from_w(text), (int)_wtoi(find_opt(L"--limit", L"20").c_str()));
        } else if (sub == L"detail") {
            long long id = _wtoi(find_opt(L"--id", L"0").c_str());
            std::wstring path = cleaned.empty() ? L"" : cleaned[0];
            result = q_detail(db, id, utf8_from_w(path));
        } else if (sub == L"largest") {
            result = q_largest(db, (int)_wtoi(find_opt(L"--limit", L"30").c_str()), utf8_from_w(find_opt(L"--root", L"")));
        } else if (sub == L"unknown") {
            result = q_unknown(db, (int)_wtoi(find_opt(L"--limit", L"50").c_str()),
                               _wtof(find_opt(L"--min-mb", L"0").c_str()));
        } else if (sub == L"stale") {
            result = q_stale(db, (int)_wtoi(find_opt(L"--limit", L"30").c_str()));
        } else if (sub == L"program") {
            result = q_program(db, utf8_from_w(cleaned.empty() ? L"" : cleaned[0]));
        } else if (sub == L"search") {
            result = q_search(db, utf8_from_w(cleaned.empty() ? L"" : cleaned[0]),
                              (int)_wtoi(find_opt(L"--limit", L"30").c_str()));
        } else if (sub == L"orphans") {
            result = compute_orphan_candidates(db, _wtof(find_opt(L"--min-mb", L"0").c_str()));
        } else if (sub == L"removed") {
            result = q_removed(db);
        } else if (sub == L"history") {
            result = q_history(db, 0, utf8_from_w(cleaned.empty() ? L"" : cleaned[0]));
        } else if (sub == L"usage") {
            result = q_usage(db, utf8_from_w(find_opt(L"--sort", L"last")),
                             (int)_wtoi(find_opt(L"--limit", L"50").c_str()),
                             utf8_from_w(find_opt(L"--program", L"")));
        } else if (sub == L"files") {
            result = q_files(db, _wtoi(find_opt(L"--id", L"0").c_str()),
                             utf8_from_w(cleaned.empty() ? L"" : cleaned[0]),
                             (int)_wtoi(find_opt(L"--limit", L"100").c_str()), has_opt(L"--recursive"));
        } else if (sub == L"stale-files") {
            result = q_stale_files(db, (int)_wtoi(find_opt(L"--days", L"90").c_str()),
                                   _wtof(find_opt(L"--min-mb", L"0").c_str()),
                                   (int)_wtoi(find_opt(L"--limit", L"100").c_str()), has_opt(L"--save"));
        } else {
            logf("unknown query command");
            return 2;
        }
    } catch (const std::exception &e) {
        logf("query error: %s", e.what());
        return 1;
    }
    std::string out = json_dump(result, 2);
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fputc('\n', stdout);
    (void)has_opt;
    (void)positional;
    return 0;
}
