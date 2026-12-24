-- Home / AppData 폴더 ↔ 프로그램 연결 데이터베이스 (SQLite)
-- 설계 원칙:
--  1) 폴더와 프로그램은 1:N (한 프로그램이 여러 폴더를 만들고, 한 폴더를 여러 프로그램이 공유함)
--  2) 모든 연결(link)에는 근거(evidence)와 신뢰도(confidence)가 붙는다. 근거 없는 연결은 금지.
--  3) 수집(scan)은 멱등하다: 폴더/프로그램은 path·name 기준으로 upsert되고, 사라진 폴더는 is_present=0.
--  4) 사람이/AI가 큐레이션한 지식(known_mappings, folder_notes)은 재수집해도 지워지지 않는다.
--  5) 삭제 executable 은 이 DB에 없다. cleanup_action 은 조언일 뿐, 실제 삭제는 사람이 한다.

PRAGMA journal_mode = WAL;
PRAGMA foreign_keys = ON;

-- ---------------------------------------------------------------- 수집 실행
CREATE TABLE IF NOT EXISTS scan_runs (
    id            INTEGER PRIMARY KEY,
    started_at    TEXT NOT NULL,
    finished_at   TEXT,
    host          TEXT,
    user_profile  TEXT,
    roots_json    TEXT,          -- 스캔한 루트 목록
    folder_count  INTEGER,
    status        TEXT NOT NULL DEFAULT 'running'   -- running | done | failed
);

-- ---------------------------------------------------------------- 프로그램
-- 출처(source): registry_uninstall | exe_version | process_path | curated | known_mapping
CREATE TABLE IF NOT EXISTS programs (
    id              INTEGER PRIMARY KEY,
    name            TEXT NOT NULL,
    publisher       TEXT,
    version         TEXT NOT NULL DEFAULT '',
    install_location TEXT NOT NULL DEFAULT '',
    uninstall_string TEXT,
    display_icon    TEXT,
    source          TEXT NOT NULL DEFAULT 'registry_uninstall',
    first_seen_at   TEXT NOT NULL,
    last_seen_at    TEXT NOT NULL,
    UNIQUE (name, version, install_location)
);

-- ---------------------------------------------------------------- 폴더
-- root_type: home | appdata_local | appdata_roaming | appdata_locallow
-- cleanup_action: keep | review | cache_candidate | stale_candidate | do_not_delete
CREATE TABLE IF NOT EXISTS folders (
    id              INTEGER PRIMARY KEY,
    path            TEXT NOT NULL UNIQUE COLLATE NOCASE,      -- 정규화된 절대경로 (소문자 아님, 표기는 보존)
    name            TEXT NOT NULL,             -- 폴더명 (basename)
    parent_path     TEXT,
    root_type       TEXT NOT NULL,
    size_bytes      INTEGER NOT NULL DEFAULT 0,
    file_count      INTEGER NOT NULL DEFAULT 0,
    dir_count       INTEGER NOT NULL DEFAULT 0,
    newest_mtime    TEXT,
    oldest_mtime    TEXT,
    sample_files    TEXT,                      -- JSON 배열: 깊이<=2 파일명 샘플 (AI 판별용)
    top_extensions  TEXT,                      -- JSON 객체: 확장자별 파일수 상위
    is_present      INTEGER NOT NULL DEFAULT 1,
    is_reparse      INTEGER NOT NULL DEFAULT 0,
    in_use_now      INTEGER NOT NULL DEFAULT 0,   -- 스캔 시점에 프로세스가 이 폴더의 파일을 열고 있었음
    in_use_by       TEXT,                          -- 그 프로세스 이름들 (쉼표 구분)
    folder_kind     TEXT,                      -- program_data|cache|user_data|dev_tool|config|temp|unknown
    cleanup_action  TEXT NOT NULL DEFAULT 'review',
    first_seen_at   TEXT NOT NULL,
    last_seen_at    TEXT NOT NULL,
    scan_run_id     INTEGER REFERENCES scan_runs(id)
);
CREATE INDEX IF NOT EXISTS idx_folders_root ON folders(root_type, is_present);
CREATE INDEX IF NOT EXISTS idx_folders_size ON folders(size_bytes DESC);

