# Microsoft Store 등록 정보 초안

## 기본
- **앱 이름**: Home Cleanup
- **범주**: 유틸리티 및 도구 (Utilities & tools)
- **연령 등급**: 3세 이상 (IARC 설문에서 폭력/성/도박 등 없음)
- **가격**: 무료
- **지원 언어**: 한국어, 영어
- **아키텍처**: x64

## 짧은 설명 (한국어, 200자 이내)
Home/AppData 폴더가 어떤 프로그램의 것인지 근거와 함께 보여주고, 삭제해도 되는 폴더·오래 사용하지 않은 파일을 찾아 안전하게 정리하도록 돕는 로컬 도구입니다.

## 전체 설명 (한국어)
Home Cleanup은 내 PC의 Home·AppData 폴더를 분석해 **어떤 프로그램이 만들었는지**,
얼마나 쓰였는지, 지워도 되는지를 근거와 함께 보여줍니다.

주요 기능
- 폴더↔프로그램 연결: 설치 정보, exe 버전 정보, 실행 중 프로세스, 큐레이션 지식을 조합하고 신뢰도·근거를 함께 표시
- 삭제 후보 판정: 연결된 프로그램이 사라진 폴더(orphan), 오래 미사용된 큰 폴더(stale)를 구분해 제안
- 하위 폴더 트리: 추적 대상(기본 copilot) 아래 모든 하위 폴더를 트리로 펼쳐 보기
- 오래된 파일 목록: 일정 기간 접근이 없던 파일을 크기와 함께 나열
- 사용 기록: 폴더별 최초/마지막 사용 시각과 사용 횟수(옵션)
- 안전한 정리: 휴지통으로만 이동하며, 직전에 사용 중인 프로세스·열린 파일을 다시 확인
- 개인정보 보호: 모든 데이터는 로컬에만 저장, 네트워크 전송 없음

Home Cleanup은 폴더의 정체를 추측하지 않고 증거를 보여줍니다. 삭제 여부는 항상 사용자가 결정합니다.

## Full description (English)
Home Cleanup analyzes the folders under your Home and AppData directories and shows
**which program created each one**, how it has been used, and whether it is safe to
clean up - with evidence and confidence scores.

Highlights
- Folder-to-program mapping from install metadata, exe version info, running
  processes and curated knowledge, with visible evidence and confidence
- Orphan and stale candidate detection
- Hierarchical folder tree for tracked subtrees (copilot by default)
- Old-file list based on last activity
- Usage history (first/last used, hit counts) as an option
- Safe cleanup: Recycle Bin only, with a live in-use check right before deletion
- Privacy first: everything stays local; no network access or telemetry

## 검색어
폴더 정리, 디스크 정리, AppData, 사용 기록, 오래된 파일, folder cleanup, disk cleanup, orphan folders

## 스크린샷 제안 (1366x768 이상, 최소 1장)
1. 메인 목록: develop 트리와 용량/마지막 사용/판정 열
2. 하위 폴더 트리 펼친 화면 (copilot subtree)
3. 상세 패널: 프로그램·근거·사용 기록·파일 요약
4. 오래된 파일 창: 기간 필터 결과
5. 설정 패널: 추적/서비스 옵션

## 인증 심사 메모 (Partner Center 제출 시)
- 이 앱은 전체 신뢰 데스크톱 앱(`runFullTrust`)으로, 사용자의 홈 폴더 메타데이터를 읽습니다.
  민감 폴더(.ssh 등)는 하위 수집에서 제외하며 파일 내용은 읽지 않습니다.
- 네트워크 기능이 없고 데이터를 외부로 보내지 않습니다.
- 백그라운드 수집 서비스 설치는 관리자 권한(UAC)이 필요한 **선택** 기능입니다.
  MSIX 패키지에서는 서비스 설치가 제한될 수 있으므로, 스토어 빌드는 UI(조회/스캔/정리) 중심으로
  제출하고 수집 서비스가 필요한 사용자에게는 별도 데스크톱 배포본을 안내하는 것을 권장합니다.

## 지원/정책 URL
- 지원: https://github.com/allmnet/home-folders-db/issues
- 개인정보 처리방침: `store/PRIVACY.md` 내용을 공개 URL(예: GitHub의 raw 페이지)로 제공해야 합니다.
