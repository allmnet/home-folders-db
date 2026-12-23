# 사용 추적 설계 (프로세스 → 파일/폴더)

목표: "오늘 어떤 프로그램이 어떤 파일을 썼는가"를 추적해, 폴더별 `last_used_at`을
얻고 삭제 후보 판정(orphan/stale)을 정확하게 만든다.

## 핵심 원칙: 원본 이벤트는 저장하지 않고, 쌍당 한 행만 둔다

파일 IO 이벤트는 초당 수백~수천 건이라 그대로 저장하면 DB가 순식간에 GB 단위가 된다.
대신 (프로그램, 폴더) 쌍당 **딱 한 행**만 두고 UPSERT 한다. 기본 저장은
**최초 관찰 시점 1회**이고, `--usage-detail` 옵션을 켤 때만 같은 행의
마지막 사용 시각과 HIT 수를 갱신한다:

```sql
CREATE TABLE IF NOT EXISTS program_folder_usage (
    program_id    INTEGER NOT NULL REFERENCES programs(id),
    folder_id     INTEGER NOT NULL REFERENCES folders(id),
    first_seen_at TEXT NOT NULL,            -- 최초 관찰 시점 (항상)
    last_seen_at  TEXT,                    -- --usage-detail 일 때만
    hits          INTEGER NOT NULL DEFAULT 0, -- --usage-detail 일 때만 증가
    PRIMARY KEY (program_id, folder_id)
);

-- 기본 (scan.py):           ON CONFLICT(program_id, folder_id) DO NOTHING;
-- 옵션 (--usage-detail):     ON CONFLICT(program_id, folder_id)
--   DO UPDATE SET last_seen_at=excluded.last_seen_at, hits=hits+1;
```

행 수 상한 = 프로그램 수 × 관련 폴더 수 → 보통 수천 행(수백 KB~수 MB).
반복 이벤트는 행을 늘리지 않는다.

**왜 옵션인가**: 대부분의 목적은 "지워도 되는가"의 불리언 판정이라
(프로그램 설치 여부 + 지금 사용 중 여부) 최초 관찰만으로 충분하다.
"마지막 사용 시각 / 몇 번 썼나" 같은 이력이 필요할 때만 `--usage-detail`을 쓴다.

조회:

```powershell
python query.py usage                      # 기본: 최초 관찰
python query.py usage --sort last           # 마지막 사용 시각 순
python query.py usage --sort hits           # HIT 많은 순
python query.py usage --program Python
```

파생 뷰 (`v_folder_last_used`): 폴더별 `first_used_at`, `last_used_at`, `hits` 요약.

## 커널 레벨 소스 비교

| 방식 | 프로세스 귀속 | 추가 드라이버 | 설치 비용 | 정확도 | 유지보수 |
|---|---|---|---|---|---|
| **ETW `Microsoft-Windows-Kernel-File`** | O (PID/키) | 불필요 (내장) | 관리자 필요, 컨슈머 직접 구현 | 높음 | 중 |
| **Sysmon** (Sysinternals) | O (Image) | SysmonDrv 포함 | 관리자, 설정 XML | 높음 (Create/Delete/Write 위주) | 낮음 |
| 자체 minifilter 드라이버 | O | 직접 제작 | 서명/테스트서명, BSOD 리스크 | 최고 | 매우 높음 |
| USN Journal | X (변경만) | 불필요 | 관리자(볼륨 핸들) | 변경 사실은 완전 | 낮음 |
| 파일 감사(SACL) | O | 불필요 | 관리자, auditpol+SACL | 높음 | 높음(로그 폭증) |
| psutil 폴링(open_files) | O | 불필요 | 없음 | 낮음 (짧은 IO 누락) | 낮음 |

결론: 자체 드라이버는 지양한다. 커널 소스가 꼭 필요하다면 이미 검증된
ETW 또는 Sysmon을 쓰고 소비·집계만 우리 코드로 한다. 다만 정리 판정 목적에는
아래의 경량 전용 프로그램으로 충분하다.

## Sysmon 없이: 경량 전용 프로그램 (권장 기본안)

목적이 "폴더별 마지막 사용 시각"이라면 커널 드라이버까지 갈 필요가 없다.
`home-usage`라는 작은 상주 프로그램(관리자 불필요)을 만든다:

1. **변경 감지 (이벤트 구동, 유휴 시 CPU ~0)**
   `ReadDirectoryChangesW`(watchdog 라이브러리)로 `%USERPROFILE%` 하위 변경 이벤트만 받는다.
   폴링이 아니라 커널이 알려주는 방식이라 거의 비용이 없고, 민감 경로·자체 DB 경로는 제외.