-- 폴더 안에서 발견한 실행파일 (버전정보 포함) — 폴더 정체 판별의 핵심 증거
CREATE TABLE IF NOT EXISTS executables (
    id              INTEGER PRIMARY KEY,
    folder_id       INTEGER NOT NULL REFERENCES folders(id) ON DELETE CASCADE,
    path            TEXT NOT NULL UNIQUE,
    name            TEXT,
    product_name    TEXT,
    company_name    TEXT,
    file_description TEXT,
    file_version    TEXT,
    UNIQUE (path)
);
CREATE INDEX IF NOT EXISTS idx_executables_folder ON executables(folder_id);

-- ---------------------------------------------------------------- 폴더↔프로그램 연결
-- match_type: install_path | exe_version | process_path | name_match | curated | registry_icon
-- confidence: 0~100 (evidence 가 있어야 70 이상)
CREATE TABLE IF NOT EXISTS folder_programs (
    folder_id   INTEGER NOT NULL REFERENCES folders(id) ON DELETE CASCADE,
    program_id  INTEGER NOT NULL REFERENCES programs(id) ON DELETE CASCADE,
    confidence  INTEGER NOT NULL,
    match_type  TEXT NOT NULL,
    evidence    TEXT,          -- "InstallLocation=C:\...\GitHubDesktop", "exe=C:\...\Discord.exe (ProductName=Discord)"
    created_at  TEXT NOT NULL,
    PRIMARY KEY (folder_id, program_id, match_type)
);
CREATE INDEX IF NOT EXISTS idx_fp_folder ON folder_programs(folder_id, confidence DESC);
CREATE INDEX IF NOT EXISTS idx_fp_program ON folder_programs(program_id);

