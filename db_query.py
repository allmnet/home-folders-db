# -*- coding: utf-8 -*-
"""DB 조회 공용 모듈 (query.py CLI 와 mcp_server.py 가 공유)."""
import json
import sqlite3
from pathlib import Path

HERE = Path(__file__).resolve().parent
DB_PATH = HERE / "data" / "home_folders.db"


def connect(readonly=True):
    conn = sqlite3.connect(f"file:{DB_PATH}?mode={'ro' if readonly else 'rw'}", uri=True)
    conn.row_factory = sqlite3.Row
    return conn


def human_size(n):
    n = float(n or 0)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024 or unit == "TB":
            return f"{n:.1f} {unit}" if unit != "B" else f"{int(n)} B"
        n /= 1024


def rows_to_dicts(rows):
    out = []
    for r in rows:
        d = dict(r)
        if "size_bytes" in d:
            d["size_human"] = human_size(d["size_bytes"])
        out.append(d)
    return out


def stats(conn):
    q = lambda s: conn.execute(s).fetchone()[0]
    return {
        "folders": q("SELECT count(*) FROM folders WHERE is_present=1"),
        "folders_missing": q("SELECT count(*) FROM folders WHERE is_present=0"),
        "programs": q("SELECT count(*) FROM programs"),
        "links": q("SELECT count(*) FROM folder_programs"),
        "unknown_folders": q("SELECT count(*) FROM v_unknown_folders"),
        "stale_candidates": q("SELECT count(*) FROM v_stale_candidates"),
        "total_size_human": human_size(q("SELECT COALESCE(sum(size_bytes),0) FROM folders WHERE is_present=1")),
        "by_root": rows_to_dicts(conn.execute(
            "SELECT root_type, count(*) AS folders, sum(size_bytes) AS size_bytes FROM folders WHERE is_present=1 GROUP BY root_type")),
        "last_scan": (dict(conn.execute("SELECT * FROM scan_runs ORDER BY id DESC LIMIT 1").fetchone() or {})),
    }


def lookup_folder(conn, text, limit=20):
    """폴더명/경로/프로그램명으로 폴더를 찾는다 (부분일치 + FTS)."""
    like = f"%{text}%"
    rows = conn.execute("""
        SELECT f.id AS folder_id, f.path, f.name, f.root_type, f.size_bytes, f.file_count,
               f.newest_mtime, f.folder_kind, f.cleanup_action,
               p.name AS program_name, p.publisher, fp.confidence, fp.match_type, fp.evidence
        FROM folders f
        LEFT JOIN folder_programs fp ON fp.folder_id=f.id
        LEFT JOIN programs p ON p.id=fp.program_id
        WHERE f.is_present=1 AND (f.path LIKE ? OR f.name LIKE ? OR p.name LIKE ?)
        ORDER BY f.size_bytes DESC LIMIT ?""", (like, like, like, limit)).fetchall()
    return rows_to_dicts(rows)


def folder_detail(conn, folder_id=None, path=None):
    if folder_id is not None:
        row = conn.execute("SELECT * FROM folders WHERE id=?", (folder_id,)).fetchone()
    else:
        row = conn.execute("SELECT * FROM folders WHERE lower(path)=lower(?)", (path,)).fetchone()
        if row is None:  # 부분일치 fallback
            row = conn.execute("SELECT * FROM folders WHERE path LIKE ?", (f"%{path}%",)).fetchone()
    if row is None:
        return {"error": "folder not found"}
    d = dict(row)
    d["size_human"] = human_size(d["size_bytes"])
    d["programs"] = rows_to_dicts(conn.execute("""
        SELECT p.name, p.publisher, p.version, p.install_location, fp.confidence, fp.match_type, fp.evidence
        FROM folder_programs fp JOIN programs p ON p.id=fp.program_id
        WHERE fp.folder_id=? ORDER BY fp.confidence DESC""", (d["id"],)))
    d["executables"] = rows_to_dicts(conn.execute(
        "SELECT path,name,product_name,company_name,file_description,file_version FROM executables WHERE folder_id=? LIMIT 30", (d["id"],)))
    d["notes"] = rows_to_dicts(conn.execute(
        "SELECT note,source,created_at FROM folder_notes WHERE folder_id=? ORDER BY id", (d["id"],)))
    d["tistory_posts"] = rows_to_dicts(conn.execute(
        "SELECT post_id,blog_url,title,visibility,url,published_at FROM tistory_posts WHERE folder_id=?", (d["id"],)))
    for k in ("sample_files", "top_extensions"):
        try:
            d[k] = json.loads(d.get(k) or "null")
        except json.JSONDecodeError:
            pass
    return d


def largest_folders(conn, limit=30, root_type=None):
    sql = "SELECT * FROM v_largest_folders"
    params = []
    if root_type:
        sql += " WHERE root_type=?"
        params.append(root_type)
    sql += " LIMIT ?"
    params.append(limit)
    return rows_to_dicts(conn.execute(sql, params))


def unknown_folders(conn, limit=50, min_size_mb=0):
    return rows_to_dicts(conn.execute(
        "SELECT * FROM v_unknown_folders WHERE size_bytes >= ? ORDER BY size_bytes DESC LIMIT ?",
        (int(min_size_mb * 1024 * 1024), limit)))


def stale_candidates(conn, limit=30):
    return rows_to_dicts(conn.execute("SELECT * FROM v_stale_candidates ORDER BY size_bytes DESC LIMIT ?", (limit,)))


def program_folders(conn, program_name, limit=50):
    rows = conn.execute("""
        SELECT p.name AS program_name, p.publisher, p.version, p.install_location,
               f.path, f.name AS folder_name, f.size_bytes, f.newest_mtime, fp.confidence, fp.match_type
        FROM folder_programs fp
        JOIN programs p ON p.id=fp.program_id
        JOIN folders f ON f.id=fp.folder_id
        WHERE p.name LIKE ? AND f.is_present=1
        ORDER BY fp.confidence DESC, f.size_bytes DESC LIMIT ?""",
        (f"%{program_name}%", limit)).fetchall()
    return rows_to_dicts(rows)


def search(conn, query, limit=30):
    """FTS5 폴더명/경로/프로그램/메모 통합검색. FTS가 비면 LIKE로 폴백."""
    try:
        rows = conn.execute("""
            SELECT f.id AS folder_id, f.path, f.name, f.root_type, f.size_bytes,
                   v.best_program, v.best_confidence, f.newest_mtime, f.cleanup_action
            FROM folder_search fs
            JOIN folders f ON f.id=fs.rowid
            LEFT JOIN v_folder_detail v ON v.folder_id=f.id
            WHERE folder_search MATCH ? AND f.is_present=1
            ORDER BY f.size_bytes DESC LIMIT ?""", (query, limit)).fetchall()
        if rows:
            return rows_to_dicts(rows)
    except sqlite3.Error:
        pass
    return lookup_folder(conn, query, limit)


def add_note(conn, folder_id, note, source="ai"):
    conn.execute("INSERT INTO folder_notes(folder_id,note,source,created_at) VALUES(?,?,?,datetime('now','localtime'))",
                 (folder_id, note, source))
    conn.commit()
    return {"ok": True, "folder_id": folder_id}


def set_cleanup_action(conn, folder_id, action):
    allowed = {"keep", "review", "cache_candidate", "stale_candidate", "do_not_delete"}
    if action not in allowed:
        return {"error": f"allowed: {sorted(allowed)}"}
    conn.execute("UPDATE folders SET cleanup_action=? WHERE id=?", (action, folder_id))
    conn.commit()
    return {"ok": True, "folder_id": folder_id, "cleanup_action": action}
