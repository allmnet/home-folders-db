# Microsoft Store 제출 체크리스트

## 1. 계정·이름
- [ ] Microsoft 계정 + Partner Center 개발자 계정(개인/회사) 등록
- [x] Partner Center > 앱 및 게임 > 새 제품 > **MSIX 또는 PWA** 로 Home Cleanup 이름 예약
- [x] 예약 후 받은 값 기록 (빌드 시 이 값을 그대로 사용한다)
  - Identity Name: `Dokebi.HomeCleanup`
  - Publisher: `CN=61B6BD38-39FF-4549-BB14-22F4CCD90E40`
  - PublisherDisplayName: `Dokebi`
- [ ] 다른 스토어(winget 등)용은 별도 배포본 사용 결정

## 2. 패키지 준비
- [ ] 버전 올리기: `store/build_msix.ps1 -Version 1.0.0.0` (매 제출마다 증가)
- [x] Partner Center 값을 넘겨 빌드:
  ```powershell
  pwsh store/build_msix.ps1 -Version 1.0.0.0 `
    -IdentityName "Dokebi.HomeCleanup" `
    -Publisher "CN=61B6BD38-39FF-4549-BB14-22F4CCD90E40" `
    -PublisherDisplayName "Dokebi"
  ```
- [ ] `home-cleanup-ui.exe` 및 `Assets\*.png` 가 패키지에 포함됐는지 확인
- [x] `home-db.exe` 가 패키지에 포함되도록 `store/build_msix.ps1` 이 복사하고,
  UI 는 `AppContext.BaseDirectory\home-db.exe` 를 먼저 찾는다.
- [ ] 사이드로드 테스트: 자체 서명 인증서로 서명 후 `Add-AppxPackage`
  ```powershell
  pwsh store/build_msix.ps1 -Sign -CertPath .\test.pfx -CertPassword pass
  Add-AppxPackage .\native\ui\bin\msix\HomeCleanup_1.0.0.0.msix
  ```
- [ ] **WACK**(Windows App Certification Kit) 통과
- [ ] Windows 10 21H2 / Windows 11 에서 설치·실행·제거 확인

## 3. 스토어 등록
- [ ] 개인정보 처리방침 공개 URL (`store/PRIVACY.md` 공개 링크)
- [ ] 지원 URL: https://github.com/allmnet/home-folders-db/issues
- [ ] 스크린샷 1장 이상(1366x768 이상), 2~4장 권장
- [ ] 짧은/전체 설명, 검색어, 저작권: `store/LISTING.md` 초안 사용
- [ ] 연령 등급(IARC 설문)
- [ ] 가격·시장·출시 일정 설정
- [ ] 인증 심사 메모 작성: 로컬 전용, 네트워크 없음, 파일 메타데이터 접근 이유, 선택적 관리자 서비스

## 4. 제출 전 기능 확인
- [x] 관리자 서비스 UI: 패키지(MSIX) 감지 시 서비스 설치/시작·트레이 자동 시작·MCP 등록을 비활성화하고 안내 문구 표시 (`AppEnvironment.IsPackaged`)
- [ ] DB 경로 탐색: 패키지에서는 `%LOCALAPPDATA%` 기반 경로가 동작하는지 확인 (미설치 상태에서는 미검증)
- [x] 트레이 자동 시작(`HKCU\Run`)은 패키지 모드에서 변경하지 않음
- [ ] UAC 프롬프트가 인증 심사 중 나타나지 않도록 기본 흐름 확인 (패키지 설치 후 확인 필요)

## 5. 제출 후
- [ ] 인증 결과 대응, 필요 시 `store/LISTING.md` 수정
- [ ] 통과 후 버전 업데이트는 `-Version` 만 올려 재빌드
- [ ] 데스크톱(수집 서비스 포함) 배포는 별도 설치본/winget 으로 유지

## 참고: MSIX 제약
- MSIX 패키지는 전통적인 Windows 서비스를 설치할 수 없다(별도 관리자 작업 필요).
  따라서 스토어 버전은 UI 중심으로 제공하고, 백그라운드 사용 추적이 필요한 사용자는
  데스크톱 설치본을 사용하도록 안내하는 것이 현실적이다.

## EXE/MSI 설치 프로그램 경로 (서비스 포함 전체 기능 제출용)
- [x] Inno Setup 스크립트 `installer/HomeCleanup.iss` 와 빌드 스크립트
  `installer/build_release.ps1` 준비됨. 둘 다 `pwsh installer/build_release.ps1` 하나로
  Setup.exe + <홈 전체 스캔 후 DB 초기화> + 서비스 등록 + 트레이 자동 시작까지 일괄 처리한다.
- [ ] **코드 서명 (필수)**: EXE/MSI 제출은 스토어가 재서명하지 않는다. 설치본과 내부 PE 파일은
  Microsoft Trusted Root Program CA 체인의 인증서로 서명해야 한다(self-signed 불가).
  `build_release.ps1 -SignCert cert.pfx -SignPassword pass` 로 내부 exe 3종 + Setup.exe 서명 가능.
- [ ] **HTTPS 버전 URL 호스팅**: 제출 시 버전이 고정된 HTTPS 직접 링크를 Partner Center 에 넣는다.
  제출 후 파일이 바뀌면 안 되며, 업데이트마다 새 URL 로 새 제출을 만든다.
- [ ] 무음 설치 확인: `/VERYSILENT` 로 설치 시 UI가 뜨지 않고(서비스·DB 준비는 백그라운드),
  UAC만 허용되는지 테스트한다.
- [ ] 자체 호스팅이 준비되면 GitHub Releases 등에 Setup.exe를 고정 URL로 게시한다.
