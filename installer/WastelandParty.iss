; WastelandParty installer (Inno Setup 6). Built by CI from installer\stage\ :
;   stage\Data\F4SE\Plugins\WastelandParty.dll, .pdb, WastelandParty.ini
;   stage\Data\WastelandParty.esl
;
; What it does, so a player needs no mod manager and no manual steps:
;  - finds Fallout 4 (the game's registry entry, then every Steam library);
;  - installs the mod's files into Data and enables WastelandParty.esl in plugins.txt;
;  - sets bAlwaysActive=1 so the game keeps running when alt-tabbed during co-op;
;  - installs WastelandPartyLauncher.exe next to Fallout4.exe and puts it on the desktop.
;    The launcher checks F4SE, Address Library and High FPS Physics Fix against the game
;    version; their authors only allow downloading them from Nexus, so for each missing
;    one it opens the Nexus page and shows step-by-step install directions. It carries
;    its own copy of WastelandParty, keeps it installed, and starts the game through F4SE.

#ifndef AppVersion
  #define AppVersion "0.1.0"
#endif
#ifndef BuildTime
  #define BuildTime ""
#endif

[Setup]
AppId={{7C0B5C3E-4E7A-4E52-9D4E-57A57E1A9C01}
AppName=WastelandParty (Fallout 4 Co-op)
AppVersion={#AppVersion}
AppPublisher=WastelandParty contributors
DefaultDirName={code:GuessGameDir}
AppendDefaultDirName=no
DirExistsWarning=no
DisableProgramGroupPage=yes
DisableReadyMemo=no
PrivilegesRequired=admin
WizardStyle=modern
OutputDir=output
OutputBaseFilename=WastelandParty-Setup
Compression=lzma2
SolidCompression=yes
UninstallFilesDir={app}\Data\F4SE\Plugins\WastelandParty-uninstall
UninstallDisplayName=WastelandParty (Fallout 4 Co-op)
LicenseFile=..\LICENSE
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
UsedUserAreasWarning=no

[Messages]
SelectDirLabel3=Setup found this Fallout 4 folder. If it is wrong, choose the folder that contains Fallout4.exe.
SelectDirBrowseLabel=To continue, click Next.

[Tasks]
Name: "desktopicon"; Description: "Desktop shortcut: Fallout 4 Co-op (the launcher: checks the requirements, then starts the game through F4SE)"
Name: "alwaysactive"; Description: "Keep the game running when you alt-tab (needed for co-op)"

[Files]
Source: "stage\Data\F4SE\Plugins\WastelandParty.dll"; DestDir: "{app}\Data\F4SE\Plugins"; Flags: ignoreversion
Source: "stage\Data\F4SE\Plugins\WastelandParty.pdb"; DestDir: "{app}\Data\F4SE\Plugins"; Flags: ignoreversion skipifsourcedoesntexist
Source: "stage\Data\F4SE\Plugins\WastelandParty.ini"; DestDir: "{app}\Data\F4SE\Plugins"; Flags: ignoreversion; BeforeInstall: BackupIni
Source: "stage\Data\WastelandParty.esl"; DestDir: "{app}\Data"; Flags: ignoreversion
Source: "stage\WastelandPartyLauncher.exe"; DestDir: "{app}"; Flags: ignoreversion

[UninstallDelete]
Type: files; Name: "{app}\Data\F4SE\Plugins\WastelandParty.version"

[INI]
Filename: "{userdocs}\My Games\Fallout4\Fallout4Custom.ini"; Section: "General"; Key: "bAlwaysActive"; String: "1"; Tasks: alwaysactive

[Icons]
Name: "{autodesktop}\Fallout 4 Co-op"; Filename: "{app}\WastelandPartyLauncher.exe"; WorkingDir: "{app}"; IconFilename: "{app}\Fallout4.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\WastelandPartyLauncher.exe"; WorkingDir: "{app}"; Description: "Open the launcher (checks F4SE, Address Library and High FPS Physics Fix)"; Flags: postinstall nowait skipifsilent runasoriginaluser

[Code]
{ ---------- finding the game ---------- }

function IsGameDir(const Dir: String): Boolean;
begin
  Result := (Dir <> '') and FileExists(AddBackslash(Dir) + 'Fallout4.exe');
end;

{ Every "path" line of Steam's libraryfolders.vdf, e.g.  "path"  "D:\\SteamLibrary" }
function SteamLibraryGameDir(): String;
var
  SteamDir, Vdf, Line, P: String;
  Lines: TArrayOfString;
  I, Q1, Q2: Integer;
begin
  Result := '';
  if not RegQueryStringValue(HKCU, 'Software\Valve\Steam', 'SteamPath', SteamDir) then
    if not RegQueryStringValue(HKLM32, 'SOFTWARE\Valve\Steam', 'InstallPath', SteamDir) then
      SteamDir := ExpandConstant('{commonpf32}\Steam');
  StringChangeEx(SteamDir, '/', '\', True);
  if IsGameDir(AddBackslash(SteamDir) + 'steamapps\common\Fallout 4') then begin
    Result := AddBackslash(SteamDir) + 'steamapps\common\Fallout 4';
    exit;
  end;
  Vdf := AddBackslash(SteamDir) + 'steamapps\libraryfolders.vdf';
  if not LoadStringsFromFile(Vdf, Lines) then exit;
  for I := 0 to GetArrayLength(Lines) - 1 do begin
    Line := Trim(Lines[I]);
    if Pos('"path"', Lowercase(Line)) = 1 then begin
      { "path"<tabs>"D:\\SteamLibrary" : the value is between the 3rd and 4th quote }
      P := Copy(Line, 7, Length(Line));
      Q1 := Pos('"', P);
      if Q1 > 0 then begin
        P := Copy(P, Q1 + 1, Length(P));
        Q2 := Pos('"', P);
        if Q2 > 0 then begin
          P := Copy(P, 1, Q2 - 1);
          StringChangeEx(P, '\\', '\', True);
          if IsGameDir(AddBackslash(P) + 'steamapps\common\Fallout 4') then begin
            Result := AddBackslash(P) + 'steamapps\common\Fallout 4';
            exit;
          end;
        end;
      end;
    end;
  end;
end;

function GuessGameDir(Param: String): String;
var
  Dir: String;
begin
  if RegQueryStringValue(HKLM32, 'SOFTWARE\Bethesda Softworks\Fallout4', 'Installed Path', Dir) and IsGameDir(Dir) then
    Result := RemoveBackslashUnlessRoot(Dir)
  else begin
    Result := SteamLibraryGameDir();
    if Result = '' then
      Result := ExpandConstant('{commonpf32}\Steam\steamapps\common\Fallout 4');
  end;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if (CurPageID = wpSelectDir) and not IsGameDir(WizardDirValue()) then begin
    MsgBox('Fallout4.exe is not in this folder. Choose your Fallout 4 folder (for example D:\SteamLibrary\steamapps\common\Fallout 4).',
      mbError, MB_OK);
    Result := False;
  end;
end;

{ ---------- installing ---------- }

procedure BackupIni();
var
  Ini: String;
begin
  Ini := ExpandConstant('{app}\Data\F4SE\Plugins\WastelandParty.ini');
  if FileExists(Ini) then FileCopy(Ini, Ini + '.bak', False);
end;

{ Turns WastelandParty.esl on for players who don't use a mod manager }
procedure EnablePlugin();
var
  Path: String;
  Lines: TArrayOfString;
  I, N: Integer;
  L: String;
begin
  Path := ExpandConstant('{localappdata}\Fallout4\plugins.txt');
  if not LoadStringsFromFile(Path, Lines) then SetArrayLength(Lines, 0);
  N := GetArrayLength(Lines);
  for I := 0 to N - 1 do begin
    L := Lowercase(Trim(Lines[I]));
    if (L = 'wastelandparty.esl') or (L = '*wastelandparty.esl') then begin
      Lines[I] := '*WastelandParty.esl';
      SaveStringsToFile(Path, Lines, False);
      exit;
    end;
  end;
  SetArrayLength(Lines, N + 1);
  Lines[N] := '*WastelandParty.esl';
  ForceDirectories(ExtractFileDir(Path));
  SaveStringsToFile(Path, Lines, False);
end;

{ The launcher compares this with the newest release when it checks for updates }
procedure WriteVersion();
begin
  { line 1: version, line 2: commit time (UTC), which the launcher uses to order builds }
  SaveStringToFile(ExpandConstant('{app}\Data\F4SE\Plugins\WastelandParty.version'), '{#AppVersion}' + #13#10 + '{#BuildTime}', False);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then begin
    EnablePlugin();
    WriteVersion();
  end;
end;
