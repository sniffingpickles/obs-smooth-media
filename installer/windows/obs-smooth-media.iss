; Smooth Media Source installer.
;
; Installed OBS: the plugin goes to C:\ProgramData\obs-studio\plugins\
; obs-smooth-media, where OBS 33 and newer load obs-smooth-media.dll and OBS
; 30 to 32 load bin\64bit\obs-smooth-media.dll (the same loader). OBS updates
; never touch that folder, and copies an older installer put in the OBS
; folder are removed so OBS doesn't load two.
;
; Portable OBS (portable_mode.txt in its folder): the plugin goes into that
; OBS folder, in both the OBS 33 layout (plugins\) and the older one
; (obs-plugins\64bit, data\obs-plugins\). OBS 33 loads the first and skips
; the second.
;
; The loader picks the plugin build matching the FFmpeg of the running OBS,
; so the install keeps working across OBS updates.

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef StageDir
  #define StageDir "..\..\artifact\plugin\obs-smooth-media"
#endif

#define PluginName "obs-smooth-media"
#define ProjectUrl "https://github.com/sniffingpickles/obs-smooth-media"

#ifdef LabTest
  ; a separate identity for test installs next to a real one
  #define AppName "Smooth Media Source Lab"
  #define AppGuid "{{6B1C7E62-3E0B-4C53-9F59-5B8B0C1E7A11}"
  #define RegKey "Software\Smooth Media Source Lab"
#else
  #define AppName "Smooth Media Source"
  #define AppGuid "{{ECA73846-A722-40C3-BCEF-B71DA66269A9}"
  #define RegKey "Software\Smooth Media Source"
#endif

