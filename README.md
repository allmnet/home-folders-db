# home-folders-db

**Which program created this folder?** — A local SQLite database that maps every
top-level folder under your home directory and `AppData\Local|Roaming|LocalLow`
to the program that created it, with evidence and a confidence score — plus an
MCP server so an AI assistant can answer "what is this folder, and can I delete it?"
without guessing.

Windows의 Home 폴더와 `AppData` 아래 폴더들이 **어느 프로그램이 만들었는지**,
얼마나 큰지, 지워도 되는지 근거와 함께 기록하는 SQLite DB + MCP 서버 + CLI 도구다.
이 레포는 코드와 스키마, 큐레이션 지식(일반 매핑)만 공개한다. **실제 DB 파일과
로컬 전용 매핑은 `.gitignore`로 제외**되며, 각자 자기 PC에서 스캔해 만든다.

## Why

AppData에는 설치한 프로그램 수만큼 이름만 봐서는 정체를 알 수 없는 폴더가 쌓인다
(`@opencodedesktop-updater`, `comgr`, `hex`, `ms-playwright` …).
폴더를 지우기 전에 필요한 건 "이 폴더를 만든 프로그램"과 "삭제해도 재생성되는가"이다.
이 프로젝트는 그 판단을 추측이 아니라 **증거**로 기록한다:

- 레지스트리 Uninstall 키의 `InstallLocation` 과 폴더 경로의 포함 관계
- 폴더 안 `.exe`의 PE 버전 정보 (`ProductName`, `CompanyName`)
- 스캔 시점에 실행 중이던 프로세스의 exe 경로
- 사람이/AI가 조사해서 쌓는 큐레이션 매핑 (`known_mappings.json`)

모든 연결에는 `confidence`(0–100)와 `evidence`(근거 문자열)가 붙는다.

## Quick start

요구 사항: Windows, Visual Studio 2022 이상(또는 Build Tools)의 C++ 도구.
DB/MCP 도구는 C++ `home-db` 하나로 동작한다 (의존성 없음, `winsqlite3.dll` 사용).

```powershell
git clone https://github.com/<you>/home-folders-db.git
cd home-folders-db
cmake -S native/db -B native/db/build -A x64
cmake --build native/db/build --config Release

set HOME_DB=native\db\build\Release\home-db.exe
%HOME_DB% scan --db data\home_folders.db            # 전체 스캔 + DB 생성 (data/home_folders.db)
%HOME_DB% scan --db data\home_folders.db --known-only   # 폴더 재스캔 없이 큐레이션 매핑만 적용

%HOME_DB% query stats --db data\home_folders.db
%HOME_DB% query lookup Chrome --db data\home_folders.db
%HOME_DB% query detail "%USERPROFILE%\AppData\Local\Google" --db data\home_folders.db
%HOME_DB% query largest --limit 20 --db data\home_folders.db
%HOME_DB% query unknown --min-mb 50 --db data\home_folders.db   # 정체를 조사해야 할 폴더
%HOME_DB% query stale --db data\home_folders.db                 # 오래되고 크고 미연결된 폴더
%HOME_DB% query program "Visual Studio Code" --db data\home_folders.db
%HOME_DB% query orphans --db data\home_folders.db       # 프로그램은 사라졌는데 폴더만 남은 삭제 후보
%HOME_DB% query removed --db data\home_folders.db       # 이전 스캔에 있다가 사라진 프로그램 (= 삭제한 프로그램)
%HOME_DB% query history vexp --db data\home_folders.db  # 폴더가 마지막으로 있던 스캔과 처음 없어진 스캔 사이 구간
%HOME_DB% query usage --db data\home_folders.db         # 프로그램↔폴더 사용 관찰 (--sort last|hits|first, --program 이름)

%HOME_DB% scan --db data\home_folders.db --usage-detail # 사용 관찰에 마지막 사용 시각·HIT 수까지 기록 (기본은 최초 1회만)
%HOME_DB% scan --db data\home_folders.db --track-files  # 개별 파일 추적(opt-in) 포함 스캔
%HOME_DB% query files --db data\home_folders.db "%LOCALAPPDATA%\copilot" --recursive --limit 20
%HOME_DB% query stale-files --db data\home_folders.db --days 90 --min-mb 1
```

## MCP server

`home-db mcp`는 MCP SDK 없이 stdio JSON-RPC로 MCP 프로토콜을 직접 구현하므로
어떤 MCP 클라이언트(OpenCode, Claude Code, Cursor 등)에도 그대로 붙일 수 있다.

