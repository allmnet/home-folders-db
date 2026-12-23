# -*- coding: utf-8 -*-
"""삭제 후보(orphan) 판정 규칙 회귀 테스트.

지금까지 실제 DB에서 잡았던 버그들이 다시 생기지 않도록 고정한다:
  - 사용 중(in_use_now) 폴더는 후보에서 제외
  - 컨테이너 폴더(Microsoft 등)는 제외
  - 폴더 안에 exe가 남아 있는 포터블 앱은 제외
  - 캐시성 프로그램은 현재 상태 추정으로 올리지 않음
  - 스냅샷으로 삭제가 확정된 프로그램의 폴더만 orphan_high
  - 삭제된 프로그램은 removed_programs 에 나타남

실행: python -m unittest discover -s tests -v
"""
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO))
import db_query as dq  # noqa: E402

SCHEMA = (REPO / "schema.sql").read_text(encoding="utf-8")
OLD = "2025-01-01T00:00:00+09:00"     # 90일 이전
NOW = "2026-01-02T00:00:00+09:00"     # 최근


class OrphanRulesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.tmp_path = Path(self.tmp.name)
        self.conn = sqlite3.connect(self.tmp_path / "t.db")
        self.conn.row_factory = sqlite3.Row
        c = self.conn
        c.executescript(SCHEMA)

        # 스캔 2회: run1(과거) -> run2(최신)
        for rid in (1, 2):
            c.execute("INSERT INTO scan_runs(id,started_at,finished_at,status) VALUES(?,?,?, 'done')",
                      (rid, f"2026-01-0{rid}T00:00:00+09:00", f"2026-01-0{rid}T00:10:00+09:00"))

        # 프로그램: 1=설치 유지, 2=고스트(curated), 3=삭제됨(reg), 4=포터블(exe 존재), 5=캐시 도구, 6=사용중
        for pid, name, src in [(1, "AliveApp", "registry_uninstall"), (2, "GhostApp", "curated"),
                               (3, "GoneApp", "registry_uninstall"), (4, "PortableApp", "curated"),
                               (5, "GhostCache", "curated"), (6, "InUseGhost", "curated")]:
            c.execute("INSERT INTO programs(id,name,source,install_location,first_seen_at,last_seen_at)"
                      " VALUES(?,?,?,'',?,?)", (pid, name, src, NOW, NOW))
        # run1 스냅샷: AliveApp + GoneApp, run2: AliveApp 만 (GoneApp 삭제됨)
        for rid, pid in [(1, 1), (1, 3), (2, 1)]:
            c.execute("INSERT INTO program_seen_runs VALUES(?,?)", (rid, pid))

        def folder(fid, name, root="appdata_local", size=500 * 1024 * 1024, newest=OLD, kind="program_data",
                   in_use=0, path_suffix=None):
            path = f"C:\\Users\\test\\AppData\\Local\\{path_suffix or name}"
            c.execute("INSERT INTO folders(id,path,name,parent_path,root_type,size_bytes,file_count,newest_mtime,"
                      "is_present,in_use_now,folder_kind,cleanup_action,first_seen_at,last_seen_at,scan_run_id)"
                      " VALUES(?,?,?,'C:\\Users\\test\\AppData\\Local',?,?,10,?,1,?,?,'review',?,?,2)",
                      (fid, path, name, root, size, newest, in_use, kind, NOW, NOW))
            return path

        def link(fid, pid):
            c.execute("INSERT INTO folder_programs(folder_id,program_id,confidence,match_type,evidence,created_at)"
                      " VALUES(?,?,75,'curated','test',?)", (fid, pid, NOW))

        folder(10, "GhostOrphan")                 # 현재상태 추정 후보
        link(10, 2)
        folder(11, "InUseApp", in_use=1)           # 사용 중 -> 제외
        link(11, 6)
        folder(12, "Microsoft")                    # 컨테이너 -> 제외
        link(12, 2)
        folder(13, "GoneFolder", newest=NOW)       # 스냅샷 확정 -> orphan_high
        link(13, 3)
        c.execute("INSERT INTO folder_program_seen_runs VALUES(1,13,3,75,'curated')")
        exe_path = self.tmp_path / "portable.exe"
        exe_path.write_bytes(b"x")
        folder(14, "PortableApp")                  # exe 존재 -> 제외
        link(14, 4)
        c.execute("INSERT INTO executables(folder_id,path,name) VALUES(14,?, 'portable.exe')", (str(exe_path),))
        folder(15, "CacheApp")                    # 캐시성 -> 현재상태 추정 제외
        link(15, 5)
        c.commit()

    def tearDown(self):
        self.conn.close()
        self.tmp.cleanup()

    def test_orphan_tiers_and_guards(self):
        res = dq.orphan_candidates(self.conn)
        by_name = {o["name"]: o for o in res}
        self.assertEqual(by_name["GhostOrphan"]["tier"], "orphan_review", "현재상태 추정은 review까지만")
        self.assertEqual(by_name["GoneFolder"]["tier"], "orphan_high", "스냅샷 확정은 high")
        for excluded in ("InUseApp", "Microsoft", "PortableApp", "CacheApp"):
            self.assertNotIn(excluded, by_name, f"{excluded} 는 후보가 아니어야 한다")

    def test_removed_programs(self):
        removed = {r["name"] for r in dq.removed_programs(self.conn)}
        self.assertIn("GoneApp", removed)
        self.assertNotIn("AliveApp", removed)


def _find_home_db():
    env = os.environ.get("HOME_DB")
    if env:
        return Path(env)
    for rel in ("native/db/build/Release/home-db.exe", "native/db/build/home-db.exe"):
        p = REPO / rel
        if p.exists():
            return p
    return None


@unittest.skipUnless(_find_home_db() is not None, "home-db.exe not built (set HOME_DB)")
class OrphanParityTest(unittest.TestCase):
    """C++ home-db 의 orphan 판정이 Python db_query 와 같은지 고정한다."""

    def test_cpp_orphans_match_python(self):
        fixture = OrphanRulesTest(methodName="test_orphan_tiers_and_guards")
        fixture.setUp()
        try:
            expected = {o["name"]: o["tier"] for o in dq.orphan_candidates(fixture.conn)}
            fixture.conn.commit()
            db_path = fixture.tmp_path / "t.db"
            exe = _find_home_db()
            proc = subprocess.run(
                [str(exe), "query", "orphans", "--db", str(db_path)],
                capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rows = json.loads(proc.stdout)
            actual = {r["name"]: r["tier"] for r in rows}
            self.assertEqual(actual, expected)
        finally:
            fixture.tearDown()


if __name__ == "__main__":
    unittest.main()
