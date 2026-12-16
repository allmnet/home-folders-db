# -*- coding: utf-8 -*-
"""DB 조회 공용 모듈 (query.py CLI 와 mcp_server.py 가 공유)."""
import json
import re
import sqlite3
from datetime import date, timedelta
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
        SELECT p.id AS program_id, p.name, p.publisher, p.version, p.install_location, p.source,
               fp.confidence, fp.match_type, fp.evidence
        FROM folder_programs fp JOIN programs p ON p.id=fp.program_id
        WHERE fp.folder_id=? ORDER BY fp.confidence DESC""", (d["id"],)))
    d["executables"] = rows_to_dicts(conn.execute(
        "SELECT path,name,product_name,company_name,file_description,file_version FROM executables WHERE folder_id=? LIMIT 30", (d["id"],)))
    d["notes"] = rows_to_dicts(conn.execute(
        "SELECT note,source,created_at FROM folder_notes WHERE folder_id=? ORDER BY id", (d["id"],)))
    d["usage"] = rows_to_dicts(conn.execute("""
        SELECT p.name AS program_name, u.first_seen_at, u.last_seen_at, u.hits
        FROM program_folder_usage u JOIN programs p ON p.id=u.program_id
        WHERE u.folder_id=? ORDER BY u.last_seen_at DESC, u.first_seen_at DESC""", (d["id"],)))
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


# ---------------------------------------------------------------- 삭제 후보 (orphan) 판정
CONTAINER_FOLDER_NAMES = {"programs", "packages", "microsoft", "google", "common files"}


def _alias_norm(name):
    """프로그램 존재 대조용 별칭 정규화: 괄호 접미사 제거 후 영숫자만 남긴다.
    예: 'LM Studio (updater)' -> 'lmstudio', 'hex (음성 인식 앱)' -> 'hex'"""
    if not name:
        return ""
    s = re.sub(r"\(.*?\)", " ", name).lower()
    s = re.sub(r"[^0-9a-z가-힣]+", "", s)
    return s


def _tokens(*texts):
    out = set()
    for t in texts:
        if t:
            out.update(w for w in re.split(r"[^0-9a-z가-힣]+", t.lower()) if len(w) >= 4)
    return out - {"cache", "캐시"}


def _program_existence(conn):
    """프로그램이 '지금도 존재하는가'를 세 증거로 판정해 정규화 이름 집합들을 만든다."""
    registry_norms, install_exists_norms = set(), set()
    alive_tokens = set()
    # 최신 스냅샷에 포함된 레지스트리 프로그램만 '현재 설치됨'으로 친다.
    # (프로그램 행은 이력으로 DB에 남으므로, 스냅샷에 없으면 삭제된 것으로 본다)
    try:
        latest_seen = {r[0] for r in conn.execute(
            "SELECT program_id FROM program_seen_runs"
            " WHERE scan_run_id = (SELECT max(id) FROM scan_runs WHERE status='done')")}
    except sqlite3.Error:
        latest_seen = set()
    for r in conn.execute("SELECT id, name, publisher, source, install_location FROM programs"):
        an = _alias_norm(r["name"])
        if not an:
            continue
        is_registry = r["source"] in ("registry_uninstall", "vscode_extension") and (not latest_seen or r["id"] in latest_seen)
        install_ok = bool(r["install_location"]) and Path(r["install_location"]).exists()
        if is_registry:
            registry_norms.add(an)
        if install_ok:
            install_exists_norms.add(an)
        if is_registry or install_ok:
            # 'TechSmith Camtasia'(큐레이션명) ↔ 레지스트리 'Camtasia 2022' 같은 토큰 일치 허용
            alive_tokens.update(_tokens(r["name"], r["publisher"],
                                        Path(r["install_location"]).name if r["install_location"] else ""))
    # 폴더 안 exe가 실제로 존재하는 프로그램 (포터블 앱 포함)
    exe_norms = set()
    for r in conn.execute("""
            SELECT DISTINCT p.name AS pname, e.path AS epath
            FROM executables e
            JOIN folder_programs fp ON fp.folder_id = e.folder_id
            JOIN programs p ON p.id = fp.program_id"""):
        if Path(r["epath"]).exists():
            an = _alias_norm(r["pname"])
            if an:
                exe_norms.add(an)
                alive_tokens.update(_tokens(r["pname"]))
    return registry_norms, install_exists_norms, exe_norms, alive_tokens


def removed_programs(conn):
    """이전 전체 스캔에는 있었지만 최신 스캔에서 사라진 레지스트리 프로그램 (사용자가 삭제한 것)."""
    rows = rows_to_dicts(conn.execute("""
        SELECT p.id AS program_id, p.name, p.publisher, p.version, p.install_location, p.last_seen_run_at,
               (SELECT count(DISTINCT folder_id) FROM v_orphan_history oh WHERE oh.removed_program = p.name) AS orphan_folder_count
        FROM v_removed_programs p ORDER BY p.name"""))
    # "업데이트로 교체된 구버전"과 실제 삭제를 구분한다
    try:
        live_prefixes = set()
        for r in conn.execute("""
                SELECT install_location FROM programs
                WHERE source='vscode_extension' AND install_location<>''
                  AND id IN (SELECT program_id FROM program_seen_runs
                             WHERE scan_run_id=(SELECT max(id) FROM scan_runs WHERE status='done'))"""):
            path = (r[0] or "").lower()
            if "-" in path:
                live_prefixes.add(path.rsplit("-", 1)[0])
        for row in rows:
            install = (row.get("install_location") or "").lower()
            row["change_kind"] = ("updated"
                                  if install and "-" in install and install.rsplit("-", 1)[0] in live_prefixes
                                  else "removed")
    except sqlite3.Error:
        pass
    return rows


def orphan_candidates(conn, min_size_mb=0):
    """프로그램은 사라졌는데 폴더만 남은 '삭제 후보' 목록.

    판정:
      - 연결된 프로그램이 전부 '지금 존재하지 않음' (레지스트리·설치경로·exe·토큰 일치 어느 것도 없음)
      - 컨테이너 폴더(Programs/Packages/Microsoft/Google)·공용 프로그램 폴더는 제외
      - 폴더 안에 exe가 남아 있으면 포터블 앱 설치 폴더로 보고 제외 (updater 캐시는 review로)
      - 현재 상태 추정만으로는 orphan_review까지만. orphan_high는 스냅샷 이력
        (이전 스캔에 있던 프로그램이 최신 스캔에서 사라짐)으로 확정된 경우에만 부여한다.
      - 현재 상태 후보는 AppData Local/Roaming, 90일 이상 미수정, 캐시성 프로그램명 아님,
        게임 데이터 아님 조건에서만 허용 (Home/LocalLow 폴더는 스냅샷 확정 건만).
    """
    registry_norms, install_norms, exe_norms, alive_tokens = _program_existence(conn)
    alive = registry_norms | install_norms | exe_norms

    def program_alive(name):
        if _alias_norm(name) in alive:
            return True
        return bool(_tokens(name) & alive_tokens)

    history = {}
    try:
        for r in conn.execute("SELECT folder_id, removed_program FROM v_orphan_history"):
            history.setdefault(r["folder_id"], []).append(r["removed_program"])
    except sqlite3.Error:
        pass

    mappings = conn.execute("SELECT pattern, note_kr FROM known_mappings").fetchall()

    def mapping_note(root_type, name, path):
        low = path.lower()
        for m in mappings:
            pat = m["pattern"].lower()
            if ":" in pat and pat.split(":", 1)[0] in ("home", "appdata_local", "appdata_roaming", "appdata_locallow"):
                rt, nm = pat.split(":", 1)
                if rt == root_type and nm == name.lower():
                    return m["note_kr"] or ""
            elif pat in low:
                return m["note_kr"] or ""
        return ""

    out = []
    folders = conn.execute("""
        SELECT * FROM folders WHERE is_present=1
          AND (root_type LIKE 'appdata%' OR name LIKE '.%')""").fetchall()
    min_bytes = int(min_size_mb * 1024 * 1024)
    for f in folders:
        if f["size_bytes"] < min_bytes or f["name"].lower() in CONTAINER_FOLDER_NAMES:
            continue
        if "in_use_now" in f.keys() and f["in_use_now"]:
            continue  # 지금 사용 중인 폴더는 삭제 후보가 아니다
        links = conn.execute("""
            SELECT p.name, p.source FROM folder_programs fp JOIN programs p ON p.id=fp.program_id
            WHERE fp.folder_id=?""", (f["id"],)).fetchall()
        if not links:
            continue
        if any("공용" in (r["name"] or "") or (r["name"] or "").lower().startswith("xdg") for r in links):
            continue
        absent = [r["name"] for r in links if not program_alive(r["name"])]
        if not absent or len(absent) < len(links):
            continue  # 전부 사라진 경우만 후보 (일부 프로그램만 사라진 공유 폴더는 제외)
        exe_present = any(Path(r[0]).exists() for r in
                          conn.execute("SELECT path FROM executables WHERE folder_id=? LIMIT 10", (f["id"],)))
        is_updater = "updater" in f["name"].lower()
        if exe_present and not is_updater:
            continue  # 포터블 앱/설치 폴더가 아직 살아 있음
        kind = f["folder_kind"] or "program_data"
        snapshot_removed = f["id"] in history
        # 현재 상태만으로 판정할 때의 오탐 방지 (스냅샷 확정 건은 아래에서 별도 허용)
        cutoff90 = (date.today() - timedelta(days=90)).isoformat()
        stale90 = (not f["newest_mtime"]) or (f["newest_mtime"][:10] <= cutoff90)
        cache_named = all(any(w in (r["name"] or "").lower() for w in ("cache", "캐시")) for r in links)
        platform = f["name"].lower() in {"steam", "epicgameslauncher", "battlenet", "riotclientservices"}
        eligible_current = (
            f["root_type"] in ("appdata_local", "appdata_roaming")
            and kind not in ("game_data",)
            and stale90 and not cache_named and not platform
        )
        if not snapshot_removed and not eligible_current:
            continue
        reasons = [f"연결 프로그램이 현재 설치돼 있지 않음: {', '.join(absent)}"]
        # orphan_high는 스냅샷 이력으로 삭제가 확정된 경우에만 (현재 상태 추정만으론 절대 high 금지)
        tier = "orphan_review"
        if snapshot_removed and f["root_type"].startswith("appdata") \
                and kind not in ("game_data", "user_data", "user_project") \
                and not (exe_present and not is_updater):
            tier = "orphan_high"
            reasons.append("스냅샷 이력으로 삭제가 확정된 프로그램의 폴더")
        if f["root_type"] == "home" or kind in ("game_data", "user_data", "user_project"):
            reasons.append("게임 세이브·사용자 데이터 폴더 — 삭제 시 데이터 소실 가능, 직접 확인 필요")
        if is_updater:
            reasons.append("업데이터 캐시 폴더")
        if exe_present and is_updater:
            reasons.append("폴더 안 설치 파일(updater)이 남아 있음")
        if snapshot_removed:
            reasons.append(f"이전 스캔에 있던 프로그램이 사라짐: {', '.join(sorted(set(history[f['id']])))}")
        if not f["newest_mtime"]:
            reasons.append("파일 없음(빈 폴더)")
        out.append({
            "folder_id": f["id"], "path": f["path"], "name": f["name"], "root_type": f["root_type"],
            "size_bytes": f["size_bytes"], "newest_mtime": f["newest_mtime"],
            "folder_kind": kind, "cleanup_action": f["cleanup_action"],
            "tier": tier, "absent_programs": absent,
            "linked_programs": [r["name"] for r in links],
            "reasons_kr": reasons,
            "mapping_note": mapping_note(f["root_type"], f["name"], f["path"]),
            "suggested_action_kr": ("삭제 후보 — 프로그램 흔적만 남음" if tier == "orphan_high"
                                    else "확인 후 삭제 판단 (게임 세이브/업데이터 등)"),
        })
    out.sort(key=lambda d: d["size_bytes"], reverse=True)
    return rows_to_dicts(out)


def folder_history(conn, folder_id=None, text=None):
    """한 폴더의 존재 이력: 어느 스캔에 있었고, 삭제됐다면 마지막/처음 없는 시점을 구간으로 반환.

    folder_seen_runs 스냅샷이 있는 스캔부터 정확히 추적된다. 그 이전 구간은
    folders.last_seen_at 과 폴더-프로그램 링크 스냅샷으로 보완한다.
    """
    if folder_id is None:
        row = conn.execute("SELECT * FROM folders WHERE lower(path)=lower(?)", (text,)).fetchone()
        if row is None:
            row = conn.execute("SELECT * FROM folders WHERE name=? ORDER BY size_bytes DESC LIMIT 1", (text,)).fetchone()
        if row is None:
            row = conn.execute("SELECT * FROM folders WHERE path LIKE ? ORDER BY length(path) LIMIT 1",
                               (f"%{text}%",)).fetchone()
        if row is None:
            return {"error": "folder not found"}
        folder_id = row["id"]
    else:
        row = conn.execute("SELECT * FROM folders WHERE id=?", (folder_id,)).fetchone()
        if row is None:
            return {"error": "folder not found"}

    done_runs = conn.execute(
        "SELECT id, started_at FROM scan_runs WHERE status='done' ORDER BY id").fetchall()
    done_ids = {r["id"]: r["started_at"] for r in done_runs}
    try:
        seen_runs = [r["scan_run_id"] for r in conn.execute(
            "SELECT scan_run_id FROM folder_seen_runs WHERE folder_id=? ORDER BY scan_run_id", (folder_id,))]
    except sqlite3.Error:
        seen_runs = []
    link_runs = []
    try:
        link_runs = [r["scan_run_id"] for r in conn.execute(
            "SELECT DISTINCT scan_run_id FROM folder_program_seen_runs WHERE folder_id=? ORDER BY scan_run_id",
            (folder_id,))]
    except sqlite3.Error:
        pass
    # folder_seen_runs가 있는 시대(era)부터는 그 스냅샷이 존재의 진실 기준이다.
    # 그 이전 시대의 링크 스냅샷은 삭제된 폴더의 낡은 링크가 섞일 수 있어
    # folders.last_seen_at(=마지막으로 직접 확인된 스캔 시작시각) 이전 것만 인정한다.
    try:
        era_start = conn.execute("SELECT min(scan_run_id) FROM folder_seen_runs").fetchone()[0]
    except sqlite3.Error:
        era_start = None
    present = set(seen_runs)
    for rid in link_runs:
        if era_start is not None and rid >= era_start:
            continue
        started = done_ids.get(rid)
        if started is not None and row["last_seen_at"] and started <= row["last_seen_at"]:
            present.add(rid)
        elif not era_start:
            present.add(rid)
    present_runs = sorted(present)
    last_present_run = max(present_runs) if present_runs else None
    first_missing_run = None
    if last_present_run is not None:
        for rid in sorted(done_ids):
            if rid > last_present_run and rid not in present_runs:
                first_missing_run = rid
                break
    deleted_between = None
    if not row["is_present"] and last_present_run is not None and first_missing_run is not None:
        deleted_between = [done_ids.get(last_present_run) or row["last_seen_at"], done_ids.get(first_missing_run)]
    elif not row["is_present"]:
        deleted_between = [row["last_seen_at"], None]
    return {
        "folder_id": folder_id, "path": row["path"], "name": row["name"],
        "is_present": bool(row["is_present"]),
        "first_seen_at": row["first_seen_at"], "last_seen_at": row["last_seen_at"],
        "present_in_runs": [{"scan_run_id": rid, "started_at": done_ids.get(rid)} for rid in present_runs],
        "last_present_run": last_present_run,
        "first_missing_run": first_missing_run,
        "deleted_between": deleted_between,
        "status_kr": "존재 중" if row["is_present"] else "삭제됨 (스캔에서 없음)",
        "notes": rows_to_dicts(conn.execute(
            "SELECT note, source, created_at FROM folder_notes WHERE folder_id=? ORDER BY id", (folder_id,))),
    }


def usage_report(conn, sort="last", limit=50, program=None):
    """사용 관찰 보고서: 프로그램↔폴더별 최초/마지막 사용 시각과 HIT 수.

    기본 스캔은 최초 관찰만 저장하므로 last_seen_at·hits 는 비어 있을 수 있다
    (`scan.py --usage-detail` 로 채운다). sort: last | hits | first.
    """
    order = {
        "last": "u.last_seen_at IS NULL, u.last_seen_at DESC, u.first_seen_at DESC",
        "hits": "u.hits DESC, u.last_seen_at DESC",
        "first": "u.first_seen_at DESC",
    }.get(sort)
    if order is None:
        return {"error": "sort must be one of: last, hits, first"}
    where, params = "", []
    if program:
        where = "WHERE p.name LIKE ?"
        params.append(f"%{program}%")
    rows = conn.execute(f"""
        SELECT p.name AS program_name, f.path AS folder_path, f.name AS folder_name,
               f.root_type, f.size_bytes, f.in_use_now, f.in_use_by,
               u.first_seen_at, u.last_seen_at, u.hits,
               CASE WHEN u.last_seen_at IS NULL THEN '(최초 관찰만 기록)' ELSE u.last_seen_at END AS last_used_display
        FROM program_folder_usage u
        JOIN programs p ON p.id = u.program_id
        JOIN folders f ON f.id = u.folder_id
        {where}
        ORDER BY {order} LIMIT ?""", params + [limit]).fetchall()
    return rows_to_dicts(rows)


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