[Setup]
AppId={#AppGuid}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=IRLhosting
AppPublisherURL={#ProjectUrl}
AppSupportURL={#ProjectUrl}/issues
AppUpdatesURL={#ProjectUrl}/releases
DefaultDirName={code:GetDefaultObsDirectory}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
DisableDirPage=auto
UsePreviousAppDir=yes
DirExistsWarning=no
AppendDefaultDirName=no
LicenseFile=..\..\LICENSE
OutputDir=..\..\installer-output
OutputBaseFilename={#PluginName}-windows-x64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=yes
RestartApplications=no
UninstallDisplayName={#AppName}
UninstallDisplayIcon={app}\bin\64bit\obs64.exe
VersionInfoVersion={#AppVersion}
#ifdef LabTest
; no Apps entry and no Start menu group on the test machine
CreateUninstallRegKey=no
DisableStartupPrompt=yes
#endif

[Messages]
SelectDirLabel3=Smooth Media Source works with OBS Studio 32 or newer. Setup found your OBS folder below; change it only for a portable OBS.
SelectDirBrowseLabel=Click Next to continue. To choose a portable OBS, click Browse and select the folder that contains bin\64bit\obs64.exe.
FinishedHeadingLabel=Smooth Media Source is ready
FinishedLabelNoIcons=Start OBS Studio and add a Smooth Media Source to a scene. Your existing Smooth Media sources keep all their settings.
FinishedLabel=Start OBS Studio and add a Smooth Media Source to a scene. Your existing Smooth Media sources keep all their settings.

[InstallDelete]
; copies an older installer or a manual install put in the OBS folder
Type: files; Name: "{app}\obs-plugins\64bit\{#PluginName}.dll"; Check: not IsPortable
Type: files; Name: "{app}\obs-plugins\64bit\{#PluginName}.pdb"; Check: not IsPortable
Type: filesandordirs; Name: "{app}\data\obs-plugins\{#PluginName}"; Check: not IsPortable
; plugin builds of an earlier version
Type: filesandordirs; Name: "{commonappdata}\obs-studio\plugins\{#PluginName}\data\bin"; Check: not IsPortable
Type: filesandordirs; Name: "{app}\plugins\{#PluginName}\data\bin"; Check: IsPortable
Type: filesandordirs; Name: "{app}\data\obs-plugins\{#PluginName}\bin"; Check: IsPortable

[Files]
; installed OBS
Source: "{#StageDir}\*"; DestDir: "{commonappdata}\obs-studio\plugins\{#PluginName}"; Flags: ignoreversion recursesubdirs createallsubdirs; Check: not IsPortable
; portable OBS 33 and newer
Source: "{#StageDir}\{#PluginName}.dll"; DestDir: "{app}\plugins\{#PluginName}"; Flags: ignoreversion; Check: IsPortable
Source: "{#StageDir}\data\*"; DestDir: "{app}\plugins\{#PluginName}\data"; Flags: ignoreversion recursesubdirs createallsubdirs; Check: IsPortable
; portable OBS 32
Source: "{#StageDir}\{#PluginName}.dll"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion; Check: IsPortable
Source: "{#StageDir}\data\*"; DestDir: "{app}\data\obs-plugins\{#PluginName}"; Flags: ignoreversion recursesubdirs createallsubdirs; Check: IsPortable

[UninstallDelete]
Type: dirifempty; Name: "{commonappdata}\obs-studio\plugins\{#PluginName}\bin\64bit"
Type: dirifempty; Name: "{commonappdata}\obs-studio\plugins\{#PluginName}\bin"
Type: dirifempty; Name: "{commonappdata}\obs-studio\plugins\{#PluginName}"

[Registry]
Root: HKLM; Subkey: "{#RegKey}"; ValueType: string; ValueName: "Version"; ValueData: "{#AppVersion}"; Flags: uninsdeletekey
Root: HKLM; Subkey: "{#RegKey}"; ValueType: string; ValueName: "ObsPath"; ValueData: "{app}"
Root: HKLM; Subkey: "{#RegKey}"; ValueType: string; ValueName: "PluginPath"; ValueData: "{code:GetPluginDataDir}"

#ifndef LabTest
[Icons]
Name: "{group}\Check for updates"; Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoLogo -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File ""{code:GetPluginDataDir}\update.ps1"""; WorkingDir: "{code:GetPluginDataDir}"
Name: "{group}\Uninstall {#AppName}"; Filename: "{uninstallexe}"
#endif

[Run]
Filename: "{app}\bin\64bit\obs64.exe"; WorkingDir: "{app}\bin\64bit"; Description: "Start OBS Studio"; Flags: postinstall nowait skipifsilent runasoriginaluser; Check: ObsFound

[Code]
function IsObsDirectory(const Directory: String): Boolean;
begin
  Result := FileExists(AddBackslash(Directory) + 'bin\64bit\obs64.exe');
end;

function IsPortableDirectory(const Directory: String): Boolean;
var
  Base: String;
begin
  Base := AddBackslash(Directory);
  Result := FileExists(Base + 'portable_mode.txt') or
    FileExists(Base + 'obs_portable_mode.txt') or
    FileExists(Base + 'portable_mode') or
    FileExists(Base + 'obs_portable_mode');
end;

function IsPortable: Boolean;
begin
  Result := IsPortableDirectory(ExpandConstant('{app}'));
end;

function ObsFound: Boolean;
begin
  Result := IsObsDirectory(ExpandConstant('{app}'));
end;

function GetPluginDataDir(Param: String): String;
begin
  if IsPortable then
    Result := ExpandConstant('{app}\plugins\{#PluginName}\data')
  else
    Result := ExpandConstant('{commonappdata}\obs-studio\plugins\{#PluginName}\data');
end;

function GetObsMajorVersion(const Directory: String): Integer;
var
  VersionMS, VersionLS: Cardinal;
begin
  Result := 0;
  if GetVersionNumbers(AddBackslash(Directory) + 'bin\64bit\obs64.exe',
    VersionMS, VersionLS) then
    Result := VersionMS shr 16;
end;

{ FFmpeg builds included: see stage-windows-plugin.ps1 and the loader }
function HasSupportedFfmpeg(const Directory: String): Boolean;
var
  Bin: String;
begin
  Bin := AddBackslash(Directory) + 'bin\64bit\';
  Result := FileExists(Bin + 'avformat-62.dll') or
    FileExists(Bin + 'avformat-61.dll');
end;

function GetDefaultObsDirectory(Param: String): String;
var
  Directory: String;
begin
  if RegQueryStringValue(HKLM64, 'Software\OBS Studio', '', Directory) and
     IsObsDirectory(Directory) then
  begin
    Result := Directory;
    Exit;
  end;

  if RegQueryStringValue(HKLM32, 'Software\OBS Studio', '', Directory) and
     IsObsDirectory(Directory) then
  begin
    Result := Directory;
    Exit;
  end;

  Result := ExpandConstant('{autopf}\obs-studio');
  if IsObsDirectory(Result) then
    Exit;

  { OBS from Steam, in Steam's main library }
  if RegQueryStringValue(HKLM32, 'Software\Valve\Steam', 'InstallPath', Directory) and
     IsObsDirectory(AddBackslash(Directory) + 'steamapps\common\OBS Studio') then
  begin
    Result := AddBackslash(Directory) + 'steamapps\common\OBS Studio';
    Exit;
  end;
  if RegQueryStringValue(HKCU, 'Software\Valve\Steam', 'SteamPath', Directory) then
  begin
    StringChangeEx(Directory, '/', '\', True);
    if IsObsDirectory(AddBackslash(Directory) + 'steamapps\common\OBS Studio') then
      Result := AddBackslash(Directory) + 'steamapps\common\OBS Studio';
  end;
end;

{ An OBS that would load the plugin: for a portable install the one in that
  folder, otherwise any. }
function FindRunningObs(const PortableFolder: String): Boolean;
var
  Locator, Service, Processes, Process: Variant;
  I: Integer;
  Path, Prefix: String;
begin
  Result := False;
  try
    Locator := CreateOleObject('WbemScripting.SWbemLocator');
    Service := Locator.ConnectServer('.', 'root\CIMV2');
    Processes := Service.ExecQuery(
      'SELECT ExecutablePath FROM Win32_Process WHERE Name = ''obs64.exe''');
    Prefix := Lowercase(AddBackslash(PortableFolder));
    for I := 0 to Processes.Count - 1 do
    begin
      if PortableFolder = '' then
      begin
        Result := True;
        Exit;
      end;
      Process := Processes.ItemIndex(I);
      if not VarIsNull(Process.ExecutablePath) then
      begin
        Path := Process.ExecutablePath;
        Path := Lowercase(Path);
        if Copy(Path, 1, Length(Prefix)) = Prefix then
        begin
          Result := True;
          Exit;
        end;
      end;
    end;
  except
    Log('Could not check for a running OBS: ' + GetExceptionMessage);
  end;
end;

function ObsRunningForApp: Boolean;
begin
  if IsPortable then
    Result := FindRunningObs(ExpandConstant('{app}'))
  else
    Result := FindRunningObs('');
end;

{ Waits for OBS to close; False when the user gives up or Setup is silent. }
function WaitForObsToClose: Boolean;
begin
  Result := True;
  while ObsRunningForApp do
  begin
    if WizardSilent then
    begin
      Log('OBS Studio is running; not installing.');
      Result := False;
      Exit;
    end;
    if MsgBox('OBS Studio is running.' + #13#10#13#10 +
      'Finish your stream if you are live, close OBS, then click Retry.',
      mbInformation, MB_RETRYCANCEL) <> IDRETRY then
    begin
      Result := False;
      Exit;
    end;
  end;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if (CurPageID = wpSelectDir) and not IsObsDirectory(WizardDirValue) then
  begin
    MsgBox('That folder does not contain OBS Studio.' + #13#10#13#10 +
      'Choose the OBS folder that contains bin\64bit\obs64.exe.',
      mbError, MB_OK);
    Result := False;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  App: String;
  Major: Integer;
begin
  Result := '';
  App := ExpandConstant('{app}');
  if not IsObsDirectory(App) then
  begin
    Result := 'OBS Studio was not found in ' + App + '. Run Setup again and choose the OBS folder that contains bin\64bit\obs64.exe.';
    Exit;
  end;
#ifdef LabTest
  if not IsPortable then
  begin
    Result := 'The lab test installer only installs into a portable OBS.';
    Exit;
  end;
#endif
  Major := GetObsMajorVersion(App);
  if (Major > 0) and (Major < 32) then
  begin
    Result := 'Smooth Media Source needs OBS Studio 32 or newer. Update OBS first, then run Setup again.';
    Exit;
  end;
  if not HasSupportedFfmpeg(App) then
  begin
    Log('This OBS ships an FFmpeg the plugin builds do not cover.');
    if not WizardSilent then
      if MsgBox('This OBS is newer than this version of Smooth Media Source supports.' + #13#10#13#10 +
        'Setup can install it anyway: your Smooth Media sources keep their settings and show how to update. Continue?',
        mbConfirmation, MB_YESNO) <> IDYES then
      begin
        Result := 'Installation cancelled.';
        Exit;
      end;
  end;
  if not WaitForObsToClose then
    Result := 'Close OBS Studio, then run Setup again.';
end;

function InitializeUninstall: Boolean;
var
  Folder: String;
begin
  Result := True;
  Folder := ExpandConstant('{app}');
  while (IsPortableDirectory(Folder) and FindRunningObs(Folder)) or
    ((not IsPortableDirectory(Folder)) and FindRunningObs('')) do
  begin
    if UninstallSilent then
    begin
      Result := False;
      Exit;
    end;
    if MsgBox('OBS Studio is running. Close OBS, then click Retry.',
      mbInformation, MB_RETRYCANCEL) <> IDRETRY then
    begin
      Result := False;
      Exit;
    end;
  end;
end;
