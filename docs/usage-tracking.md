# 사용 추적 설계 (프로세스 → 파일/폴더)

목표: "오늘 어떤 프로그램이 어떤 파일을 썼는가"를 추적해, 폴더별 `last_used_at`을
얻고 삭제 후보 판정(orphan/stale)을 정확하게 만든다.

## 핵심 원칙: 원본 이벤트는 저장하지 않는다

파일 IO 이벤트는 초당 수백~수천 건이라 그대로 저장하면 DB가 순식간에 GB 단위가 된다.
대신 (프로그램, 폴더, 날짜) 단위로 **집계 UPSERT**만 한다:

```sql
CREATE TABLE IF NOT EXISTS program_folder_usage (
    program_id INTEGER NOT NULL REFERENCES programs(id),
    folder_id  INTEGER NOT NULL REFERENCES folders(id),
    day        TEXT NOT NULL,          -- YYYY-MM-DD
    first_seen_at TEXT NOT NULL,
    last_seen_at  TEXT NOT NULL,
    hits       INTEGER NOT NULL DEFAULT 1,
    PRIMARY KEY (program_id, folder_id, day)
);
-- INSERT ... ON CONFLICT(program_id, folder_id, day)
--   DO UPDATE SET last_seen_at=excluded.last_seen_at, hits=hits+1;
```

행 수 상한 ≈ 프로그램 수 × 관련 폴더 수 × 사용 일수 → 보통 수천~수만 행(수 MB).
`hits`는 행이 아니라 카운터 컬럼이므로 "중복 히팅"이 있어도 저장량이 늘지 않는다.
오래된 날짜 데이터는 일 단위 그대로 두거나 6개월 후 월 단위로 롤업한다.

파생 뷰:

```sql
CREATE VIEW IF NOT EXISTS v_folder_last_used AS
SELECT f.id AS folder_id, f.path,
       max(u.last_seen_at) AS last_used_at,
       sum(u.hits)         AS total_hits,
       count(DISTINCT u.day) AS used_days
FROM folders f LEFT JOIN program_folder_usage u ON u.folder_id = f.id
GROUP BY f.id;
```

## 커널 레벨 소스 비교

| 방식 | 프로세스 귀속 | 추가 드라이버 | 설치 비용 | 정확도 | 유지보수 |
|---|---|---|---|---|---|
| **ETW `Microsoft-Windows-Kernel-File`** | O (PID/키) | 불필요 (내장) | 관리자 필요, 컨슈머 직접 구현 | 높음 | 중 |
| **Sysmon** (Sysinternals) | O (Image) | SysmonDrv 포함 | 관리자, 설정 XML | 높음 (Create/Delete/Write 위주) | 낮음 |
| 자체 minifilter 드라이버 | O | 직접 제작 | 서명/테스트서명, BSOD 리스크 | 최고 | 매우 높음 |
| USN Journal | X (변경만) | 불필요 | 관리자(볼륨 핸들) | 변경 사실은 완전 | 낮음 |
| 파일 감사(SACL) | O | 불필요 | 관리자, auditpol+SACL | 높음 | 높음(로그 폭증) |
| psutil 폴링(open_files) | O | 불필요 | 없음 | 낮음 (짧은 IO 누락) | 낮음 |

결론: 자체 드라이버는 지양한다. 이미 검증된 커널 소스(ETW 또는 Sysmon)를 쓰고,
소비·집계만 우리 코드로 한다.

## 권장 단계

1. **1단계 (관리자 불필요)**: `scan.py --sample-usage`처럼 몇 분 간격으로
   `psutil.Process.open_files()`를 샘플링해 위 테이블에 집계. 긴 세션을 가진 앱은
   대부분 잡히고 비용은 거의 0이다.
2. **2단계 (관리자 1회 허용)**: ETW Kernel-File 실시간 세션 또는 Sysmon 최소 설정
   (`FileCreate`/`FileDelete` + `ProcessCreate`, `C:\Users\<user>\*` 경로만 include,
   제외 목록: 자체 DB 경로, 브라우저 캐시 등). 컬렉터는 배치(N초)로 flush.
3. **3단계**: `last_used_at`을 orphan 판정에 반영.
   - 180일 미사용 + 프로그램 없음 → `orphan_high` 승격
   - 최근 7일 사용 → 무조건 `keep` (정리 후보에서 제외)

## 최소 리소스 설정

- 수집은 대상 루트(`%USERPROFILE%`) 아래 이벤트만, 민감 경로(`.ssh`, `.azure` 등)는 필터 제외
- 이벤트 버퍼는 작게, 집계는 메모리 dict → N초마다 한 번만 SQLite flush (WAL 모드)
- 컬렉터 자기 자신의 IO는 무시
- 프라이버시: 전체 파일명 대신 폴더 단위로 집계하고 로컬에만 저장한다
