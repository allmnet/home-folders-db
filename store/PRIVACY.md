# 개인정보 처리방침 / Privacy Policy

시행일: 2026-12-23 · Home Cleanup (home-folders-db)

## 요약
Home Cleanup은 **로컬에서만 동작하는 Windows 도구**입니다. 계정이 없고, 네트워크로
아무것도 전송하지 않으며, 원격 분석(telemetry)도 수집하지 않습니다.

## 수집·전송
- 개인정보를 수집하거나 외부 서버로 전송하지 않습니다.
- 인터넷 통신 기능이 없습니다.

## 로컬에 저장되는 데이터
- 폴더/파일 경로, 크기, 최초/마지막 확인·사용 시각, 프로그램 연결 근거·신뢰도,
  사용자가 추가한 메모와 정리 권고.
- 저장 위치: `%LOCALAPPDATA%\home-folders-db\` 및 사용자가 지정한 SQLite DB 파일.
- 이 데이터는 사용자의 PC 밖으로 나가지 않습니다.

## 파일 접근
- 폴더와 파일의 **메타데이터**(이름·크기·수정 시각)를 읽습니다. 문서·사진 등의
  파일 내용은 읽지 않습니다. 예외적으로 폴더 안 실행 파일(exe)의 버전 정보는
  프로그램 식별을 위해 읽습니다.
- `.ssh`, `.azure` 같은 자격증명 폴더는 하위 수집에서 제외됩니다.
- 파일 삭제는 사용자가 목록에서 직접 선택하고 확인했을 때만 수행하며,
  **휴지통으로 이동**해 복원할 수 있습니다.

## 관리자 서비스 (선택)
- 백그라운드 사용 추적 서비스(`home-usage`) 설치는 관리자 권한이 필요하며,
  서비스 로그(`%LOCALAPPDATA%\home-folders-db\home-usage.log`)에 경로·시각이 남습니다.
- 서비스를 쓰지 않아도 UI의 조회·정리 기능은 동작합니다.

## 데이터 삭제
- DB 파일과 로그 파일을 삭제하면 저장된 데이터가 모두 제거됩니다.
- 앱을 제거해도 위 파일은 사용자가 직접 지워야 합니다.

## 문의
- GitHub Issues: https://github.com/allmnet/home-folders-db/issues

---

## English summary
Home Cleanup runs entirely on-device. It collects no personal data, has no network
features or telemetry, and stores folder/file paths, sizes, timestamps, program links
and notes only in a local SQLite database under `%LOCALAPPDATA%\home-folders-db`.
It reads filesystem metadata (not document contents; exe version resources are read
for program identification), excludes sensitive folders such as `.ssh`/`.azure` from
subcollection, and only moves files to the Recycle Bin when the user explicitly picks
them and confirms. The optional background collector service requires administrator
rights and writes a local log. Delete the DB/log files to remove all stored data.
