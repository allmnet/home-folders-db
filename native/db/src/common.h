// home-db 공용: winsqlite3 동적 로드, 문자열/경로/PE 버전 유틸.
#pragma once
#include <windows.h>
#include <winver.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <vector>

// ------------------------------------------------------------------ 로그
inline void logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

// ------------------------------------------------------------------ 문자열/경로
inline std::wstring w_from_utf8(const std::string &s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

inline std::string utf8_from_w(const std::wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::wstring lower_w(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

inline std::wstring trim_w(std::wstring s) {
    auto not_space = [](wchar_t c) { return !iswspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

inline std::wstring expand_env(const std::wstring &s) {
    wchar_t buf[32768];
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, 32768);
    return (n > 0 && n < 32768) ? std::wstring(buf, n - 1) : s;
}

inline std::wstring normalize_path_key(const std::wstring &p) {
    std::wstring s = lower_w(expand_env(trim_w(p)));
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

inline std::wstring env_w(const wchar_t *name) {
    wchar_t buf[32768];
    DWORD n = GetEnvironmentVariableW(name, buf, 32768);
    return n > 0 ? std::wstring(buf, n) : std::wstring();
}

inline std::wstring home_dir() { return env_w(L"USERPROFILE"); }

// 파이썬과 같은 로컬 ISO(콜론 오프셋) 타임스탬프
inline std::string now_iso() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    TIME_ZONE_INFORMATION tzi{};
    DWORD r = GetTimeZoneInformation(&tzi);
    int bias = tzi.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tzi.DaylightBias : tzi.StandardBias);
    int off = -bias;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d%+03d:%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, off / 60, std::abs(off % 60));
    return buf;
}

inline std::string filetime_to_local_iso(const FILETIME &ft) {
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

inline std::string today_iso() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

// ------------------------------------------------------------------ PE 버전 정보
struct VersionInfo {
    std::string product_name, company_name, file_description, file_version;
};

inline VersionInfo pe_version_info(const std::wstring &path) {
    VersionInfo out;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), nullptr);
    if (!size) return out;
    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return out;
    void *ptr = nullptr;
    UINT len = 0;
    std::vector<std::pair<WORD, WORD>> langs;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", &ptr, &len) && len >= 4) {
        auto *p = static_cast<WORD *>(ptr);
        for (UINT i = 0; i + 3 < len; i += 4) langs.push_back({p[i], p[i + 1]});
    }
    if (langs.empty()) langs.push_back({0x0409, 0x04B0});
    struct Key { const wchar_t *name; std::string *dst; } keys[] = {
        {L"ProductName", &out.product_name}, {L"CompanyName", &out.company_name},
        {L"FileDescription", &out.file_description}, {L"FileVersion", &out.file_version}};
    for (auto &lang : langs) {
        for (auto &k : keys) {
            wchar_t sub[128];
            swprintf_s(sub, L"\\StringFileInfo\\%04x%04x\\%ls", lang.first, lang.second, k.name);
            if (VerQueryValueW(buf.data(), sub, &ptr, &len) && len > 0 && k.dst->empty())
                *k.dst = utf8_from_w(trim_w(static_cast<wchar_t *>(ptr)));
        }
        if (!out.product_name.empty()) break;
    }
    return out;
}

// ------------------------------------------------------------------ SQLite (winsqlite3.dll)
struct sqlite3;
struct sqlite3_stmt;
using sqlite_destructor = void (*)(void *);

inline constexpr int SQLITE_OK_ = 0;
inline constexpr int SQLITE_ROW_ = 100;
inline constexpr int SQLITE_DONE_ = 101;
inline constexpr int SQLITE_OPEN_READWRITE_ = 0x2;
inline constexpr int SQLITE_OPEN_CREATE_ = 0x4;
inline sqlite_destructor SQLITE_TRANSIENT_ = reinterpret_cast<sqlite_destructor>(-1);

class Sqlite {
public:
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
    int (*column_type)(sqlite3_stmt *, int) = nullptr;
    double (*column_double)(sqlite3_stmt *, int) = nullptr;
    int (*column_count)(sqlite3_stmt *) = nullptr;
    const char *(*column_name)(sqlite3_stmt *, int) = nullptr;

    ~Sqlite() {
        if (db && close) close(db);
        if (lib) FreeLibrary(lib);
    }

    template <typename T>
    T load(const char *name) {
        return reinterpret_cast<T>(GetProcAddress(lib, name));
    }

