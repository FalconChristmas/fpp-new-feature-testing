; The installer of FPP for Windows (Inno Setup 6), compiled by build-app.ps1:
;   ISCC /DAppDir=<the app's folder> /DAppVersion=<version> FPP.iss
;
; With /DSIGN and a sign tool named "trusted" given to ISCC, Setup, the
; uninstaller and FPP's own programs are signed.

[Setup]
AppId={{8C5B0F0E-6B0B-4B53-9D8E-0B8C6F4C7A51}
AppName=FPP
AppVerName=FPP {#AppVersion}
AppVersion={#AppVersion}
AppPublisher=Falcon Christmas
AppPublisherURL=https://github.com/FalconChristmas/fpp
DefaultDirName={autopf}\FPP
DisableProgramGroupPage=yes
DisableDirPage=auto
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; What the libraries need
MinVersion=10.0.17763
SetupIconFile=FPP.ico
UninstallDisplayIcon={app}\FPP.exe
UninstallDisplayName=FPP (Falcon Player)
WizardStyle=modern
Compression=lzma2/max
SolidCompression=yes
OutputBaseFilename=FPP-Setup-{#AppVersion}
; FPP.exe --quit below ends FPP properly instead
CloseApplications=no
#ifdef SIGN
SignTool=trusted
#endif

[Tasks]
Name: "firewall"; Description: "Let other players and devices on this &network reach FPP (Windows Firewall)"
Name: "desktopicon"; Description: "Create a &desktop shortcut"; Flags: unchecked

[InstallDelete]
; A file a new version no longer has must not stay behind
Type: filesandordirs; Name: "{app}\fpp"
Type: filesandordirs; Name: "{app}\bin"
Type: filesandordirs; Name: "{app}\gstreamer"
Type: filesandordirs; Name: "{app}\php"

[Files]
#ifdef SIGN
Source: "{#AppDir}\FPP.exe"; DestDir: "{app}"; Flags: ignoreversion signonce
Source: "{#AppDir}\fpp\src\*.exe"; DestDir: "{app}\fpp\src"; Flags: ignoreversion signonce
#endif
Source: "{#AppDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\FPP"; Filename: "{app}\FPP.exe"; Comment: "Falcon Player"
Name: "{autodesktop}\FPP"; Filename: "{app}\FPP.exe"; Tasks: desktopicon

[Run]
; Only from the local network, on whatever kind of network Windows takes it for:
; a home network is often "Public".  Without a rule Windows asks at the first
; start, once for each program.
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""FPP"" dir=in action=allow program=""{app}\fpp\src\fpp-frontdoor.exe"" remoteip=localsubnet profile=any"; Flags: runhidden; Tasks: firewall
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""FPP"" dir=in action=allow program=""{app}\fpp\src\fppd.exe"" remoteip=localsubnet profile=any"; Flags: runhidden; Tasks: firewall
Filename: "{app}\FPP.exe"; Description: "Start FPP"; Flags: postinstall nowait skipifsilent runasoriginaluser

[UninstallRun]
Filename: "{app}\FPP.exe"; Parameters: "--quit"; Flags: runhidden; RunOnceId: "quit"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""FPP"" program=""{app}\fpp\src\fpp-frontdoor.exe"""; Flags: runhidden; RunOnceId: "fw1"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""FPP"" program=""{app}\fpp\src\fppd.exe"""; Flags: runhidden; RunOnceId: "fw2"

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "FPP"; Flags: uninsdeletevalue dontcreatekey

[Code]
// Ends the FPP that runs before its files are replaced, and clears its old
// firewall rules, which are added again if still wanted.
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Code: Integer;
  Old: String;
begin
  Result := '';
  Old := ExpandConstant('{app}\FPP.exe');
  if FileExists(Old) then begin
    if not Exec(Old, '--quit', '', SW_HIDE, ewWaitUntilTerminated, Code) or (Code <> 0) then
      Result := 'FPP is running and did not stop. Quit it from its icon in the notification area, then try again.';
    Exec(ExpandConstant('{sys}\netsh.exe'), 'advfirewall firewall delete rule name="FPP" program="' + ExpandConstant('{app}\fpp\src\fpp-frontdoor.exe') + '"', '', SW_HIDE, ewWaitUntilTerminated, Code);
    Exec(ExpandConstant('{sys}\netsh.exe'), 'advfirewall firewall delete rule name="FPP" program="' + ExpandConstant('{app}\fpp\src\fppd.exe') + '"', '', SW_HIDE, ewWaitUntilTerminated, Code);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if (CurUninstallStep = usPostUninstall) and not UninstallSilent() then
    MsgBox('FPP was removed. Your shows, settings and media are still in the FPP folder of your local app data (' +
      ExpandConstant('{localappdata}\FPP') + '); delete it if you no longer need them.', mbInformation, MB_OK);
end;