OpenCode (`opencode.json`) 예시:

```jsonc
{
  "mcp": {
    "home-db": {
      "type": "local",
      "command": ["C:\\path\\to\\home-folders-db\\native\\db\\build\\Release\\home-db.exe", "mcp", "--db", "C:\\path\\to\\home_folders.db"],
      "enabled": true
    }
  }
}
```

도구: `db_stats`, `lookup_folder`, `folder_detail`, `largest_folders`,
`unknown_folders`, `stale_candidates`, `orphan_candidates`, `removed_programs`,
`program_folders`, `search_folders`, `folder_history`, `usage_report`,
`folder_files`(opt-in 파일 추적 결과), `stale_files`(N일 이상 접근 없는 파일),
`add_folder_note`(쓰기), `set_cleanup_action`(쓰기).

**파일 삭제 도구는 없다.** 이 DB는 "무엇이고 근거가 무엇인가"만 알려주고,
실제 삭제 판단·실행은 사람이 한다.

## Database schema

| 테이블 | 역할 |
|---|---|
| `programs` | 설치 프로그램 (레지스트리 + exe 버전정보로 보완) |
| `folders` | 스캔 대상 폴더: Home/AppData 1단계 + Home 프로젝트 하위 재생성 디렉터리(`home_subdir`: `node_modules`, `.venv`, `target` 등) + Home dot 폴더 하위 디렉터리(`home_dot_subdir`: `.cache/<tool>`, `.config/<app>`, `.vscode/extensions/<ext>` 등) — path, 용량, 파일수, 최신수정, 종류, 정리 권고. 민감 루트(`.ssh`, `.azure` 등)는 하위 폴더를 수집하지 않음 |
| `executables` | 폴더 안 exe의 ProductName/CompanyName — 폴더 정체 판별의 핵심 증거 |
| `folder_programs` | 폴더↔프로그램 연결. `confidence` + `match_type` + `evidence` 필수 |
| `known_mappings` | 큐레이션 지식. 재스캔해도 유지됨 |
| `folder_notes` | 폴더별 조사 메모 (MCP `add_folder_note`) |
| `tistory_posts` | (선택) 블로그 글과의 연결 기록 |
| `folder_search` | FTS5 통합검색 (폴더명/경로/프로그램/메모) |
| `program_seen_runs` / `folder_program_seen_runs` / `folder_seen_runs` | 스캔 스냅샷 이력 — 프로그램·폴더 삭제 시점 추적용 |
| `files` | (opt-in, `--track-files`) 추적 subtree(기본 `%LOCALAPPDATA%\copilot`) 아래 개별 파일: 경로·크기·mtime·`is_present`·`scan_run_id` |
| `program_file_usage` | (opt-in) 프로그램↔파일 사용 기록. `usage_detail` 이 켜져 있으면 `hits`/`last_seen_at` 갱신 |

뷰: `v_folder_detail`, `v_unknown_folders`(AppData·dotfolder 중 연결이 약한 폴더),
`v_largest_folders`, `v_stale_candidates`(180일+ 미수정 · 50MB+ · 미연결),
`v_removed_programs`(이전 스캔에 있다가 사라진 프로그램), `v_orphan_history`(그 프로그램의 폴더).

연결 근거와 신뢰도:

- `install_path` 95 (깊은 경로면 70) — InstallLocation 포함 관계
- `process_path` 90 — 실행 중 프로세스 exe가 그 폴더 안 (공용 런타임은 60)
- `exe_version` 70–85 — 폴더 안 exe의 ProductName
- `name_match` 80 — 폴더명 ≈ 프로그램명
- `curated` 75 — `known_mappings.json`의 조사 지식

자세한 DDL은 [`schema.sql`](schema.sql) 참고.

## 삭제한 프로그램 감지 (orphan detection)

매 전체 스캔마다 "지금 설치된 프로그램"과 "폴더↔프로그램 연결", "폴더 존재"를
스냅샷 테이블(`program_seen_runs`, `folder_program_seen_runs`, `folder_seen_runs`)에 기록한다.
프로그램 스냅샷에는 레지스트리 설치 프로그램뿐 아니라 에디터 확장
(`.vscode`/`.cursor`/`.windsurf` 의 `extensions`)도 포함되므로,
VS Code에서 확장을 지운 것도 `removed`로 잡히고 폴더의 삭제 시점은
`history` 명령으로 "마지막으로 있던 스캔 ~ 처음 없어진 스캔" 구간까지 특정할 수 있다.
프로그램을 지우고 다시 스캔하면:

