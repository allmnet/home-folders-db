; Home Cleanup 설치 프로그램 (Inno Setup)
; 빌드: pwsh installer/build_release.ps1 (ISCC 자동 호출 + 선택적 서명)
; Microsoft Store EXE/MSI 제출 시: /VERYSILENT 설치가 가능해야 하며,
; 설치 프로그램과 내부 PE 파일은 신뢰 CA 인증서로 서명해야 한다 (스토어가 재서명하지 않음).

#define MyAppName "Home Cleanup"
#ifndef MyAppVersion
  #define MyAppVersion "1.0.0"
#endif
#define MyAppPublisher "allmnet"
#define MyAppExeName "home-cleanup-ui.exe"

[Setup]
AppId={{B7E4C2A1-9D35-4F6E-A102-3C5D7E8F9012}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf}\HomeCleanup
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=Output
OutputBaseFilename=HomeCleanupSetup-{#MyAppVersion}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
SetupLogging=yes
CloseApplications=yes
UninstallDisplayName={#MyAppName}
UninstallDisplayIcon={app}\{#MyAppExeName}

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "korean"; MessagesFile: "compiler:Languages\Korean.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "stage\app\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Registry]
; 서비스와 한 쌍으로 동작하는 트레이 자동 시작 (설치한 사용자 기준)
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "HomeCleanupUi"; ValueData: """{app}\{#MyAppExeName}"" --tray"; Flags: uninsdeletevalue

[Run]
; 1) DB 스키마 생성 (빈 DB에 known-only 스캔으로 테이블만 만든다)
Filename: "{app}\home-db.exe"; Parameters: "scan --known-only --no-probe --db ""{userappdata}\home-folders-db\home_folders.db"""; WorkingDir: "{app}"; Flags: runhidden waituntilidle; StatusMsg: "Preparing database..."
; 2) 수집기 서비스를 Program Files 바이너리로 등록하고 시작한다
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\install_service.ps1"" -Database ""{userappdata}\home-folders-db\home_folders.db"" -Exe ""{app}\home-usage.exe"" -Root ""{userappdata}\..\.."" -Log ""{userappdata}\home-folders-db\home-usage.log"""; WorkingDir: "{app}"; Flags: runhidden waituntilidle; StatusMsg: "Registering collector service..."
; 3) 설치 후 UI 실행 (스토어 무음 설치에서는 띄우지 않는다)
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#MyAppName}}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\uninstall_service.ps1"""; WorkingDir: "{app}"; Flags: runhidden waituntilidle; RunOnceId: "RemoveService"

[Code]
procedure StopCollectorService;
var
  ResultCode: Integer;
begin
  // 실행 중인 서비스가 설치 디렉터리의 home-usage.exe 를 잠그므로 파일 교체 전에 먼저 멈춘다
  Exec(ExpandConstant('{sys}\sc.exe'), 'stop home-usage', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  StopCollectorService;
  Result := '';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  IniPath: String;
  Lang: String;
  Lines: TArrayOfString;
  Found: Boolean;
  I: Integer;
begin
  if CurStep <> ssPostInstall then Exit;
  // 설치 마법사에서 고른 언어를 프로그램 기본 언어로 저장한다 (기존 ui_language 설정은 보존)
  if CompareText(ActiveLanguage, 'korean') = 0 then
    Lang := 'ko'
  else
    Lang := 'en';
  IniPath := ExpandConstant('{userappdata}\home-folders-db\home-usage.ini');
  Found := False;
  if LoadStringsFromFile(IniPath, Lines) then
  begin
    for I := 0 to GetArrayLength(Lines) - 1 do
    begin
      if CompareText(Copy(Lines[I], 1, 12), 'ui_language=') = 0 then
      begin
        Found := True;
        Break;
      end;
    end;
    if Found then Exit;
    SetArrayLength(Lines, GetArrayLength(Lines) + 1);
    Lines[GetArrayLength(Lines) - 1] := 'ui_language=' + Lang;
  end
  else
  begin
    SetArrayLength(Lines, 1);
    Lines[0] := 'ui_language=' + Lang;
  end;
  ForceDirectories(ExtractFileDir(IniPath));
  SaveStringsToFile(IniPath, Lines, False);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
    StopCollectorService;
end;
