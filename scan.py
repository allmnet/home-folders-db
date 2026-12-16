# -*- coding: utf-8 -*-
"""로컬 Home / AppData 스캐너 -> SQLite DB (home-cleanup-db/data/home_folders.db)

수집 증거:
  1) 레지스트리 Uninstall 키 (설치 프로그램 목록)
  2) 실행 중 프로세스의 exe 경로 (psutil)
  3) 폴더 안 exe/dll 의 PE 버전정보 (ctypes VerQueryValueW, pywin32 불필요)
  4) 폴더 용량/파일수/최신수정시각, 샘플 파일명
  5) known_mappings.py 큐레이션 지식

사용법:
  python scan.py                 # 전체 스캔 + DB 갱신
  python scan.py --quick         # 용량만 (exe 버전정보 생략, 빠름)
  python scan.py --no-home       # AppData만
"""
import argparse
import ctypes
import json
import os
import re
import sqlite3
import sys
import time
import winreg
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
DB_PATH = HERE / "data" / "home_folders.db"
SCHEMA = HERE / "schema.sql"
REPARSE = 0x400
SKIP_DIR_NAMES = {  # Home 1단계에서 AppData와 별도로 처리하거나 스킵
    "appdata", "application data", "cookies", "local settings", "my documents",
    "netHood".lower(), "printhood", "recent", "sendto", "templates",
    "start menu", "sysinternals",
}
HOME_SKIP = {"appdata", "application data", "cookies", "local settings",
             "my documents", "nethood", "printhood", "recent", "sendto",
             "templates", "start menu"}


def now_iso():
    return datetime.now(timezone.utc).astimezone().isoformat(timespec="seconds")


def norm(s):
    """이름 비교용 정규화: 소문자, 버전숫자/구두점 제거."""
    if not s:
        return ""
    s = s.lower()
    s = re.sub(r"\(\d+(\.\d+)*\)", " ", s)
    s = re.sub(r"\b(v|version)\s*\d+(\.\d+)*\b", " ", s)
    s = re.sub(r"\d+(\.\d+){1,3}\b", " ", s)
    s = re.sub(r"[^0-9a-z가-힣]+", "", s)
    return s.strip()


# ---------------------------------------------------------------- PE 버전정보
def pe_version_info(path):
    """ctypes 로 파일 버전 리소스에서 ProductName/CompanyName 등을 읽는다."""
    try:
        size = ctypes.windll.version.GetFileVersionInfoSizeW(path, None)
        if not size:
            return {}
        buf = ctypes.create_string_buffer(size)
        if not ctypes.windll.version.GetFileVersionInfoW(path, 0, size, buf):
            return {}

        class VS_FIXED(ctypes.Structure):
            _fields_ = [("x", ctypes.c_ulong * 13)]

        out = {}
        ptr = ctypes.c_void_p()
        ln = ctypes.c_uint()
        if ctypes.windll.version.VerQueryValueW(buf, "\\VarFileInfo\\Translation", ctypes.byref(ptr), ctypes.byref(ln)):
            lang = ctypes.cast(ptr, ctypes.POINTER(ctypes.c_ulong * 2)).contents
            langs = [(lang[0] & 0xFFFF, lang[0] >> 16, lang[1] & 0xFFFF)]
        else:
            langs = [(0x0409, 0x04B0, 0x04B0)]
        for langid, _cp1, cp in langs:
            for key in ("ProductName", "CompanyName", "FileDescription", "FileVersion", "OriginalFilename"):
                sub = f"\\StringFileInfo\\{langid:04x}{cp:04x}\\{key}"
                if ctypes.windll.version.VerQueryValueW(buf, sub, ctypes.byref(ptr), ctypes.byref(ln)) and ln.value:
                    out[key] = ctypes.wstring_at(ptr, ln.value).strip("\x00").strip()
            if out.get("ProductName"):
                break
        return out
    except Exception:
        return {}