2. **귀속 (변경이 있을 때만)**
   이벤트가 온 폴더 근처에서 `psutil.Process.open_files()`로 열린 핸들을 조회해
   어떤 프로세스가 그 폴더를 쥐고 있는지 확인한다 (수 초 내 캐시 사용).
3. **저장**
   메모리 dict에 모아 N초마다 `program_folder_usage` UPSERT (쌍당 한 행, first/last만).
4. **보강 (공짜)**
   Prefetch/Amcache/최근 실행 목록에서 "최근 실행된 프로그램"만 추가로 기록.

한계: 아주 짧게 열고 닫는 IO는 놓칠 수 있다. 정리 판정에는 충분하고,
정확도가 부족하면 그때 USN Journal(변경 기록, 관리자 필요)로 보완한다.

## 읽기 추적 (구현됨): ETW Kernel-File

읽기는 `ReadDirectoryChangesW`로 잡히지 않으므로 OS 내장 ETW 제공자
`Microsoft-Windows-Kernel-File` (`{EDD08927-9CC4-4E65-B970-C2560FB5C289}`)를
실시간 세션으로 소비한다. 드라이버 설치는 없다.

- **시스템 로거 세션 필수**: 커널 프로바이더는 `EVENT_TRACE_SYSTEM_LOGGER_MODE` +
  고유 `Wnode.Guid` 를 가진 세션에서만 이벤트를 준다. 일반 real-time 세션은
  `EnableTraceEx2` 가 성공해도 이벤트가 0건이다. 세션 이름은 `home-usage-<pid>`,
  시작 시 이전 실행이 남긴 `home-usage-*` 세션을 정리한다(시스템 로거 다중화 한도 8개).
- **키워드는 `CREATE(0x80)|READ(0x100)`**: `FILEIO(0x20)` 까지 켜면 초당 수만 건의
  정리/정보조회 이벤트가 밀려 대부분 유실된다. Read(15) 이벤트에는 파일명이 없고
  `FileObject` 만 있으므로, Create(12) 이벤트의 `FileObject→FileName` 을 64K LRU 캐시에
  기억했다가 Read 에서 경로를 되찾는다. `TdhGetEventInformation` 첫 호출은
  `ERROR_INSUFFICIENT_BUFFER` 를 반환하므로 함께 허용해야 한다.
- 관리자 권한(또는 LocalSystem 서비스)으로만 세션 시작이 가능하고, 실패하면
  로그를 남기고 변경 이벤트만으로 계속 동작한다 (`--no-etw` 로 끌 수 있다).
- 이벤트의 `FileName` 은 NT 디바이스 경로(`\Device\HarddiskVolumeN\...`)이므로
  `QueryDosDevice` 매핑으로 DOS 경로로 변환한 뒤 루트 접두 필터를 적용한다.
  (`QueryDosDeviceW` 반환 길이는 NUL 을 포함하므로 `wcslen` 으로 잘라야 한다.)
- 콜백 스레드는 (프로세스명, 파일) 쌍을 큐에 넣기만 하고, 실제 폴더 귀속과
  기록은 메인 루프의 배치 flush 에서 한다 (쌍당 한 행 UPSERT 유지).
- 같은 `FileObject` 값은 파일을 닫으면 커널이 재사용한다. 범위 밖/예외 경로의
  Create 이벤트가 오면 기존 매핑을 무효화해, 다른 파일의 읽기를 엉뚱한 경로로
  귀속하지 않는다.
- 이벤트 처리 시점에 이미 종료된 프로세스는 이름 조회가 실패해 `pid-<번호>` 가 되지만,
  이런 이름과 자기 도구(`home-db`, `home-usage`, `home-cleanup-ui`)·보안/인덱서·
  시스템 작업 프로세스의 읽기는 "사용자가 그 폴더를 썼다"는 뜻이 아니므로
  사용 기록에서 제외한다.

| 방식 | 관리자 | 드라이버 | 구현 난이도 | 유휴 비용 | 정확도 |
|---|---|---|---|---|---|
| **home-usage (RDCW + 핸들 조회)** | 불필요 | 불필요 | 낮음 | ~0 | 중상 |
| USN Journal 폴링 | 필요 | 불필요 | 낮음 | ~0 | 변경은 완전, 귀속 없음 |
| ETW Kernel-File 직접 소비 | 필요 | 불필요 | 높음 | 낮음 | 높음 |
| Sysmon | 필요 | 포함 | 낮음(설정만) | 낮음~중 | 높음 |

## 권장 단계

1. **1단계 (이미 구현됨, 관리자 불필요)**: 스캔 시점에 열린 핸들 스냅샷
   (`psutil.open_files`)으로 폴더별 `in_use_now`/`in_use_by`를 기록하고,
   사용 중인 폴더는 프로그램별로 `program_folder_usage`에 관찰을 남긴다.
   `in_use_now=1` 폴더는 삭제 후보에서 자동 제외된다.