- `home-db query removed` — 이전 스냅샷에는 있었지만 최신 스캔에 없는 프로그램,
  즉 **사용자가 삭제한 프로그램** 목록
- `home-db query orphans` — 연결된 프로그램이 전부 사라진 폴더(삭제 후보)

판정 티어:

- `orphan_high` — 스냅샷 이력으로 삭제가 **확정된** 프로그램의 AppData 폴더
  (폴더 안에 exe가 남아 있는 포터블 앱 설치 폴더는 제외)
- `orphan_review` — 현재 상태 추정만으로 후보가 된 경우 (90일+ 미수정, 프로그램 흔적 없음).
  게임 세이브·Home 폴더·updater 등은 이 티어에서 사람이 한 번 더 확인한다.

현재 상태 추정만으로는 절대 `orphan_high`를 주지 않는다. 레지스트리에 없는
포터블 앱, 캐시 도구(pip/pnpm 등), Windows 내장 컴포넌트는 오탐이 되기 때문이다.
이 기능은 삭제하지 않는다 — 근거와 권장 행동을 보여줄 뿐이다.

## Curated mappings

`known_mappings.json`은 폴더 패턴 → 프로그램/설명 지식 베이스다. 스캔 결과의
미연결 폴더를 보고 AI(또는 사람)가 JSON에 새 매핑을 추가한 뒤
`home-db scan --known-only` 로 DB에 반영한다.

AI 에이전트는 clone 없이 GitHub raw JSON으로 이 지식 베이스를 바로 읽어
폴더 정체 조사에 쓸 수 있다:

```
https://raw.githubusercontent.com/<owner>/home-folders-db/main/known_mappings.json
```

사용 방식: 로컬에서 폴더 목록(또는 스캔 결과의 폴더명만)을 얻어 AI에게 넘기면,
AI가 이 JSON과 대조해 "이 폴더는 X 프로그램의 Y 데이터"를 근거와 함께 답한다.
개인 PC의 인벤토리(용량·경로)는 DB에 남고, 레포에는 일반 지식만 공유된다.

이 PC에서만 확인되는 개별 앱 관찰(용량·날짜 포함)은 `known_mappings_local.json`에
두면 자동으로 병합되며, 이 파일은 `.gitignore` 대상이라 공개 레포에 올라가지 않는다.

## C++ DB 도구: home-db

`native/db` 는 분석/DB 도구를 C++ 하나의 exe 로 통합한다 (의존성 없음, JSON 파서 자체 구현).
빌드와 기본 명령은 위 Quick start 참고.

매핑 지식은 `known_mappings.json`(+ 있으면 `known_mappings_local.json`)에서 읽는다.
`home-db mcp` 는 MCP stdio 서버, `home-db query <cmd>` 는 조회 CLI,
`home-db scan` 은 폴더·프로그램·사용 기록 수집기다.

## Native apps (선택): 상주 수집기 + UI

| 경로 | 스택 | 역할 |
|---|---|---|
| `native/core` | C++ (Win32, 의존성 없음) | 상주 수집기 `home-usage.exe`: ReadDirectoryChangesW 이벤트 구동, Restart Manager 귀속, **ETW Kernel-File 읽기 추적**(관리자/서비스에서만, `--no-etw` 로 끔), IDLE 우선순위+EcoQoS, winsqlite3.dll 사용 |
| `native/ui` | C# (WPF, .NET 8) | 후보 목록/필터/상세(하위 폴더 트리 펼침/접기), 휴지통 보내기(직전에 실행 중 프로세스·열린 파일 재확인), 트레이 아이콘(`--tray`), 설정 패널(예외 경로·서비스·트레이 자동 실행·subtree/개별 파일 추적)·UI 자동 시작 설정, "오래된 파일" 창(파일 추적 결과에서 N일 이상 접근 없는 파일 목록). 앱 아이콘 `app.ico`(파일 돋보기)를 exe/창/트레이에 공통 사용 |

빌드:

```powershell
cmake -S native/core -B native/core/build -A x64
cmake --build native/core/build --config Release
dotnet build native/ui -c Release
```

공유 설정 `%LOCALAPPDATA%\home-folders-db\home-usage.ini` (수집기·UI 공용):