    bool open(const std::wstring &path, bool read_only = false) {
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
        column_type = load<decltype(column_type)>("sqlite3_column_type");
        column_double = load<decltype(column_double)>("sqlite3_column_double");
        column_count = load<decltype(column_count)>("sqlite3_column_count");
        column_name = load<decltype(column_name)>("sqlite3_column_name");
        if (!open_v2 || !prepare_v2 || !step || !finalize || !column_int64 || !column_text) return false;
        std::string utf8 = utf8_from_w(path);
        int flags = SQLITE_OPEN_READWRITE_ | (read_only ? 0 : SQLITE_OPEN_CREATE_);
        if (open_v2(utf8.c_str(), &db, flags, nullptr) != SQLITE_OK_) return false;
        if (busy_timeout) busy_timeout(db, 8000);
        if (!read_only) run("PRAGMA journal_mode=WAL;");
        run("PRAGMA foreign_keys=ON;");
        return true;
    }

    bool run(const std::string &sql) {
        char *err = nullptr;
        int rc = exec(db, sql.c_str(), nullptr, nullptr, &err);
        if (err) {
            logf("sqlite error: %s", err);
            LocalFree(err);
        }
        return rc == SQLITE_OK_;
    }

    std::string error() const { return errmsg ? errmsg(db) : "?"; }
};

// RAII statement + 바인딩 편의
class Stmt {
public:
    Stmt(Sqlite &db, const std::string &sql) : db_(db) {
        if (db.prepare_v2(db.db, sql.c_str(), -1, &st_, nullptr) != SQLITE_OK_)
            throw std::runtime_error("prepare failed: " + db.error() + " :: " + sql.substr(0, 120));
    }
    ~Stmt() {
        if (st_) db_.finalize(st_);
    }
    Stmt(const Stmt &) = delete;
    Stmt &operator=(const Stmt &) = delete;

    Stmt &text(int i, const std::string &s) {
        db_.bind_text(st_, i, s.c_str(), (int)s.size(), SQLITE_TRANSIENT_);
        return *this;
    }
    Stmt &text_opt(int i, const std::string &s, bool present = true) {
        if (present) return text(i, s);
        return *this;
    }
    Stmt &i64(int i, long long v) {
        db_.bind_int64(st_, i, v);
        return *this;
    }
    bool step() { return db_.step(st_) == SQLITE_ROW_; }
    bool done() { return db_.step(st_) == SQLITE_DONE_; }
    // 같은 SQL 을 여러 번 실행할 때 (파라미터는 매번 다시 바인딩해야 한다)
    void reset() {
        if (db_.reset) db_.reset(st_);
    }
    long long col_i64(int i) { return db_.column_int64(st_, i); }
    bool col_null(int i) { return db_.column_type && db_.column_type(st_, i) == 5; }
    std::string col_text(int i) {
        const unsigned char *t = db_.column_text(st_, i);
        return t ? reinterpret_cast<const char *>(t) : "";
    }
    long long last_id() { return db_.last_insert_rowid(db_.db); }
    sqlite3_stmt *raw() { return st_; }
    int col_index(const std::string &name) {
        if (!db_.column_count || !db_.column_name) return 0;
        int n = db_.column_count(st_);
        for (int i = 0; i < n; ++i)
            if (name == db_.column_name(st_, i)) return i;
        return 0;
    }

private:
    Sqlite &db_;
    sqlite3_stmt *st_ = nullptr;
};

// 결과 전체를 (컬럼명 -> 값) 문자열 맵으로
inline std::vector<std::map<std::string, std::string>> query_maps(Sqlite &db, const std::string &sql,
                                                                 const std::vector<std::string> &params = {}) {
    std::vector<std::map<std::string, std::string>> out;
    Stmt st(db, sql);
    for (size_t i = 0; i < params.size(); ++i) st.text((int)i + 1, params[i]);
    std::vector<std::string> names;
    for (int i = 0; i < 64; ++i) names.push_back("c" + std::to_string(i));
    while (st.step()) {
        std::map<std::string, std::string> row;
        for (int i = 0; i < 64; ++i) {
            if (st.col_null(i)) { row["c" + std::to_string(i)] = ""; continue; }
            row["c" + std::to_string(i)] = st.col_text(i);
        }
        out.push_back(std::move(row));
    }
    return out;
}

inline long long scalar_i64(Sqlite &db, const std::string &sql, const std::vector<std::string> &params = {}) {
    Stmt st(db, sql);
    for (size_t i = 0; i < params.size(); ++i) st.text((int)i + 1, params[i]);
    return st.step() ? st.col_i64(0) : 0;
}

inline std::string scalar_text(Sqlite &db, const std::string &sql, const std::vector<std::string> &params = {}) {
    Stmt st(db, sql);
    for (size_t i = 0; i < params.size(); ++i) st.text((int)i + 1, params[i]);
    return st.step() ? st.col_text(0) : "";
}

inline std::string human_size(long long n) {
    const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)n;
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; i++; }
    char buf[48];
    if (i == 0) std::snprintf(buf, sizeof buf, "%lld B", n);
    else std::snprintf(buf, sizeof buf, "%.1f %s", v, units[i]);
    return buf;
}