-- ---------------------------------------------------------------- 큐레이션 지식 (사람/AI가 채움)
-- pattern: folder path 에 대한 부분일치(소문자 비교) 또는 '<root_type>:<name>' 정확일치
-- 예) 'appdata_local:google' , 'home:.vscode' , 'appdata_local\microsoft\winword'
CREATE TABLE IF NOT EXISTS known_mappings (
    id              INTEGER PRIMARY KEY,
    pattern         TEXT NOT NULL UNIQUE,
    program_name    TEXT NOT NULL,
    publisher       TEXT,
    folder_kind     TEXT,
    cleanup_action  TEXT,
    note_kr         TEXT,      -- 한국어 설명: 이 폴더가 무엇이고 지워도 되는지
    source          TEXT NOT NULL DEFAULT 'ai_curated',  -- ai_curated | human | tistory
    created_at      TEXT NOT NULL,
    updated_at      TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS folder_notes (
    id          INTEGER PRIMARY KEY,
    folder_id   INTEGER NOT NULL REFERENCES folders(id) ON DELETE CASCADE,
    note        TEXT NOT NULL,
    source      TEXT NOT NULL DEFAULT 'ai',   -- ai | human | tistory | scan
    created_at  TEXT NOT NULL
);

-- ---------------------------------------------------------------- 스캔 스냅샷 이력 (프로그램 삭제 감지용)
-- 원리: 매 전체 스캔마다 '현재 설치된 레지스트리 프로그램'과 '폴더↔프로그램 연결'을 스냅샷으로 남긴다.
-- 프로그램을 지우고 재스캔하면, 이전 스냅샷에만 있던 프로그램 = 제거된 프로그램,
-- 그리고 그 프로그램과 연결돼 있던 폴더 = 삭제 후보(orphan)로 판정한다.
CREATE TABLE IF NOT EXISTS program_seen_runs (
    scan_run_id INTEGER NOT NULL REFERENCES scan_runs(id),
    program_id  INTEGER NOT NULL REFERENCES programs(id),
    PRIMARY KEY (scan_run_id, program_id)
);
CREATE TABLE IF NOT EXISTS folder_program_seen_runs (
    scan_run_id INTEGER NOT NULL REFERENCES scan_runs(id),
    folder_id   INTEGER NOT NULL REFERENCES folders(id),
    program_id  INTEGER NOT NULL REFERENCES programs(id),
    confidence  INTEGER,
    match_type  TEXT,
    PRIMARY KEY (scan_run_id, folder_id, program_id, match_type)
);
-- 폴더 존재 스냅샷: '마지막으로 본 스캔'과 '처음 없어진 스캔' 사이 구간으로 삭제 시점을 특정한다
CREATE TABLE IF NOT EXISTS folder_seen_runs (
    scan_run_id INTEGER NOT NULL REFERENCES scan_runs(id),
    folder_id   INTEGER NOT NULL REFERENCES folders(id),
    PRIMARY KEY (scan_run_id, folder_id)
);

-- ---------------------------------------------------------------- 사용 관찰 (옵션)
-- 기본: (프로그램, 폴더) 쌍당 한 행, 최초 관찰 시점만 저장한다 (ON CONFLICT DO NOTHING).
-- `home-db scan --usage-detail` 옵션을 켜면 같은 행의 last_seen_at 과 hits(관측 횟수)를 갱신한다.
CREATE TABLE IF NOT EXISTS program_folder_usage (
    program_id    INTEGER NOT NULL REFERENCES programs(id),
    folder_id     INTEGER NOT NULL REFERENCES folders(id),
    first_seen_at TEXT NOT NULL,
    last_seen_at  TEXT,                       -- --usage-detail 로만 채워짐
    hits          INTEGER NOT NULL DEFAULT 0, -- --usage-detail 로만 증가
    PRIMARY KEY (program_id, folder_id)
);
CREATE INDEX IF NOT EXISTS idx_program_folder_usage_folder ON program_folder_usage(folder_id);

-- ---------------------------------------------------------------- 개별 파일 추적 (opt-in)
-- 기본은 폴더 단위 집계만 저장한다. `track_files=1` (UI 토글)일 때만
-- 추적 subtree(기본: %LOCALAPPDATA%\copilot) 아래의 개별 파일과 사용 기록을 저장한다.
CREATE TABLE IF NOT EXISTS files (
    id            INTEGER PRIMARY KEY,
    folder_id     INTEGER NOT NULL REFERENCES folders(id) ON DELETE CASCADE,
    path          TEXT NOT NULL UNIQUE COLLATE NOCASE,
    name          TEXT NOT NULL,
    size_bytes    INTEGER NOT NULL DEFAULT 0,
    mtime         TEXT,
    is_present    INTEGER NOT NULL DEFAULT 1,
    first_seen_at TEXT NOT NULL,
    last_seen_at  TEXT NOT NULL,
    scan_run_id   INTEGER
);
CREATE INDEX IF NOT EXISTS idx_files_folder ON files(folder_id, is_present);

CREATE TABLE IF NOT EXISTS program_file_usage (
    program_id    INTEGER NOT NULL REFERENCES programs(id) ON DELETE CASCADE,
    file_id       INTEGER NOT NULL REFERENCES files(id) ON DELETE CASCADE,
    first_seen_at TEXT NOT NULL,
    last_seen_at  TEXT,
    hits          INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (program_id, file_id)
);
CREATE INDEX IF NOT EXISTS idx_program_file_usage_file ON program_file_usage(file_id);

-- 오래된 파일 스냅샷: Query 시점에 계산한 결과를 저장해 둔다 (files 인벤토리 위에서 계산)
CREATE TABLE IF NOT EXISTS old_file_snapshots (
    id             INTEGER PRIMARY KEY,
    created_at     TEXT NOT NULL,
    criteria_days  INTEGER NOT NULL,
    criteria_min_mb INTEGER NOT NULL DEFAULT 0,
    total_count    INTEGER NOT NULL,
    total_bytes    INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS old_file_snapshot_items (
    snapshot_id      INTEGER NOT NULL REFERENCES old_file_snapshots(id) ON DELETE CASCADE,
    file_id          INTEGER,
    path             TEXT NOT NULL,
    size_bytes       INTEGER NOT NULL DEFAULT 0,
    mtime            TEXT,
    last_activity_at TEXT,
    has_observation  INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (snapshot_id, file_id)
);
CREATE INDEX IF NOT EXISTS idx_old_snap_items_snapshot ON old_file_snapshot_items(snapshot_id);

-- 스캔 시 계산한 삭제 후보 판정 캐시 (UI/CLI가 같은 결과를 조회하도록)
CREATE TABLE IF NOT EXISTS folder_flags (
    folder_id   INTEGER PRIMARY KEY REFERENCES folders(id) ON DELETE CASCADE,
    orphan_tier TEXT,              -- orphan_high | orphan_review
    reasons_kr  TEXT,
    updated_at  TEXT NOT NULL
);

-- 수집기가 요청한 후속 작업 (예: 이벤트 버퍼 오버플로 -> 재스캔 필요)
CREATE TABLE IF NOT EXISTS scan_requests (
    id           INTEGER PRIMARY KEY,
    kind         TEXT NOT NULL,     -- events_lost | rescan | ...
    requested_at TEXT NOT NULL,
    note         TEXT
);

-- ---------------------------------------------------------------- Tistory 연결
-- 한 행 = 이 DB 의 한 엔트리를 Tistory 글 하나로 발행한 기록
-- mode: index(전체 지도 글 1개) | folder(폴더별 글) | program(프로그램별 글)
CREATE TABLE IF NOT EXISTS tistory_posts (
    id           INTEGER PRIMARY KEY,
    mode         TEXT NOT NULL,
    folder_id    INTEGER REFERENCES folders(id),
    program_id   INTEGER REFERENCES programs(id),
    blog_url     TEXT NOT NULL,
    post_id      TEXT UNIQUE,       -- Tistory 글 번호
    title        TEXT NOT NULL,
    slogan       TEXT,
    visibility   TEXT NOT NULL DEFAULT 'private',  -- private|public|protected
    url          TEXT,
    published_at TEXT
);

-- ---------------------------------------------------------------- 검색 (FTS5)
CREATE VIRTUAL TABLE IF NOT EXISTS folder_search USING fts5(
    folder_name, path, program_name, publisher, note_kr,
    content = ''
);

-- ---------------------------------------------------------------- 뷰
DROP VIEW IF EXISTS v_folder_detail;
DROP VIEW IF EXISTS v_unknown_folders;
DROP VIEW IF EXISTS v_largest_folders;
DROP VIEW IF EXISTS v_stale_candidates;
DROP VIEW IF EXISTS v_removed_programs;
DROP VIEW IF EXISTS v_orphan_history;
DROP VIEW IF EXISTS v_folder_last_used;
CREATE VIEW IF NOT EXISTS v_folder_detail AS
SELECT f.id AS folder_id, f.path, f.name, f.root_type, f.size_bytes,
       f.file_count, f.newest_mtime, f.folder_kind, f.cleanup_action,
       f.in_use_now, f.in_use_by,
       (SELECT p.name FROM folder_programs fp JOIN programs p ON p.id=fp.program_id
         WHERE fp.folder_id=f.id ORDER BY fp.confidence DESC LIMIT 1) AS best_program,
       (SELECT fp.confidence FROM folder_programs fp
         WHERE fp.folder_id=f.id ORDER BY fp.confidence DESC LIMIT 1) AS best_confidence,
       (SELECT count(*) FROM executables e WHERE e.folder_id=f.id) AS exe_count
FROM folders f
WHERE f.is_present=1;

-- '정체를 조사해야 할' 폴더 = AppData 폴더 또는 Home의 dotfolder인데 프로그램 연결이 약한 경우.
-- Home의 일반 폴더(사용자 프로젝트/문서)는 주인이 사용자 본인이므로 여기서 제외한다.
CREATE VIEW IF NOT EXISTS v_unknown_folders AS
SELECT * FROM v_folder_detail
WHERE (best_program IS NULL OR best_confidence < 60)
  AND (root_type LIKE 'appdata%' OR name LIKE '.%');

CREATE VIEW IF NOT EXISTS v_largest_folders AS
SELECT * FROM v_folder_detail ORDER BY size_bytes DESC;

-- 오래됐고(180일) 크고(>=50MB), 설치된 프로그램과 연결되지 않은 폴더 = 정리 후보
CREATE VIEW IF NOT EXISTS v_stale_candidates AS
SELECT * FROM v_folder_detail
WHERE newest_mtime IS NOT NULL
  AND date(newest_mtime) < date('now','-180 days')
  AND size_bytes >= 50*1024*1024
  AND (best_program IS NULL OR best_confidence < 60);

-- 폴더별 사용 관찰 요약 (last_used_at 은 --usage-detail 로 기록된 경우만 값이 있다)
CREATE VIEW IF NOT EXISTS v_folder_last_used AS
SELECT f.id AS folder_id, f.path,
       max(u.last_seen_at)  AS last_used_at,
       min(u.first_seen_at) AS first_used_at,
       sum(u.hits)          AS hits
FROM folders f LEFT JOIN program_folder_usage u ON u.folder_id = f.id
GROUP BY f.id;

-- 이전 스냅샷에는 있었지만 최신 스캔에서 사라진 프로그램 = 사용자가 삭제한 프로그램
CREATE VIEW IF NOT EXISTS v_removed_programs AS
SELECT p.id, p.name, p.publisher, p.version, p.install_location,
       (SELECT max(sr.started_at) FROM program_seen_runs psr
         JOIN scan_runs sr ON sr.id = psr.scan_run_id
         WHERE psr.program_id = p.id) AS last_seen_run_at
FROM programs p
WHERE EXISTS (SELECT 1 FROM program_seen_runs psr WHERE psr.program_id = p.id)
  AND p.id NOT IN (SELECT program_id FROM program_seen_runs
                    WHERE scan_run_id = (SELECT max(id) FROM scan_runs WHERE status='done'));

-- 제거된 프로그램과 연결돼 있었고 아직 남아 있는 폴더 = orphan (삭제 후보의 핵심 신호)
CREATE VIEW IF NOT EXISTS v_orphan_history AS
SELECT DISTINCT f.id AS folder_id, f.path, f.name, f.root_type, f.size_bytes,
       f.newest_mtime, f.folder_kind, f.cleanup_action, p.name AS removed_program
FROM folder_program_seen_runs fpsr
JOIN folders f ON f.id = fpsr.folder_id
JOIN programs p ON p.id = fpsr.program_id
WHERE f.is_present = 1
  AND fpsr.scan_run_id < (SELECT max(id) FROM scan_runs WHERE status='done')
  -- 큐레이션/exe 출신 프로그램 행은 애초에 스냅샷 대상이 아니므로, 레지스트리로 확인된 이력이 있는 프로그램만 본다
  AND EXISTS (SELECT 1 FROM program_seen_runs psr0
               WHERE psr0.program_id = p.id
                 AND psr0.scan_run_id < (SELECT max(id) FROM scan_runs WHERE status='done'))
  AND p.id NOT IN (SELECT program_id FROM program_seen_runs
                    WHERE scan_run_id = (SELECT max(id) FROM scan_runs WHERE status='done'));