```ini
db=C:\path\to\data\home_folders.db
log=%LOCALAPPDATA%\home-folders-db\home-usage.log
usage_detail=0
subtree_enabled=1
track_files=0
track_all_files=0
subdir_min_mb=10
dot_subdir_min_mb=1
ui_language=en
exclude=C:\Windows\Temp
```

- `exclude=` 는 반복 가능. 하나도 없으면 `%TEMP%`, `%TMP%`, `C:\Windows\Temp` 가 기본 제외된다.
- `subtree_enabled=1`(기본)이면 `%LOCALAPPDATA%\copilot` 아래 **모든 하위 폴더**를 재귀 추적해
  `root_type='subtree'` 행으로 저장하고, 루트 폴더의 프로그램(Copilot 등)을 `parent_inherit`
  (신뢰도 상한 65)로 상속한다. UI 목록에서는 `▸/▾` 트리로 표시된다.
  `subtree=<절대경로>` 를 반복하면 기본 대신 그 경로들을 추적한다(수집기 서비스는 LocalSystem
  이라 `%LOCALAPPDATA%` 환경변수가 시스템 프로필로 펼쳐지므로 절대경로를 쓴다).
- `track_files=0`(기본, opt-in)을 `1` 로 켜면 subtree 아래 **개별 파일** 행(`files`)과
  프로그램↔파일 사용 기록(`program_file_usage`)을 저장한다. UI 설정 패널의 체크박스 또는
  `home-cleanup-ui.exe --set-subtree on|off`, `--set-track-files on|off` 로 바꿀 수 있다.
  바뀐 값은 다음 스캔·수집기 재시작부터 적용된다.
- 트레이 UI 자동 시작은 "서비스로 실행"을 켤 때 함께 등록된다(끄면 함께 해제).
  수동으로는 `home-cleanup-ui.exe --set-ui-autostart on` 으로
  `HKCU\...\Run\HomeCleanupUi` 에 `"home-cleanup-ui.exe" --tray` 를 등록할 수 있다(끄기는 `off`).
- UI 언어는 기본값이 영어(`ui_language=en`)이며, 설정 패널의 언어 선택 또는
  `home-cleanup-ui.exe --set-ui-language ko` 로 바꿀 수 있다.
  지원 언어: English, 한국어, 日本語, 简体中文, 繁體中文, Español, Deutsch, Français.
- 수집기는 이벤트 버퍼가 넘치면 `scan_requests` 테이블에 재스캔 요청을 남긴다.
- 전체 스캔은 마지막에 보존 정책을 적용한다: 사라진 파일 기록(`is_present=0`)은 90일, 스캔 스냅샷(`scan_runs` 와 `*_seen_runs`)은 최근 30회만 유지한다.

### 실행 형태: 수집기는 서비스, 트레이는 UI 자동 시작

수집기의 지속 실행은 **Windows 서비스(`home-usage`)만** 쓴다. 부팅 시 서비스가 자동 시작되며,
레거시 수집기 로그온 자동시작(`HKCU\...\Run\home-usage`)은 정리만 한다.
트레이 아이콘은 서비스가 아니라 UI(`home-cleanup-ui.exe --tray`)가 담당하므로,
"서비스로 실행"을 켜면 UI 트레이 자동 실행도 함께 등록된다.

```powershell
# UI 설정 패널의 "서비스로 실행" 체크 (UAC 승인) 또는 관리자 PowerShell 에서 직접 실행
cd native\core
.\install_service.ps1 -Database "C:\path\to\data\home_folders.db" `
  -Exe "R:\path\to\home-usage.exe" -Root "C:\Users\<you>" `
  -Log "C:\Users\<you>\AppData\Local\home-folders-db\home-usage.log"
.\uninstall_service.ps1
```

설치 스크립트는 서비스 exe를 `%ProgramFiles%\HomeCleanup`으로 복사하고
(사용자 쓰기 가능 폴더의 exe를 SYSTEM으로 실행하지 않도록) DB 폴더 ACL은
설치한 사용자만 수정할 수 있게 제한한다.

UI는 단일 인스턴스로 동작한다. 트레이에 이미 상주 중일 때 다시 실행하면
새 인스턴스를 만들지 않고 기존 인스턴스의 창을 연다.
Windows 11은 새 트레이 아이콘을 기본적으로 `^`(숨겨진 아이콘) 안에 둘 수 있으므로,
항상 보이게 하려면 작업 표시줄의 `^` 를 열어 아이콘을 바깥으로 끌어내거나
설정 > 개인 설정 > 작업 표시줄 > 기타 시스템 트레이 아이콘에서 켠다.