2. **2단계 (옵션)**: `scan.py --usage-detail`로 마지막 사용 시각·HIT 수까지 기록.
   상주 수집기가 필요하면 `home-usage`(RDCW + 핸들 조회)를 추가한다.
3. **3단계 (필요 시)**: ETW Kernel-File 또는 Sysmon으로 정밀 이벤트 수집.
   - 프로그램 없음 + 미사용(180일) → `orphan_high` 승격
   - 최근 사용 → 무조건 `keep`

## 여러 루트(드라이브 단위) 감시

`--root` 는 반복 지정할 수 있다 (예: `--root %USERPROFILE% --root D:\`).
수집기는 루트마다 `ReadDirectoryChangesW` 핸들을 하나 두고 `WaitForMultipleObjects` 로
모두 기다리므로, 루트가 늘어도 유휴 CPU 는 여전히 0 이다.

주의:
- 이벤트가 많은 루트(C:\ 전체 등)는 `--exclude` 로 Windows·Program Files·임시 경로를 걸러야
  Restart Manager 호출이 늘지 않는다.
- 귀속 대상 폴더는 `folders` 테이블에 있어야 한다. 다른 드라이브를 추적하려면
  `scan.py` 를 그 경로에 대해서도 돌려 폴더 행을 만들어 두면 된다.

## 최소 리소스 설정

- 수집은 대상 루트(`%USERPROFILE%`) 아래 이벤트만, 민감 경로(`.ssh`, `.azure` 등)는 필터 제외
- 이벤트 버퍼는 작게, 집계는 메모리 dict → N초마다 한 번만 SQLite flush (WAL 모드)
- 컬렉터 자기 자신의 IO는 무시
- 프라이버시: 기본은 전체 파일명 대신 폴더 단위로 집계하고 로컬에만 저장한다
  (개별 파일 추적을 opt-in 으로 켰을 때만 파일 경로/이름을 저장)

## Subtree 전체 추적과 opt-in 개별 파일 추적

기본 스캔은 Home·AppData 1단계 폴더만 행으로 만들지만, `subtree_enabled=1`(기본)이면
`%LOCALAPPDATA%\copilot` 아래 **모든 하위 디렉터리**를 재귀적으로(정션/reparse point 제외,
깊이 64 제한) 훑어 `root_type='subtree'` 행으로 저장한다. 각 행에는 `parent_path` 가 있어
UI 에서 부모-자식 트리로 들여쓰기·펼침/접기가 되고, 루트 폴더의 프로그램 연결을
`parent_inherit`(신뢰도 ≤ 65)로 상속한다. 크기는 하위 폴더 합을 bottom-up 으로 집계하므로
전체 합계 계산 시 최상위 행만 더해야 중복이 없다.

개별 파일 추적은 기본 꺼짐(opt-in)이며 `track_files=1` 또는 `scan --track-files` 로 켠다:

- 스캔: subtree 아래 각 파일을 `files`(folder_id, path UNIQUE, name, size_bytes, mtime,
  is_present, first_seen_at, last_seen_at, scan_run_id)에 UPSERT 하고, 이번 `scan_run_id`
  에서 보지 못한 파일은 `is_present=0` 으로 표시(이력은 보존)한다.
- 수집기: ETW 읽기 이벤트와 프로세스 귀속 쓰기가 추적 subtree 안 파일이면
  `ensure_file` 로 파일 행 id 를 캐시(최대 8192)해 두고 `program_file_usage`(program_id,
  file_id, first_seen_at, last_seen_at, hits)에 UPSERT 한다. `usage_detail=0` 이면 최초 관찰만,
  `1` 이면 마지막 사용 시각과 HIT 수를 갱신한다.
- 조회: `home-db query files --id <folder_id> | <path> [--recursive] [--limit N]`,
  MCP `folder_files`, UI 상세 패널(선택 폴더의 파일 수·용량·사용 기록 요약).
- 오래된 파일: `home-db query stale-files --days 90 [--min-mb N] [--limit N]`, MCP `stale_files`,
  UI "오래된 파일" 창. 마지막 활동 = 프로그램 사용 기록 중 최근 시각, 기록이 없으면 수정 시각.
- 재스캔 시 파일이 사라졌다는 표시(`is_present=0`)는 이번 스캔에서 실제로 훑은 디렉터리에만 적용한다
  (권한·일시 오류로 subtree 를 건너뛴 경우 기록 보존). 보존 정책으로 사라진 파일 90일,
  스캔 스냅샷 최근 30회만 유지한다.