# ---------------------------------------------------------------- 레지스트리 프로그램
UNINSTALL_KEYS = [
    (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
    (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall"),
    (winreg.HKEY_CURRENT_USER, r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
]


def registry_programs():
    progs, seen = [], set()
    for hive, sub in UNINSTALL_KEYS:
        try:
            root = winreg.OpenKey(hive, sub)
        except OSError:
            continue
        with root:
            for i in range(winreg.QueryInfoKey(root)[0]):
                try:
                    sk = winreg.OpenKey(root, winreg.EnumKey(root, i))
                except OSError:
                    continue
                with sk:
                    def val(name):
                        try:
                            v, _ = winreg.QueryValueEx(sk, name)
                            return str(v).strip() if v not in (None, "") else ""
                        except OSError:
                            return ""
                    name = val("DisplayName")
                    if not name:
                        continue
                    key = (name.lower(), val("DisplayVersion").lower(), val("InstallLocation").lower())
                    if key in seen:
                        continue
                    seen.add(key)
                    progs.append({
                        "name": name, "publisher": val("Publisher") or None,
                        "version": val("DisplayVersion") or None,
                        "install_location": val("InstallLocation") or None,
                        "uninstall_string": val("UninstallString") or None,
                        "display_icon": val("DisplayIcon") or None,
                    })
    return progs


EDITOR_EXT_ROOTS = [
    ".vscode/extensions", ".vscode-insiders/extensions", ".vscodium/extensions",
    ".cursor/extensions", ".windsurf/extensions",
]


def vscode_extensions():
    """VS Code 계열 에디터 확장 목록 — 레지스트리에 안 잡히는 프로그램의 설치/삭제 추적용."""
    home = Path(os.environ["USERPROFILE"])
    out = []
    seen_dirs = set()
    for rel in EDITOR_EXT_ROOTS:
        root = home / rel
        if not root.is_dir():
            continue
        for d in sorted(root.iterdir(), key=lambda p: p.name.lower()):
            if not d.is_dir() or d.name in seen_dirs:
                continue
            seen_dirs.add(d.name)
            name = publisher = version = None
            pkg = d / "package.json"
            if pkg.is_file():
                try:
                    data = json.loads(pkg.read_text(encoding="utf-8", errors="ignore"))
                    disp = data.get("displayName") or ""
                    name = disp if disp and "%" not in disp else (data.get("name") or disp)
                    publisher = data.get("publisher")
                    version = str(data.get("version") or "") or None
                except (OSError, json.JSONDecodeError):
                    pass
            if not name:
                base = re.sub(r"-\d+\.\d+.*$", "", d.name)  # publisher.name-version
                name = base.split(".", 1)[-1] if "." in base else base
                if "." in base and not publisher:
                    publisher = base.split(".", 1)[0]
            if name:
                out.append({"name": str(name), "publisher": str(publisher) if publisher else None,
                            "version": version, "install_location": str(d),
                            "uninstall_string": None, "display_icon": None})
    return out


def running_processes():
    try:
        import psutil
    except ImportError:
        return []
    out = []
    for p in psutil.process_iter(["name", "exe"]):
        try:
            if p.info.get("exe"):
                out.append(p.info)
        except (psutil.NoSuchProcess, psutil.AccessDenied):
            pass
    return out


def open_handles():
    """현재 모든 프로세스가 열고 있는 파일 경로 한 번의 스냅샷 [(프로세스명, 소문자 경로)]."""
    try:
        import psutil
    except ImportError:
        return []
    out = []
    for p in psutil.process_iter(["name"]):
        try:
            files = p.open_files()
        except (psutil.NoSuchProcess, psutil.AccessDenied, psutil.ZombieProcess):
            continue
        name = p.info.get("name") or ""
        for f in files:
            out.append((name, f.path.lower()))
    return out


def in_use_users(path, handles):
    """이 폴더(또는 하위)의 파일을 열고 있는 프로세스 이름 목록."""
    low = path.lower().rstrip("\\")
    users = set()
    for name, hp in handles:
        if hp == low or hp.startswith(low + "\\"):
            users.add(name)
    return sorted(users)


def record_usage(conn, program_id, folder_id, ts, detail=False):
    """사용 관찰 1회 기록. 기본은 최초 시점만(중복 무시), detail=True면 마지막 시점·HIT 수 갱신."""
    if detail:
        conn.execute(
            "INSERT INTO program_folder_usage(program_id,folder_id,first_seen_at,last_seen_at,hits)"
            " VALUES(?,?,?,?,1) ON CONFLICT(program_id,folder_id)"
            " DO UPDATE SET last_seen_at=excluded.last_seen_at, hits=hits+1",
            (program_id, folder_id, ts, ts))
    else:
        conn.execute(
            "INSERT INTO program_folder_usage(program_id,folder_id,first_seen_at) VALUES(?,?,?)"
            " ON CONFLICT(program_id,folder_id) DO NOTHING",
            (program_id, folder_id, ts))


def mark_in_use(conn, fid, path, handles, prog_ids, ts, detail):
    """폴더의 사용중 여부를 저장하고, 사용중이면 프로그램과 연결해 사용 관찰을 남긴다."""
    users = in_use_users(path, handles)
    conn.execute("UPDATE folders SET in_use_now=?, in_use_by=? WHERE id=?",
                 (1 if users else 0, ",".join(users)[:400] or None, fid))
    for uname in users:
        pid = ensure_program(conn, uname, source="process_path", ts=ts)
        if pid:
            prog_ids.setdefault(pid, {"name": uname})
            record_usage(conn, pid, fid, ts, detail)


# ---------------------------------------------------------------- 폴더 스캔
def scan_folder(top: Path):
    """top 폴더 1개의 용량/파일수/최신시각/샘플/exe 목록 반환."""
    size = files = dirs = 0
    newest = oldest = None
    samples, exes = [], []
    ext_counter = Counter()
    base_depth = len(top.parts)
    for dirpath, dirnames, filenames in os.walk(top, topdown=True, followlinks=False):
        # 재parse(정션/심링크) 하위 디렉터리는 순회하지 않는다 (중복/루프 방지)
        keep = []
        for d in dirnames:
            full = os.path.join(dirpath, d)
            try:
                if os.stat(full).st_file_attributes & REPARSE:
                    continue
            except OSError:
                continue
            keep.append(d)
        dirnames[:] = keep
        depth = len(Path(dirpath).parts) - base_depth
        dirs += len(dirnames)
        for fn in filenames:
            fp = os.path.join(dirpath, fn)
            try:
                st = os.stat(fp)
            except OSError:
                continue
            size += st.st_size
            files += 1
            mt = st.st_mtime
            newest = mt if newest is None or mt > newest else newest
            oldest = mt if oldest is None or mt < oldest else oldest
            ext = os.path.splitext(fn)[1].lower()
            if ext:
                ext_counter[ext] += 1
            if depth <= 1 and len(samples) < 40:
                samples.append(fn)
            if fn.lower().endswith(".exe") and depth <= 4 and len(exes) < 30:
                exes.append(fp)
    def fmt(t):
        try:
            return datetime.fromtimestamp(t).astimezone().isoformat(timespec="seconds") if t else None
        except (OSError, OverflowError, ValueError):
            return None
    return {
        "size_bytes": size, "file_count": files, "dir_count": dirs,
        "newest_mtime": fmt(newest), "oldest_mtime": fmt(oldest),
        "sample_files": samples, "top_extensions": dict(ext_counter.most_common(8)),
        "exes": exes,
    }


def list_roots(include_home=True):
    home = Path(os.environ["USERPROFILE"])
    roots = []
    if include_home:
        roots.append(("home", home, HOME_SKIP))
    roots.append(("appdata_local", Path(os.environ["LOCALAPPDATA"]), set()))
    roots.append(("appdata_roaming", Path(os.environ["APPDATA"]), set()))
    roots.append(("appdata_locallow", home / "AppData" / "LocalLow", set()))
    return roots


# ---------------------------------------------------------------- DB
def connect():
    DB_PATH.parent.mkdir(parents=True, exist_ok=True)
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    conn.executescript(SCHEMA.read_text(encoding="utf-8"))
    # 기존 DB 마이그레이션 (CREATE TABLE IF NOT EXISTS 는 새 컬럼을 추가하지 않음)
    for ddl in ("ALTER TABLE folders ADD COLUMN in_use_now INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE folders ADD COLUMN in_use_by TEXT"):
        try:
            conn.execute(ddl)
        except sqlite3.OperationalError:
            pass
    conn.commit()
    return conn


def upsert_program(conn, p, ts):
    cur = conn.execute(
        "INSERT INTO programs(name,publisher,version,install_location,uninstall_string,display_icon,source,first_seen_at,last_seen_at)"
        " VALUES(?,?,?,?,?,?,'registry_uninstall',?,?)"
        " ON CONFLICT(name, version, install_location) DO UPDATE SET"
        " publisher=excluded.publisher, uninstall_string=excluded.uninstall_string,"
        " display_icon=excluded.display_icon, last_seen_at=excluded.last_seen_at RETURNING id",
        (p["name"], p.get("publisher"), p.get("version") or "", p.get("install_location") or "",
         p.get("uninstall_string"), p.get("display_icon"), ts, ts))
    return cur.fetchone()[0]


def ensure_program(conn, name, publisher=None, version=None, install_location=None, source="exe_version", ts=""):
    if not name:
        return None
    cur = conn.execute(
        "INSERT INTO programs(name,publisher,version,install_location,source,first_seen_at,last_seen_at)"
        " VALUES(?,?,?,?,?,?,?)"
        " ON CONFLICT(name, version, install_location) DO UPDATE SET last_seen_at=excluded.last_seen_at RETURNING id",
        (name, publisher, version or "", install_location or "", source, ts, ts))
    return cur.fetchone()[0]


def link(conn, folder_id, program_id, confidence, match_type, evidence, ts):
    conn.execute(
        "INSERT INTO folder_programs(folder_id,program_id,confidence,match_type,evidence,created_at)"
        " VALUES(?,?,?,?,?,?) ON CONFLICT(folder_id,program_id,match_type) DO UPDATE SET"
        " confidence=excluded.confidence, evidence=excluded.evidence",
        (folder_id, program_id, confidence, match_type, evidence, ts))


FTS_DDL = """CREATE VIRTUAL TABLE folder_search USING fts5(
    folder_name, path, program_name, publisher, note_kr, content = '')"""


def rebuild_fts(conn):
    # contentless FTS5 테이블은 DELETE 가 금지되므로 DROP 후 재생성한다
    conn.execute("DROP TABLE IF EXISTS folder_search")
    conn.execute(FTS_DDL)
    rows = conn.execute("""
        SELECT f.name, f.path,
               COALESCE(group_concat(p.name,' '),'') AS progs,
               COALESCE(group_concat(p.publisher,' '),'') AS pubs,
               COALESCE(max(km.note_kr),'') AS note
        FROM folders f
        LEFT JOIN folder_programs fp ON fp.folder_id=f.id
        LEFT JOIN programs p ON p.id=fp.program_id
        LEFT JOIN known_mappings km ON 0
        WHERE f.is_present=1
        GROUP BY f.id""").fetchall()
    # note_kr 은 known_mappings 조인 방법이 복잡하므로 폴더별 best note를 별도 조회해 채운다
    for r in rows:
        note_row = conn.execute(
            "SELECT note_kr FROM known_mappings WHERE pattern LIKE '%' || ? || '%'", (r["name"].lower(),)).fetchone()
        note = note_row[0] if note_row else ""
        conn.execute("INSERT INTO folder_search(rowid,folder_name,path,program_name,publisher,note_kr) VALUES(?,?,?,?,?,?)",
                     (conn.execute("SELECT id FROM folders WHERE path=?", (r["path"],)).fetchone()[0],
                      r["name"], r["path"], r["progs"], r["pubs"], note or ""))


STANDARD_HOME = {"desktop", "documents", "downloads", "pictures", "music", "videos",
                 "onedrive", "saved games", "contacts", "favorites", "links", "searches",
                 "3d objects"}


def classify(name, root_type, linked, newest_mtime, size, sample_files):
    low = name.lower()
    kind = "program_data" if root_type.startswith("appdata") else "user_data"
    if root_type == "home" and not low.startswith(".") and low not in STANDARD_HOME:
        kind = "user_project"   # 사용자가 만든 프로젝트 폴더 (AI, develop, comfy_test 등)
    if low.startswith("."):
        kind = "dev_tool"
    if any(k in low for k in ("cache", "temp", "tmp")):
        kind = "cache" if "temp" not in low else "temp"
    if linked:
        pass
    elif kind == "user_data":
        kind = "user_data"
    # cleanup_action
    action = "review"
    if kind in ("cache", "temp"):
        action = "cache_candidate"
    if root_type.startswith("appdata") and linked:
        action = "do_not_delete"
    if root_type.startswith("appdata") and not linked and newest_mtime:
        try:
            age_days = (datetime.now().astimezone() - datetime.fromisoformat(newest_mtime)).days
        except ValueError:
            age_days = 0
        if age_days > 180 and size >= 50 * 1024 * 1024:
            action = "stale_candidate"
    return kind, action


# ---------------------------------------------------------------- Home 프로젝트 하위 재생성 디렉터리
# 이름 -> (연결 런타임 프로그램, 설명). 삭제 대상이 아니라 '재생성 가능' 표시용 규칙.
REGENERABLE_SUBDIRS = {
    "node_modules": ("Node.js", "의존성 패키지 — npm/pnpm install로 재생성"),
    ".venv": ("Python", "가상환경 — 재생성 시 패키지 재설치 필요"),
    "venv": ("Python", "가상환경 — 재생성 시 패키지 재설치 필요"),
    "__pycache__": ("Python", "바이트코드 캐시"),
    ".pytest_cache": ("Python", "pytest 캐시"),
    ".mypy_cache": ("Python", "mypy 캐시"),
    ".tox": ("Python", "tox 테스트 환경"),
    "target": ("Rust", "Cargo 컴파일 산출물 — cargo build로 재생성 (cargo clean 상당)"),
    ".next": ("Next.js", "프레임워크 캐시/산출물"),
    ".nuxt": ("Nuxt", "프레임워크 캐시/산출물"),
    ".svelte-kit": ("SvelteKit", "프레임워크 캐시"),
    ".dart_tool": ("Flutter", "pub 캐시 — flutter pub get으로 재생성"),
    "coverage": (None, "커버리지 산출물"),
    "htmlcov": ("Python", "커버리지 리포트"),
    ".cache": (None, "프로젝트 로컬 캐시"),
    "build": (None, "빌드 산출물 (내용 확인 권장)"),
    "dist": (None, "배포 산출물 (내용 확인 권장)"),
    "out": (None, "빌드 산출물 (내용 확인 권장)"),
}
SUBDIR_MIN_SIZE = 10 * 1024 * 1024


def regenerable_subdirs(top: Path):
    """프로젝트 폴더에서 깊이<=4의 재생성 가능 디렉터리를 찾는다 (발견 시 그 안은 파지 않음)."""
    out = []
    for dirpath, dirnames, _fns in os.walk(top, topdown=True, followlinks=False):
        depth = len(Path(dirpath).relative_to(top).parts)
        keep = []
        for dname in dirnames:
            full = Path(dirpath) / dname
            try:
                if os.lstat(full).st_file_attributes & REPARSE:
                    continue
            except OSError:
                continue
            if dname == ".git":
                continue
            low = dname.lower()
            rule = REGENERABLE_SUBDIRS.get(low)
            if rule is None and low.startswith(".venv"):
                rule = ("Python", "가상환경 (.venv*) — 재생성 시 패키지 재설치 필요")
            if rule and depth + 1 <= 4:
                out.append((full, rule[0], rule[1]))
                continue
            if depth + 1 <= 4:
                keep.append(dname)
        dirnames[:] = keep
    return out


# ---------------------------------------------------------------- Home dot 폴더 하위 디렉터리
DOT_CONTAINER_SEGMENTS = {"share", "state", "lib", "registry", "extensions", "install", "bin"}
DOT_SKIP_ROOTS = {".ssh", ".azure", ".gnupg", ".aws", ".password-store", ".kube"}
DOT_SUBDIR_MIN_SIZE = 1 * 1024 * 1024


def dot_subdirs(top: Path):
    """dot 폴더 안의 도구별 하위 디렉터리를 열거한다.

    .local/share/<tool>, .vscode/extensions/<ext>, .cargo/registry/<...>
    같은 컨테이너 아래는 한 단계 더 내려가 도구 단위로 기록한다.
    """
    out = []

    def dirs_of(p):
        try:
            return [c for c in sorted(p.iterdir(), key=lambda x: x.name.lower())
                    if c.is_dir() and not (os.lstat(c).st_file_attributes & REPARSE)]
        except OSError:
            return []

    for child in dirs_of(top):
        if child.name.lower() in DOT_CONTAINER_SEGMENTS or top.name.lower() in (".local", ".cargo"):
            out.extend(dirs_of(child))
        else:
            out.append(child)
    return out


# ---------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true", help="exe 버전정보 생략")
    ap.add_argument("--no-home", action="store_true")
    ap.add_argument("--known-only", action="store_true", help="폴더 재스캔 없이 known_mappings만 DB에 적용")
    ap.add_argument("--usage-detail", action="store_true",
                    help="사용 관찰에 마지막 사용 시각·HIT 수까지 기록 (기본은 최초 관찰 1회만)")
    args = ap.parse_args()

    sys.path.insert(0, str(HERE))
    from known_mappings import KNOWN_MAPPINGS
    try:  # 로컬 전용 매핑(gitignore) — 이 PC에서만 확인되는 개별 앱 관찰
        from known_mappings_local import LOCAL_KNOWN_MAPPINGS
        KNOWN_MAPPINGS = KNOWN_MAPPINGS + LOCAL_KNOWN_MAPPINGS
    except ImportError:
        pass

    ts = now_iso()
    conn = connect()

    if args.known_only:
        for pattern, pname, publisher, kind, action, note in KNOWN_MAPPINGS:
            conn.execute(
                "INSERT INTO known_mappings(pattern,program_name,publisher,folder_kind,cleanup_action,note_kr,created_at,updated_at)"
                " VALUES(?,?,?,?,?,?,?,?) ON CONFLICT(pattern) DO UPDATE SET program_name=excluded.program_name,"
                " publisher=excluded.publisher, folder_kind=excluded.folder_kind, cleanup_action=excluded.cleanup_action,"
                " note_kr=excluded.note_kr, updated_at=excluded.updated_at",
                (pattern, pname, publisher, kind, action, note, ts, ts))
        conn.commit()
        rows = conn.execute("SELECT pattern,program_name,publisher,folder_kind,cleanup_action FROM known_mappings").fetchall()
        applied = 0
        for f in conn.execute("SELECT id,path,name,root_type FROM folders WHERE is_present=1").fetchall():
            for r in rows:
                pat = r["pattern"].lower()
                matched = False
                if ":" in pat and pat.split(":", 1)[0] in ("home", "appdata_local", "appdata_roaming", "appdata_locallow"):
                    rt, nm = pat.split(":", 1)
                    matched = (rt == f["root_type"] and nm == f["name"].lower())
                else:
                    matched = pat in f["path"].lower()
                if matched and r["program_name"]:
                    pid = ensure_program(conn, r["program_name"], publisher=r["publisher"], source="curated", ts=ts)
                    if pid:
                        link(conn, f["id"], pid, 75, "curated", f"known_mapping pattern={r['pattern']}", ts)
                        conn.execute("UPDATE folders SET folder_kind=COALESCE(?,folder_kind), cleanup_action=? WHERE id=?",
                                     (r["folder_kind"], r["cleanup_action"] or "review", f["id"]))
                        applied += 1
                    break
        rebuild_fts(conn)
        conn.commit()
        print(f"[known-only] applied={applied} mappings={len(KNOWN_MAPPINGS)}")
        conn.close()
        return

    run_id = conn.execute(
        "INSERT INTO scan_runs(started_at,host,user_profile,roots_json,status) VALUES(?,?,?,?, 'running')",
        (ts, os.environ.get("COMPUTERNAME", ""), os.environ.get("USERPROFILE", ""),
         json.dumps([r for r, _, _ in list_roots(not args.no_home)]))).lastrowid
    conn.commit()

    # 1) 레지스트리 프로그램
    progs = registry_programs()
    prog_ids = {}          # id -> dict
    by_norm_name = {}
    for p in progs:
        pid = upsert_program(conn, p, ts)
        prog_ids[pid] = p
        by_norm_name.setdefault(norm(p["name"]), []).append(pid)
    conn.commit()
    print(f"[registry] programs={len(progs)}", flush=True)

    # 1b) 에디터 확장 (VS Code/Cursor/Windsurf) — 설치/삭제 스냅샷 추적 대상에 포함
    exts = vscode_extensions()
    for p in exts:
        pid = ensure_program(conn, p["name"], publisher=p.get("publisher"), version=p.get("version"),
                             install_location=p.get("install_location"), source="vscode_extension", ts=ts)
        if pid:
            prog_ids[pid] = p
            by_norm_name.setdefault(norm(p["name"]), []).append(pid)
    conn.commit()
    print(f"[extensions] editor extensions={len(exts)}", flush=True)

    processes = running_processes()
    print(f"[process] running={len(processes)}", flush=True)
    handles = open_handles()
    print(f"[handles] open files={len(handles)} (usage_detail={args.usage_detail})", flush=True)

    # 2) known_mappings 적재 (큐레이션은 덮어씀)
    for pattern, pname, publisher, kind, action, note in KNOWN_MAPPINGS:
        conn.execute(
            "INSERT INTO known_mappings(pattern,program_name,publisher,folder_kind,cleanup_action,note_kr,created_at,updated_at)"
            " VALUES(?,?,?,?,?,?,?,?) ON CONFLICT(pattern) DO UPDATE SET program_name=excluded.program_name,"
            " publisher=excluded.publisher, folder_kind=excluded.folder_kind, cleanup_action=excluded.cleanup_action,"
            " note_kr=excluded.note_kr, updated_at=excluded.updated_at",
            (pattern, pname, publisher, kind, action, note, ts, ts))
    conn.commit()
    known_rows = conn.execute("SELECT pattern,program_name,publisher,folder_kind,cleanup_action,note_kr FROM known_mappings").fetchall()

    def known_match(root_type, folder_name, path_str):
        low_path = path_str.lower()
        for r in known_rows:
            pat = r["pattern"].lower()
            if pat.startswith(("home:", "appdata_local:", "appdata_roaming:", "appdata_locallow:")):
                rt, nm = pat.split(":", 1)
                if rt == root_type and nm == folder_name.lower():
                    return r
            elif pat in low_path:
                return r
        return None

    # 이 실행에서 본 폴더 (사라진 표시용)
    seen_paths = set()

    for root_type, root_path, skip in list_roots(not args.no_home):
        if not root_path.exists():
            continue
        tops = sorted([d for d in root_path.iterdir() if d.is_dir()], key=lambda p: p.name.lower())
        print(f"[{root_type}] {len(tops)} folders ...", flush=True)
        for top in tops:
            if top.name.lower() in skip:
                continue
            try:
                is_rep = bool(os.stat(top).st_file_attributes & REPARSE)
            except OSError:
                is_rep = False
            path_str = str(top)
            seen_paths.add(path_str.lower())

            if is_rep:
                info = {"size_bytes": 0, "file_count": 0, "dir_count": 0, "newest_mtime": None,
                        "oldest_mtime": None, "sample_files": [], "top_extensions": {}, "exes": []}
            else:
                t0 = time.time()
                info = scan_folder(top)
                print(f"  {top.name}: {info['file_count']} files, {info['size_bytes']/1e6:.1f} MB ({time.time()-t0:.1f}s)", flush=True)

            km = known_match(root_type, top.name, path_str)
            linked_names = []
            # 잠정 kind/action (연결 확정 후 재계산)
            cur = conn.execute(
                "INSERT INTO folders(path,name,parent_path,root_type,size_bytes,file_count,dir_count,newest_mtime,oldest_mtime,"
                "sample_files,top_extensions,is_present,is_reparse,folder_kind,cleanup_action,first_seen_at,last_seen_at,scan_run_id)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"
                " ON CONFLICT(path) DO UPDATE SET size_bytes=excluded.size_bytes,file_count=excluded.file_count,"
                "dir_count=excluded.dir_count,newest_mtime=excluded.newest_mtime,oldest_mtime=excluded.oldest_mtime,"
                "sample_files=excluded.sample_files,top_extensions=excluded.top_extensions,is_present=1,"
                "is_reparse=excluded.is_reparse,last_seen_at=excluded.last_seen_at,scan_run_id=excluded.scan_run_id RETURNING id",
                (path_str, top.name, str(root_path), root_type, info["size_bytes"], info["file_count"], info["dir_count"],
                 info["newest_mtime"], info["oldest_mtime"], json.dumps(info["sample_files"], ensure_ascii=False),
                 json.dumps(info["top_extensions"], ensure_ascii=False), 1, 1 if is_rep else 0,
                 (km["folder_kind"] if km else None),
                 (km["cleanup_action"] if km and km["cleanup_action"] else "review"),
                 ts, ts, run_id))
            fid = cur.fetchone()[0]
            # 이전 스캔의 자동 링크는 낡을 수 있으므로 전부 지우고 이번 스캔 증거로 다시 만든다 (curated도 재적용됨)
            conn.execute("DELETE FROM folder_programs WHERE folder_id=?", (fid,))
            mark_in_use(conn, fid, path_str, handles, prog_ids, ts, args.usage_detail)

            folder_low = path_str.lower()
            folder_norm = norm(top.name)
            # 프로그램 소유 판별이 의미 있는 폴더만 자동연결한다 (사용자 프로젝트 폴더의 .venv exe 등은 노이즈)
            auto_link_ok = root_type.startswith("appdata") or top.name.startswith(".")

            # 증거 A: InstallLocation 포함 관계 (깊으면 컨테이너 폴더의 간접증거라 신뢰도 하향)
            for pid, p in prog_ids.items():
                il = (p.get("install_location") or "").rstrip("\\").lower()
                if not il:
                    continue
                if folder_low == il or folder_low.startswith(il + "\\") or il.startswith(folder_low + "\\"):
                    if il.startswith(folder_low + "\\"):
                        depth = len(Path(il).relative_to(Path(folder_low)).parts)
                    else:
                        depth = 0
                    conf = 95 if depth <= 1 else 70
                    link(conn, fid, pid, conf, "install_path", f"InstallLocation={p['install_location']} (depth={depth})", ts)
                    linked_names.append(p["name"])

            # 증거 B: 실행 중 프로세스 exe 가 이 폴더 안
            GENERIC_RUNTIME = {"python", "pythonw", "node", "bun", "deno"}
            if auto_link_ok:
                for pr in processes:
                    exe = pr.get("exe") or ""
                    if exe.lower().startswith(folder_low + "\\"):
                        pname = re.sub(r"\.exe$", "", pr.get("name") or Path(exe).stem, flags=re.I)
                        pid = ensure_program(conn, pname, source="process_path", ts=ts)
                        if pid:
                            prog_ids.setdefault(pid, {"name": pname})
                            # 캐시 아래에서 실행 중인 프로세스(uv tool 환경 등)는 폴더 소유자가 아니다
                            conf = 50 if ("\\cache\\" in exe.lower() or pname.lower() in GENERIC_RUNTIME) else 90
                            link(conn, fid, pid, conf, "process_path", f"running exe={exe}", ts)
                            linked_names.append(pname)

            # 증거 C: 폴더 안 exe 버전정보
            if not args.quick:
                for exe in info["exes"][:30]:
                    vi = pe_version_info(exe)
                    conn.execute(
                        "INSERT INTO executables(folder_id,path,name,product_name,company_name,file_description,file_version)"
                        " VALUES(?,?,?,?,?,?,?) ON CONFLICT(path) DO UPDATE SET folder_id=excluded.folder_id,"
                        " product_name=excluded.product_name, company_name=excluded.company_name,"
                        " file_description=excluded.file_description, file_version=excluded.file_version",
                        (fid, exe, Path(exe).name, vi.get("ProductName"), vi.get("CompanyName"),
                         vi.get("FileDescription"), vi.get("FileVersion")))
                    pname = vi.get("ProductName")
                    if not pname or not auto_link_ok:
                        continue
                    # 레지스트리에 없어도 exe 증거로 프로그램 생성 (포터블/Electron 앱)
                    pid = ensure_program(conn, pname, publisher=vi.get("CompanyName"), version=vi.get("FileVersion"), ts=ts)
                    if pid:
                        prog_ids.setdefault(pid, {"name": pname})
                        conf = 85 if (norm(pname) == folder_norm or norm(pname) in by_norm_name) else 70
                        link(conn, fid, pid, conf, "exe_version", f"exe={exe} ProductName={pname}", ts)
                        linked_names.append(pname)

            # 증거 D: 이름 정규화 일치
            if auto_link_ok:
                for pid in by_norm_name.get(folder_norm, []):
                    link(conn, fid, pid, 80, "name_match", f"folder='{top.name}' ~ program='{prog_ids[pid]['name']}'", ts)
                    linked_names.append(prog_ids[pid]["name"])

            # 증거 E: 큐레이션 매핑
            if km and km["program_name"]:
                pid = ensure_program(conn, km["program_name"], publisher=km["publisher"], source="curated", ts=ts)
                if pid:
                    prog_ids.setdefault(pid, {"name": km["program_name"]})
                    link(conn, fid, pid, 75, "curated", f"known_mapping pattern={km['pattern']}", ts)
                    linked_names.append(km["program_name"])

            # kind/action 확정
            kind, action = classify(top.name, root_type, bool(linked_names), info["newest_mtime"], info["size_bytes"], info["sample_files"])
            if km:
                kind = km["folder_kind"] or kind
                if km["cleanup_action"]:
                    action = km["cleanup_action"]
            conn.execute("UPDATE folders SET folder_kind=?, cleanup_action=? WHERE id=?", (kind, action, fid))
            conn.commit()

            # Home 프로젝트 하위 재생성 가능 디렉터리 (node_modules/.venv/target 등, root_type=home_subdir)
            if root_type == "home" and not top.name.startswith(".") \
                    and top.name.lower() not in STANDARD_HOME and not is_rep:
                for sub_path, runtime, reason in regenerable_subdirs(top):
                    sinfo = scan_folder(sub_path)
                    if sinfo["size_bytes"] < SUBDIR_MIN_SIZE:
                        continue
                    spath = str(sub_path)
                    seen_paths.add(spath.lower())
                    print(f"  [subdir] {sub_path.name}: {sinfo['size_bytes']/1e6:.1f} MB ({sub_path.parent.name})", flush=True)
                    cur = conn.execute(
                        "INSERT INTO folders(path,name,parent_path,root_type,size_bytes,file_count,dir_count,newest_mtime,oldest_mtime,"
                        "sample_files,top_extensions,is_present,is_reparse,folder_kind,cleanup_action,first_seen_at,last_seen_at,scan_run_id)"
                        " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"
                        " ON CONFLICT(path) DO UPDATE SET size_bytes=excluded.size_bytes,file_count=excluded.file_count,"
                        "dir_count=excluded.dir_count,newest_mtime=excluded.newest_mtime,oldest_mtime=excluded.oldest_mtime,"
                        "sample_files=excluded.sample_files,top_extensions=excluded.top_extensions,is_present=1,"
                        "last_seen_at=excluded.last_seen_at,scan_run_id=excluded.scan_run_id RETURNING id",
                        (spath, sub_path.name, str(top), "home_subdir", sinfo["size_bytes"], sinfo["file_count"], sinfo["dir_count"],
                         sinfo["newest_mtime"], sinfo["oldest_mtime"], json.dumps(sinfo["sample_files"], ensure_ascii=False),
                         json.dumps(sinfo["top_extensions"], ensure_ascii=False), 1, 0,
                         "cache", "cache_candidate", ts, ts, run_id))
                    sfid = cur.fetchone()[0]
                    conn.execute("DELETE FROM folder_programs WHERE folder_id=?", (sfid,))
                    mark_in_use(conn, sfid, spath, handles, prog_ids, ts, args.usage_detail)
                    if runtime:
                        pid = ensure_program(conn, runtime, source="curated", ts=ts)
                        if pid:
                            link(conn, sfid, pid, 70, "curated", f"regenerable_subdir rule: {sub_path.name} ({reason})", ts)
                    note_text = f"재생성 가능 디렉터리: {reason}"
                    exists_note = conn.execute(
                        "SELECT 1 FROM folder_notes WHERE folder_id=? AND note=?", (sfid, note_text)).fetchone()
                    if not exists_note:
                        conn.execute("INSERT INTO folder_notes(folder_id,note,source,created_at) VALUES(?,?, 'scan_rule', ?)",
                                     (sfid, note_text, ts))
                    conn.commit()

            # Home dot 폴더 하위 디렉터리 (.cache/<tool>, .config/<app>, .vscode/extensions/<ext> 등)
            if root_type == "home" and top.name.startswith(".") \
                    and top.name.lower() not in DOT_SKIP_ROOTS and not is_rep:
                for sub_path in dot_subdirs(top):
                    sinfo = scan_folder(sub_path)
                    if sinfo["size_bytes"] < DOT_SUBDIR_MIN_SIZE:
                        continue
                    spath = str(sub_path)
                    seen_paths.add(spath.lower())
                    print(f"  [dot-sub] {top.name}/{sub_path.name}: {sinfo['size_bytes']/1e6:.1f} MB", flush=True)
                    slow = sub_path.name.lower()
                    is_cache = any(k in slow for k in ("cache", "temp", "tmp", "log", "crash")) \
                        or "\\cache\\" in spath.lower()
                    skind = "cache" if is_cache else ("config" if top.name.lower() in (".config", ".local") else "dev_tool")
                    saction = "cache_candidate" if is_cache else "keep"
                    cur = conn.execute(
                        "INSERT INTO folders(path,name,parent_path,root_type,size_bytes,file_count,dir_count,newest_mtime,oldest_mtime,"
                        "sample_files,top_extensions,is_present,is_reparse,folder_kind,cleanup_action,first_seen_at,last_seen_at,scan_run_id)"
                        " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"
                        " ON CONFLICT(path) DO UPDATE SET size_bytes=excluded.size_bytes,file_count=excluded.file_count,"
                        "dir_count=excluded.dir_count,newest_mtime=excluded.newest_mtime,oldest_mtime=excluded.oldest_mtime,"
                        "sample_files=excluded.sample_files,top_extensions=excluded.top_extensions,is_present=1,"
                        "last_seen_at=excluded.last_seen_at,scan_run_id=excluded.scan_run_id RETURNING id",
                        (spath, sub_path.name, str(top), "home_dot_subdir", sinfo["size_bytes"], sinfo["file_count"], sinfo["dir_count"],
                         sinfo["newest_mtime"], sinfo["oldest_mtime"], json.dumps(sinfo["sample_files"], ensure_ascii=False),
                         json.dumps(sinfo["top_extensions"], ensure_ascii=False), 1, 0,
                         skind, saction, ts, ts, run_id))
                    sfid = cur.fetchone()[0]
                    conn.execute("DELETE FROM folder_programs WHERE folder_id=?", (sfid,))
                    mark_in_use(conn, sfid, spath, handles, prog_ids, ts, args.usage_detail)
                    # 확장 폴더 등 install_location이 하위 폴더 자체인 경우
                    for pid, p in list(prog_ids.items()):
                        il = (p.get("install_location") or "").rstrip("\\").lower()
                        if il and il == spath.lower():
                            link(conn, sfid, pid, 95, "install_path", f"InstallLocation={p['install_location']}", ts)
                    # 큐레이션 부분일치 패턴
                    for r in known_rows:
                        pat = r["pattern"].lower()
                        if ":" not in pat and pat in spath.lower() and r["program_name"]:
                            pid = ensure_program(conn, r["program_name"], publisher=r["publisher"], source="curated", ts=ts)
                            if pid:
                                prog_ids.setdefault(pid, {"name": r["program_name"]})
                                link(conn, sfid, pid, 75, "curated", f"known_mapping pattern={r['pattern']}", ts)
                            break
                    # 이름 정규화 일치 (+ folder명이 프로그램명에 포함되는 경우, claude -> Claude Code)
                    sub_norm = norm(sub_path.name)
                    for pid in by_norm_name.get(sub_norm, []):
                        link(conn, sfid, pid, 80, "name_match", f"folder='{sub_path.name}'", ts)
                    # 접두 일치만 허용 (claude -> Claude Code). 'studio'가 Android Studio/Visual Studio에 걸리는 것 같은 오탐 방지
                    if len(sub_norm) >= 6 and sub_norm not in ("cache", "temp", "share", "state", "registry", "toolchains", "studio"):
                        for prog_norm, pids in by_norm_name.items():
                            if prog_norm.startswith(sub_norm) and prog_norm != sub_norm:
                                for pid in pids:
                                    link(conn, sfid, pid, 75, "name_match", f"folder='{sub_path.name}' prefix of program='{prog_ids[pid]['name']}'", ts)
                    # 아직 연결이 없으면 부모 dot 폴더의 프로그램을 상속한다 (예: .rustup/toolchains -> Rustup)
                    # 단, .local/.config/.cache 같은 공용 컨테이너는 하위마다 주인이 다르므로 상속하지 않는다
                    has_link = conn.execute("SELECT 1 FROM folder_programs WHERE folder_id=? LIMIT 1", (sfid,)).fetchone()
                    if not has_link and top.name.lower() not in (".local", ".config", ".cache"):
                        parent_prog = conn.execute(
                            "SELECT program_id, confidence FROM folder_programs WHERE folder_id=?"
                            " ORDER BY confidence DESC LIMIT 1", (fid,)).fetchone()
                        if parent_prog:
                            link(conn, sfid, parent_prog["program_id"], 65, "parent_inherit",
                                 f"parent folder {top} (confidence={parent_prog['confidence']})", ts)
                    conn.commit()

    # 사라진 폴더 표시 (전제: 전체 스캔)
    all_paths = [r[0] for r in conn.execute("SELECT path FROM folders WHERE is_present=1")]
    for pth in all_paths:
        if pth.lower() not in seen_paths:
            conn.execute("UPDATE folders SET is_present=0 WHERE path=?", (pth,))
    # 사라진 폴더의 링크는 더 이상 현재 상태가 아니다 — 지우고 스냅샷에도 남기지 않는다
    conn.execute("DELETE FROM folder_programs WHERE folder_id IN (SELECT id FROM folders WHERE is_present=0)")
    conn.commit()

    # 스냅샷 이력 기록: 이번 스캔에 '설치돼 있던' 레지스트리 프로그램 + 폴더↔프로그램 연결 전체.
    # 다음 스캔에서 사라진 프로그램이 있으면 v_removed_programs / v_orphan_history 가 잡아낸다.
    conn.execute(
        "INSERT OR IGNORE INTO program_seen_runs(scan_run_id,program_id)"
        " SELECT ?, id FROM programs WHERE source IN ('registry_uninstall','vscode_extension') AND last_seen_at=?",
        (run_id, ts))
    conn.execute(
        "INSERT OR IGNORE INTO folder_seen_runs(scan_run_id,folder_id)"
        " SELECT ?, id FROM folders WHERE is_present=1 AND scan_run_id=?",
        (run_id, run_id))
    conn.execute(
        "INSERT OR IGNORE INTO folder_program_seen_runs(scan_run_id,folder_id,program_id,confidence,match_type)"
        " SELECT ?, fp.folder_id, fp.program_id, fp.confidence, fp.match_type FROM folder_programs fp"
        " JOIN folders f ON f.id=fp.folder_id WHERE f.is_present=1",
        (run_id,))
    conn.commit()

    # 삭제 후보 판정을 한 곳(orphan_candidates)에서 계산해 캐시한다 (UI/CLI 공용)
    try:
        import db_query as dq
        conn.execute("DELETE FROM folder_flags")
        for o in dq.orphan_candidates(conn):
            conn.execute(
                "INSERT INTO folder_flags(folder_id,orphan_tier,reasons_kr,updated_at) VALUES(?,?,?,?)",
                (o["folder_id"], o["tier"], " | ".join(o["reasons_kr"]), ts))
        conn.commit()
    except Exception as e:  # 판정 캐시는 스캔 본체를 실패시키지 않는다
        print(f"[flags] warning: {e}", flush=True)

    rebuild_fts(conn)
    fcount = conn.execute("SELECT count(*) FROM folders WHERE is_present=1").fetchone()[0]
    conn.execute("UPDATE scan_runs SET finished_at=?, folder_count=?, status='done' WHERE id=?", (now_iso(), fcount, run_id))
    conn.commit()

    linked = conn.execute("SELECT count(DISTINCT folder_id) FROM folder_programs").fetchone()[0]
    total = conn.execute("SELECT count(*) FROM folders WHERE is_present=1").fetchone()[0]
    print(f"[done] folders={total} linked={linked} unknown={total-linked} db={DB_PATH}")
    conn.close()


if __name__ == "__main__":
    main()