서비스 모드(`--service`)는 SCM 밖에서 동작하지 않으며(1063 오류로 종료),
LocalSystem 계정으로 돌기 때문에 `--root`(사용자 홈), `--db`, `--log` 절대경로를
반드시 넘긴다(설치 스크립트가 처리). ETW 읽기 추적도 서비스 권한(LocalSystem)에서만
동작한다. 콘솔에서 `--service` 없이 직접 실행하는 것은 **디버깅용**이며,
뮤텍스(`Global\home-usage-collector`) 때문에 서비스와 동시에 두 개는 뜨지 않는다.

`home-db mcp`(MCP 서버)는 서비스가 아니라 AI 클라이언트가 세션마다 stdio로
실행하는 프로세스다.

## Tests / CI

```powershell
# C++ home-db 통합 테스트 (subtree/개별 파일/stale/오래된 파일 목록/MCP)
pwsh tests/test_native_subtree.ps1 -HomeDb native/db/build/Release/home-db.exe
```

GitHub Actions(`.github/workflows/ci.yml`)가 C++ DB 도구·코어, C# UI 빌드와
통합 테스트를 모두 확인한다.

## Store (MSIX) 준비

- `store/build_msix.ps1` — `dotnet publish`(win-x64, self-contained) + `home-db.exe`·아이콘 자산 포함 후 `MakeAppx`로 MSIX 생성, 선택적 서명.
- `store/Package.appxmanifest` — Partner Center 에서 받은 Identity/Publisher 값을 치환하는 템플릿.
- `store/PRIVACY.md` — 개인정보 처리방침 초안 (로컬 전용, 네트워크·텔레메트리 없음).
- `store/LISTING.md` — 스토어 등록 문구(한/영), 스크린샷·심사 메모 제안.
- `store/SUBMISSION_CHECKLIST.md` — 제출 절차와 MSIX 제약(서비스 설치 불가 등).

MSIX 패키지는 전통적인 Windows 서비스를 설치할 수 없으므로, 스토어 빌드는 UI 중심으로
제공하고 백그라운드 사용 추적이 필요한 사용자는 데스크톱 설치본을 쓰는 것을 전제로 한다.

서비스를 포함해 전체 기능을 스토어에 내려면 **EXE/MSI 설치 프로그램 경로**를 쓴다.
`installer/build_release.ps1`가 UI publish + 네이티브 도구 + Inno Setup 설치본(Setup.exe)을
만들며, 설치 시 DB 초기화·서비스 등록·트레이 자동 시작을 자동으로 처리한다.
단, EXE/MSI 제출은 스토어가 재서명하지 않으므로 신뢰 CA 인증서로 설치본과 내부 PE를
서명하고, 버전이 고정된 HTTPS 다운로드 URL로 제출해야 한다(`store/SUBMISSION_CHECKLIST.md` 참고).

## Privacy / safety

- 스캔은 정션(reparse point)을 따라가지 않고, 자격증명 파일(`.ssh`, `.azure` 등)의
  **내용은 읽지 않고** 폴더 존재/용량만 기록한다.
- DB(`data/home_folders.db`), 스캔 로그, 로컬 매핑은 `.gitignore`로 제외된다.
  공개 레포에 **본인 PC의 폴더 인벤토리를 올리지 않는다.**
- 이 프로그램은 파일을 삭제하지 않는다. `cleanup_action`은 권고일 뿐이다.

## Layout

```
home-folders-db/
├─ schema.sql                  DB 설계
├─ known_mappings.json         큐레이션 지식 (일반, GitHub raw 공개)
├─ known_mappings_local.json   로컬 전용 지식 (gitignore, 선택)
├─ native/
│  ├─ db/                      home-db: 스캔·조회·MCP (C++)
│  ├─ core/                    home-usage: 상주 수집기 + 서비스 스크립트 (C++)
│  └─ ui/                      home-cleanup-ui: WPF UI (C#)
├─ store/                      MSIX 매니페스트·빌드 스크립트·등록/개인정보 문서
├─ installer/                  Inno Setup 설치 프로그램 (Setup.exe 빌드)
├─ tests/test_native_subtree.ps1  C++ DB 통합 테스트
└─ data/home_folders.db        실제 DB (gitignore, 스캔이 생성)
```

## License

MIT — [`LICENSE`](LICENSE) 참고.
