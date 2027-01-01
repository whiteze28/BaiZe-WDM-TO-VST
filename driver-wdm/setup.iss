;==============================================================================
; BaiZe Audio WDM Virtual Audio Suite - Inno Setup script
;
; Bundles:
;   1) BaiZe WDM Driver (build 61, test-signed)
;   2) WDM-TO-VST.vst3 & VST-TO-WDM.vst3 (optional task, checked by default)
;   3) BaiZeControl.exe desktop console + desktop/start-menu shortcuts
;   4) BaiZeEndpointRenamer + set_default_format_com.ps1
;   5) Wizard page to pick initial Bit Depth (24/32-bit) & Sample Rate (44.1..192k)
;
; Compile: "D:\Inno Setup 7\ISCC.exe" setup.iss
;==============================================================================
#define MyAppName "BaiZe Audio WDM 虚拟音频套装"
#define MyAppVersion "1.2.38"
#define MyAppPublisher "BaiZe Audio"

[Setup]
AppId={{B5A3E7F1-2C4D-4E8A-9B6F-1D2C3A4B5C6D}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppVerName={#MyAppName} {#MyAppVersion}
DefaultDirName={autopf}\BaiZe Audio\WDM Driver
DefaultGroupName=BaiZe Audio
DisableProgramGroupPage=yes
DisableReadyPage=no
DisableWelcomePage=no
PrivilegesRequired=admin
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
OutputDir=.
OutputBaseFilename=BaiZeAudio_WDM_Driver_Setup_v{#MyAppVersion}
SetupIconFile=..\baize-control\assets\BaiZeControl.ico
UninstallDisplayIcon={app}\BaiZeControl.exe
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName={#MyAppName} 卸载
MinVersion=10.0.18362
CloseApplications=yes
CloseApplicationsFilter=BaiZeControl.exe

[Languages]
Name: "chinesesimplified"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Tasks]
Name: "installvst3"; Description: "安装 VST3 桥接插件（WDM-TO-VST 与 VST-TO-WDM 到系统 VST3 目录）"; GroupDescription: "附加组件:"
Name: "desktopicon"; Description: "在桌面创建「白泽控制台 (BaiZeControl)」快捷方式"; GroupDescription: "快捷方式:"
Name: "startmenu"; Description: "在开始菜单创建程序快捷方式"; GroupDescription: "快捷方式:"

[Files]
Source: "driver\BaiZeWdmDriver.sys";        DestDir: "{app}\driver"; Flags: ignoreversion
Source: "driver\BaiZeWdmDriver.inf";        DestDir: "{app}\driver"; Flags: ignoreversion
Source: "driver\BaiZeWdmDriver.cat";        DestDir: "{app}\driver"; Flags: ignoreversion
Source: "driver\WDKTestCert.cer";           DestDir: "{app}\driver"; Flags: ignoreversion
Source: "tools\devcon.exe";                 DestDir: "{app}\tools";  Flags: ignoreversion
Source: "tools\diag_endpoints.exe";         DestDir: "{app}\tools";  Flags: ignoreversion
Source: "renamer\BaiZeEndpointRenamer.exe"; DestDir: "{app}\renamer"; Flags: ignoreversion
Source: "renamer\install_task.ps1";         DestDir: "{app}\renamer"; Flags: ignoreversion
Source: "renamer\install_task.bat";         DestDir: "{app}\renamer"; Flags: ignoreversion
Source: "install_driver.ps1";               DestDir: "{app}";         Flags: ignoreversion
Source: "uninstall_driver.ps1";             DestDir: "{app}";         Flags: ignoreversion
Source: "set_default_format_com.ps1";       DestDir: "{app}";         Flags: ignoreversion
Source: "check_occupiers.ps1";              DestDir: "{app}";         Flags: ignoreversion
Source: "..\手动安装\BaiZeControl.exe";       DestDir: "{app}";         Flags: ignoreversion
Source: "..\vst3-plugins\WDM-TO-VST.vst3\*"; DestDir: "{commoncf64}\VST3\BaiZeAudio\WDM-TO-VST.vst3"; Tasks: installvst3; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "..\vst3-plugins\VST-TO-WDM.vst3\*"; DestDir: "{commoncf64}\VST3\BaiZeAudio\VST-TO-WDM.vst3"; Tasks: installvst3; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autodesktop}\白泽控制台 BaiZeControl"; Filename: "{app}\BaiZeControl.exe"; Tasks: desktopicon
Name: "{autoprograms}\BaiZe Audio\白泽控制台 BaiZeControl"; Filename: "{app}\BaiZeControl.exe"; Tasks: startmenu
Name: "{autoprograms}\BaiZe Audio\卸载 BaiZe WDM 套装"; Filename: "{uninstallexe}"; Tasks: startmenu

[UninstallDelete]
Type: filesandordirs; Name: "{commoncf64}\VST3\BaiZeAudio"
Type: filesandordirs; Name: "{commoncf64}\VST3\WDM-TO-VST.vst3"
Type: filesandordirs; Name: "{commoncf64}\VST3\VST-TO-WDM.vst3"

[Run]
Filename: "{app}\BaiZeControl.exe"; Description: "立即启动白泽控制台 (BaiZeControl)"; Flags: nowait postinstall skipifsilent; Check: CanLaunchControl

[Code]
var
  FormatPage: TWizardPage;
  Radio24Bit: TNewRadioButton;
  Radio32Bit: TNewRadioButton;
  RateCombo: TNewComboBox;
  InstallResultCode: Integer;
  UninstallResultCode: Integer;
  HadPreviousInstall: Boolean;

function CreateFileW(lpFileName: String; dwDesiredAccess, dwShareMode: LongWord;
  lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes,
  hTemplateFile: LongWord): THandle;
  external 'CreateFileW@kernel32.dll stdcall';

function CloseHandle(hObject: THandle): BOOL;
  external 'CloseHandle@kernel32.dll stdcall';

function IsFileLocked(const FilePath: String): Boolean;
var
  H: THandle;
begin
  Result := False;
  if not FileExists(FilePath) then
    Exit;
  H := CreateFileW(FilePath, $40000000, 0, 0, 3, $80, 0);
  if (H = 0) or (Integer(H) = -1) then
    Result := True
  else
    CloseHandle(H);
end;

function GetLockedVst3List(): String;
var
  Paths: array[0..3] of String;
  Labels: array[0..3] of String;
  I: Integer;
begin
  Result := '';
  Paths[0] := ExpandConstant('{commoncf64}\VST3\BaiZeAudio\WDM-TO-VST.vst3\Contents\x86_64-win\WDM-TO-VST.vst3');
  Labels[0] := 'WDM-TO-VST.vst3';
  Paths[1] := ExpandConstant('{commoncf64}\VST3\BaiZeAudio\VST-TO-WDM.vst3\Contents\x86_64-win\VST-TO-WDM.vst3');
  Labels[1] := 'VST-TO-WDM.vst3';
  Paths[2] := ExpandConstant('{commoncf64}\VST3\WDM-TO-VST.vst3\Contents\x86_64-win\WDM-TO-VST.vst3');
  Labels[2] := 'WDM-TO-VST.vst3（旧根目录版）';
  Paths[3] := ExpandConstant('{commoncf64}\VST3\VST-TO-WDM.vst3\Contents\x86_64-win\VST-TO-WDM.vst3');
  Labels[3] := 'VST-TO-WDM.vst3（旧根目录版）';

  for I := 0 to 3 do
  begin
    if IsFileLocked(Paths[I]) then
    begin
      if Result <> '' then
        Result := Result + #13#10;
      Result := Result + '  • ' + Labels[I];
    end;
  end;
end;

function GetSelectedBits(): Integer;
var
  CmdBits: String;
begin
  CmdBits := ExpandConstant('{param:BITS|}');
  if CmdBits = '32' then
  begin
    Result := 32;
    Exit;
  end
  else if CmdBits = '24' then
  begin
    Result := 24;
    Exit;
  end;

  if (Radio32Bit <> nil) and Radio32Bit.Checked then
    Result := 32
  else
    Result := 24;
end;

function GetSelectedRate(): Integer;
var
  CmdRate: String;
begin
  CmdRate := ExpandConstant('{param:RATE|}');
  if CmdRate <> '' then
  begin
    Result := StrToIntDef(CmdRate, 48000);
    Exit;
  end;

  Result := 48000;
  if RateCombo <> nil then
  begin
    case RateCombo.ItemIndex of
      0: Result := 48000;
      1: Result := 44100;
      2: Result := 88200;
      3: Result := 96000;
      4: Result := 176400;
      5: Result := 192000;
    end;
  end;
end;

function CanLaunchControl(): Boolean;
begin
  Result := (InstallResultCode = 0);
end;

function GetPowerShell64(): String;
var
  SysNativePs: String;
begin
  SysNativePs := ExpandConstant('{win}\Sysnative\WindowsPowerShell\v1.0\powershell.exe');
  if FileExists(SysNativePs) then
    Result := SysNativePs
  else
    Result := ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe');
end;

function RunCheckOccupiers(const ModeName: String; const IncludeVst3, IsUninstallAction: Boolean): String;
var
  ScriptPath, OutFile, PsArgs: String;
  Rc: Integer;
  S: AnsiString;
begin
  Result := '';
  if IsUninstallAction and FileExists(ExpandConstant('{app}\check_occupiers.ps1')) then
    ScriptPath := ExpandConstant('{app}\check_occupiers.ps1')
  else
  begin
    ScriptPath := ExpandConstant('{tmp}\check_occupiers.ps1');
    if not FileExists(ScriptPath) then
      ExtractTemporaryFile('check_occupiers.ps1');
  end;

  OutFile := ExpandConstant('{tmp}\baize_occupiers.txt');
  if ModeName = 'Detect' then
    DeleteFile(OutFile);

  PsArgs := '-NoProfile -ExecutionPolicy Bypass -File "' + ScriptPath + '" -Mode ' + ModeName;
  if IncludeVst3 then
    PsArgs := PsArgs + ' -IncludeVst3';
  if ModeName = 'Detect' then
    PsArgs := PsArgs + ' -OutFile "' + OutFile + '"';

  if Exec(GetPowerShell64(), PsArgs, '', SW_HIDE, ewWaitUntilTerminated, Rc) then
  begin
    if (ModeName = 'Detect') and FileExists(OutFile) and LoadStringFromFile(OutFile, S) then
    begin
      // check_occupiers.ps1 writes UTF-8 WITH BOM: strip the EF BB BF prefix
      // before decoding so it does not become a leading U+FEFF in comparisons.
      if (Length(S) >= 3) and (Copy(S, 1, 3) = Chr($EF) + Chr($BB) + Chr($BF)) then
        Delete(S, 1, 3);
      Result := Trim(UTF8Decode(S));
    end;
  end;
  if ModeName = 'Detect' then
    DeleteFile(OutFile);
end;

function PromptCloseAudioHostsLoop(const CheckLockedVst3, IsUninstallAction: Boolean): Boolean;
var
  Occupiers, Locked, ActionText, Msg: String;
  Ans: Integer;
begin
  Result := True;
  if IsUninstallAction then
    ActionText := '卸载'
  else
    ActionText := '安装';

  while True do
  begin
    Occupiers := RunCheckOccupiers('Detect', CheckLockedVst3, IsUninstallAction);
    Locked := '';
    if CheckLockedVst3 then
      Locked := GetLockedVst3List();

    if (Occupiers = '') and (Locked = '') then
      Break;

    if (Occupiers <> '') and (Locked <> '') then
      Msg :=
        '检测到以下程序正在占用 BaiZe 虚拟声卡或插件：' + #13#10 +
        Occupiers + #13#10 + #13#10 +
        '同时检测到 VST3 插件文件正被锁定：' + #13#10 +
        Locked + #13#10 + #13#10
    else if Occupiers <> '' then
      Msg :=
        '检测到以下程序正在占用 BaiZe 虚拟声卡或插件：' + #13#10 +
        Occupiers + #13#10 + #13#10
    else
      Msg :=
        '检测到以下 VST3 插件文件正在被宿主软件占用：' + #13#10 +
        Locked + #13#10 + #13#10;

    if (Locked <> '') and (not IsUninstallAction) then
    begin
      Ans := MsgBox(
        Msg +
        '继续安装前必须关闭锁定插件的程序（请先保存宿主工程！）：' + #13#10 +
        '• 点击「是」：一键自动关闭以上占用程序并重新检测' + #13#10 +
        '• 点击「否」：我已手动关闭，立即重新检测' + #13#10 +
        '• 点击「取消」：退出本次安装',
        mbConfirmation, MB_YESNOCANCEL);
      if Ans = IDYES then
        RunCheckOccupiers('Close', CheckLockedVst3, IsUninstallAction)
      else if Ans = IDNO then
        Continue
      else
      begin
        Result := False;
        Exit;
      end;
    end
    else
    begin
      Ans := MsgBox(
        Msg +
        '若不先关闭它们，旧版驱动无法当场卸载，完成后通常需要重启电脑。' + #13#10 +
        '请确认重要工程/资料已保存后选择：' + #13#10 +
        '• 点击「是」：一键自动关闭以上程序并重试检测（推荐，大概率免重启）' + #13#10 +
        '• 点击「否」：保留这些程序并继续' + ActionText + '（必要时按提示重启）' + #13#10 +
        '• 点击「取消」：退出本次' + ActionText,
        mbConfirmation, MB_YESNOCANCEL);
      if Ans = IDYES then
      begin
        RunCheckOccupiers('Close', CheckLockedVst3, IsUninstallAction);
        Continue;
      end
      else if Ans = IDNO then
        Break
      else
      begin
        Result := False;
        Exit;
      end;
    end;
  end;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if WizardSilent then
    Exit;

  if CurPageID = wpReady then
    Result := PromptCloseAudioHostsLoop(WizardIsTaskSelected('installvst3'), False);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Locked: String;
  Rc: Integer;
begin
  Result := '';
  if not WizardIsTaskSelected('installvst3') then
    Exit;

  while True do
  begin
    Locked := GetLockedVst3List();
    if Locked = '' then
      Break;

    if WizardSilent then
    begin
      Result := '旧版 VST3 插件正被宿主占用，静默安装中止。';
      Exit;
    end;

    Rc := MsgBox(
      '安装新插件前需要替换旧版 VST3 文件，但以下文件仍被占用：' + #13#10 +
      Locked + #13#10 + #13#10 +
      '• 点击「是」：一键自动关闭占用程序并重试' + #13#10 +
      '• 点击「否」：我已手动关闭，重新检测' + #13#10 +
      '• 点击「取消」：退出本次安装',
      mbError, MB_YESNOCANCEL);
    if Rc = IDYES then
      RunCheckOccupiers('Close', True, False)
    else if Rc = IDCANCEL then
    begin
      Result := '用户取消安装：请先关闭占用 VST3 插件的宿主软件后重试。';
      Exit;
    end;
  end;
end;

procedure InitializeWizard();
var
  LblBits, LblRate, LblNote: TNewStaticText;
  TopY: Integer;
begin
  InstallResultCode := -1;

  FormatPage := CreateCustomPage(
    wpSelectTasks,
    '音频默认格式配置',
    '请选择安装完成后 BaiZe 虚拟通道使用的初始位深与采样率'
  );

  TopY := ScaleY(8);

  LblBits := TNewStaticText.Create(FormatPage);
  LblBits.Parent := FormatPage.Surface;
  LblBits.Caption := '默认位深（Bit Depth）：';
  LblBits.Font.Style := [fsBold];
  LblBits.SetBounds(0, TopY, FormatPage.SurfaceWidth, ScaleY(18));
  TopY := TopY + ScaleY(24);

  Radio24Bit := TNewRadioButton.Create(FormatPage);
  Radio24Bit.Parent := FormatPage.Surface;
  Radio24Bit.Caption := '24-bit PCM（推荐：兼容性最佳，适合绝大多数直播与宿主）';
  Radio24Bit.Checked := True;
  Radio24Bit.SetBounds(ScaleX(12), TopY, FormatPage.SurfaceWidth - ScaleX(16), ScaleY(20));
  TopY := TopY + ScaleY(24);

  Radio32Bit := TNewRadioButton.Create(FormatPage);
  Radio32Bit.Parent := FormatPage.Surface;
  Radio32Bit.Caption := '32-bit PCM（高精度整数 PCM）';
  Radio32Bit.SetBounds(ScaleX(12), TopY, FormatPage.SurfaceWidth - ScaleX(16), ScaleY(20));
  TopY := TopY + ScaleY(36);

  LblRate := TNewStaticText.Create(FormatPage);
  LblRate.Parent := FormatPage.Surface;
  LblRate.Caption := '默认采样率（Sample Rate）：';
  LblRate.Font.Style := [fsBold];
  LblRate.SetBounds(0, TopY, FormatPage.SurfaceWidth, ScaleY(18));
  TopY := TopY + ScaleY(24);

  RateCombo := TNewComboBox.Create(FormatPage);
  RateCombo.Parent := FormatPage.Surface;
  RateCombo.Style := csDropDownList;
  RateCombo.SetBounds(ScaleX(12), TopY, ScaleX(280), ScaleY(24));
  RateCombo.Items.Add('48000 Hz (48 kHz) — 推荐标准');
  RateCombo.Items.Add('44100 Hz (44.1 kHz)');
  RateCombo.Items.Add('88200 Hz (88.2 kHz)');
  RateCombo.Items.Add('96000 Hz (96 kHz)');
  RateCombo.Items.Add('176400 Hz (176.4 kHz)');
  RateCombo.Items.Add('192000 Hz (192 kHz)');
  RateCombo.ItemIndex := 0;
  TopY := TopY + ScaleY(38);

  LblNote := TNewStaticText.Create(FormatPage);
  LblNote.Parent := FormatPage.Surface;
  LblNote.WordWrap := True;
  LblNote.Caption :=
    '说明：播放端 Play 1~4 与采集端 Mic 1~4 均支持 24/32-bit、44.1 ~ 192 kHz（推荐 48 kHz）。' + #13#10 +
    '安装完成后，随时可在桌面「白泽控制台 BaiZeControl」或「设置默认格式」中自行调整。';
  LblNote.SetBounds(ScaleX(12), TopY, FormatPage.SurfaceWidth - ScaleX(16), ScaleY(60));
end;

function UpdateReadyMemo(Space, NewLine, MemoUserInfoInfo, MemoDirInfo, MemoTypeInfo,
  MemoComponentsInfo, MemoGroupInfo, MemoTasksInfo: String): String;
begin
  Result := '';
  if MemoDirInfo <> '' then
    Result := Result + MemoDirInfo + NewLine + NewLine;
  if MemoTasksInfo <> '' then
    Result := Result + MemoTasksInfo + NewLine + NewLine;
  Result := Result + '音频默认格式：' + NewLine +
    Space + IntToStr(GetSelectedBits()) + '-bit PCM / ' + IntToStr(GetSelectedRate()) + ' Hz';
end;

procedure BackupPreviousInstall;
var
  BDir, AppDir, VstDir: String;
  Rc: Integer;
begin
  BDir := ExpandConstant('{tmp}\baize_prev');
  if DirExists(BDir) then
    DelTree(BDir, True, True, True);
  ForceDirectories(BDir);
  AppDir := ExpandConstant('{app}');
  VstDir := ExpandConstant('{commoncf64}\VST3\BaiZeAudio');
  HadPreviousInstall := DirExists(AppDir) or DirExists(VstDir) or
    RegKeyExists(HKLM, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{B5A3E7F1-2C4D-4E8A-9B6F-1D2C3A4B5C6D}_is1');
  if DirExists(AppDir) then
    Exec('robocopy.exe', '"' + AppDir + '" "' + BDir + '\app" /E /NFL /NDL /NJH /NJS /NP', '', SW_HIDE, ewWaitUntilTerminated, Rc);
  if DirExists(VstDir) then
    Exec('robocopy.exe', '"' + VstDir + '" "' + BDir + '\vst3" /E /NFL /NDL /NJH /NJS /NP', '', SW_HIDE, ewWaitUntilTerminated, Rc);
  if RegKeyExists(HKLM, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{B5A3E7F1-2C4D-4E8A-9B6F-1D2C3A4B5C6D}_is1') then
    Exec('reg.exe', 'export "HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\{B5A3E7F1-2C4D-4E8A-9B6F-1D2C3A4B5C6D}_is1" "' + BDir + '\uninstall.reg" /y', '', SW_HIDE, ewWaitUntilTerminated, Rc);
end;

procedure RestorePreviousInstall;
var
  BDir, AppDir, VstDir: String;
  Rc: Integer;
begin
  BDir := ExpandConstant('{tmp}\baize_prev');
  AppDir := ExpandConstant('{app}');
  VstDir := ExpandConstant('{commoncf64}\VST3\BaiZeAudio');
  if DirExists(BDir + '\app') then
  begin
    DelTree(AppDir, True, True, True);
    Exec('robocopy.exe', '"' + BDir + '\app" "' + AppDir + '" /E /NFL /NDL /NJH /NJS /NP', '', SW_HIDE, ewWaitUntilTerminated, Rc);
  end;
  if DirExists(BDir + '\vst3') then
  begin
    DelTree(VstDir, True, True, True);
    ForceDirectories(ExpandConstant('{commoncf64}\VST3'));
    Exec('robocopy.exe', '"' + BDir + '\vst3" "' + VstDir + '" /E /NFL /NDL /NJH /NJS /NP', '', SW_HIDE, ewWaitUntilTerminated, Rc);
  end;
  if FileExists(BDir + '\uninstall.reg') then
    Exec('reg.exe', 'import "' + BDir + '\uninstall.reg"', '', SW_HIDE, ewWaitUntilTerminated, Rc);
end;

procedure CleanupFailedInstall;
begin
  // P0-10: if a previous working installation existed, restore it instead of
  // deleting the user's VST3/app/uninstall entry and leaving the new driver
  // package orphaned in the DriverStore.
  if HadPreviousInstall then
  begin
    RestorePreviousInstall;
    Exit;
  end;
  if WizardIsTaskSelected('installvst3') then
  begin
    DelTree(ExpandConstant('{commoncf64}\VST3\BaiZeAudio'), True, True, True);
    DelTree(ExpandConstant('{commoncf64}\VST3\WDM-TO-VST.vst3'), True, True, True);
    DelTree(ExpandConstant('{commoncf64}\VST3\VST-TO-WDM.vst3'), True, True, True);
  end;
  DeleteFile(ExpandConstant('{autodesktop}\白泽控制台 BaiZeControl.lnk'));
  DeleteFile(ExpandConstant('{autoprograms}\BaiZe Audio\白泽控制台 BaiZeControl.lnk'));
  DeleteFile(ExpandConstant('{autoprograms}\BaiZe Audio\卸载 BaiZe WDM 套装.lnk'));
  RemoveDir(ExpandConstant('{autoprograms}\BaiZe Audio'));
  DelTree(ExpandConstant('{app}'), True, True, True);
  // Remove the Add/Remove Programs entry created for this failed install.
  RegDeleteKeyIncludingSubkeys(HKLM,
    'Software\Microsoft\Windows\CurrentVersion\Uninstall\{B5A3E7F1-2C4D-4E8A-9B6F-1D2C3A4B5C6D}_is1');
end;

procedure RunInstall;
var
  Params: String;
  BitsVal, RateVal: Integer;
begin
  BitsVal := GetSelectedBits();
  RateVal := GetSelectedRate();
  Params := '-NoProfile -ExecutionPolicy Bypass -File "' +
            ExpandConstant('{app}\install_driver.ps1') +
            '" -AppDir "' + ExpandConstant('{app}') +
            '" -Bits ' + IntToStr(BitsVal) +
            ' -Rate ' + IntToStr(RateVal);

  if Exec(GetPowerShell64(), Params, '', SW_HIDE, ewWaitUntilTerminated, InstallResultCode) then
  begin
    if InstallResultCode = 0 then
    begin
      if not WizardSilent then
        MsgBox('BaiZe Audio WDM 虚拟音频套装安装完成！' + #13#10 + #13#10 +
               '已配置的默认格式：' + IntToStr(BitsVal) + '-bit PCM / ' + IntToStr(RateVal) + ' Hz' + #13#10 +
               '声音设置中应已出现 8 个端点（Play 1~4 / Mic 1~4）。' + #13#10 +
               '注：当前为测试签名驱动，桌面右下角显示“测试模式”水印属正常现象。',
               mbInformation, MB_OK);
    end
    else if InstallResultCode = 2 then
    begin
      if not WizardSilent then
        MsgBox('需要【重启电脑】使驱动/测试签名生效！' + #13#10 + #13#10 +
               '• 若是升级覆盖旧版驱动：直接重启电脑即可生效，重启后打开「白泽控制台」核对。' + #13#10 +
               '• 若是首次开启“测试签名模式”：重启电脑后再运行一次本安装程序即可。',
               mbInformation, MB_OK);
    end
    else
    begin
      if InstallResultCode = 3 then
        MsgBox('检测到系统开启了 Secure Boot（安全启动），测试签名模式无法启用。' + #13#10 + #13#10 +
               '请进入电脑 BIOS/UEFI 关闭 Secure Boot 后重试（或等待后续微软正式签名版）。',
               mbError, MB_OK)
      else
        MsgBox('驱动安装失败（退出码 ' + IntToStr(InstallResultCode) + '）。' + #13#10 +
               '详细日志见 %TEMP%\baize_setup_install.log。',
               mbError, MB_OK);
      CleanupFailedInstall;
    end;
  end
  else
  begin
    MsgBox('无法启动 PowerShell 安装脚本，请以管理员身份运行本安装程序。', mbError, MB_OK);
    CleanupFailedInstall;
  end;
  DelTree(ExpandConstant('{tmp}\baize_prev'), True, True, True);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  KillRc: Integer;
begin
  if CurStep = ssInstall then
  begin
    Exec('taskkill.exe', '/F /IM BaiZeControl.exe', '', SW_HIDE, ewWaitUntilTerminated, KillRc);
    // P0-10: snapshot the previous install BEFORE removing/replacing files so a
    // failed driver install can roll back to the working version.
    BackupPreviousInstall;
    if WizardIsTaskSelected('installvst3') then
    begin
      DelTree(ExpandConstant('{commoncf64}\VST3\BaiZeAudio'), True, True, True);
      DelTree(ExpandConstant('{commoncf64}\VST3\WDM-TO-VST.vst3'), True, True, True);
      DelTree(ExpandConstant('{commoncf64}\VST3\VST-TO-WDM.vst3'), True, True, True);
    end;
  end
  else if CurStep = ssPostInstall then
    RunInstall;
end;

function InitializeUninstall(): Boolean;
begin
  UninstallResultCode := -1;
  Result := True;
  if UninstallSilent then
    Exit;

  Result := PromptCloseAudioHostsLoop(True, True);
end;

function UninstallNeedRestart(): Boolean;
begin
  Result := (UninstallResultCode = 2);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  KillRc: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    Exec('taskkill.exe', '/F /IM BaiZeControl.exe', '', SW_HIDE, ewWaitUntilTerminated, KillRc);
    if not Exec(GetPowerShell64(),
                '-NoProfile -ExecutionPolicy Bypass -File "' + ExpandConstant('{app}\uninstall_driver.ps1') + '" -AppDir "' + ExpandConstant('{app}') + '"',
                '', SW_HIDE, ewWaitUntilTerminated, UninstallResultCode) then
      MsgBox('无法启动卸载脚本，部分驱动或计划任务可能残留。', mbError, MB_OK)
    else if (UninstallResultCode <> 0) and (UninstallResultCode <> 2) then
      MsgBox('驱动卸载未完全成功（退出码 ' + IntToStr(UninstallResultCode) + '），详情见 %TEMP%\baize_setup_uninstall.log，请重启后检查设备管理器。', mbError, MB_OK);
  end;
end;
