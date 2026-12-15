; WastelandParty installer (Inno Setup 6). Built by CI from installer\stage\ :
;   stage\Data\F4SE\Plugins\WastelandParty.dll, .pdb, WastelandParty.ini
;   stage\Data\WastelandParty.esl
;
; What it does, so a player needs no mod manager and no manual steps:
;  - finds Fallout 4 (the game's registry entry, then every Steam library);
;  - installs the mod's files into Data and enables WastelandParty.esl in plugins.txt;
;  - sets bAlwaysActive=1 so the game keeps running when alt-tabbed during co-op;
;  - checks for F4SE and Address Library. Their authors don't allow re-uploading them,
;    so the installer opens their Nexus pages, and installs them from the Downloads
;    folder once the player has clicked Download there;
;  - adds a desktop shortcut that starts the game through F4SE.

#ifndef AppVersion
  #define AppVersion "0.1.0"
#endif

#define F4SEPage "https://www.nexusmods.com/fallout4/mods/42147?tab=files"
#define AddrLibPage "https://www.nexusmods.com/fallout4/mods/47327?tab=files"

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
Name: "desktopicon"; Description: "Desktop shortcut: Fallout 4 Co-op (starts the game through F4SE)"
Name: "alwaysactive"; Description: "Keep the game running when you alt-tab (needed for co-op)"

[Files]
Source: "stage\Data\F4SE\Plugins\WastelandParty.dll"; DestDir: "{app}\Data\F4SE\Plugins"; Flags: ignoreversion
Source: "stage\Data\F4SE\Plugins\WastelandParty.pdb"; DestDir: "{app}\Data\F4SE\Plugins"; Flags: ignoreversion skipifsourcedoesntexist
Source: "stage\Data\F4SE\Plugins\WastelandParty.ini"; DestDir: "{app}\Data\F4SE\Plugins"; Flags: ignoreversion; BeforeInstall: BackupIni
Source: "stage\Data\WastelandParty.esl"; DestDir: "{app}\Data"; Flags: ignoreversion

[INI]
Filename: "{userdocs}\My Games\Fallout4\Fallout4Custom.ini"; Section: "General"; Key: "bAlwaysActive"; String: "1"; Tasks: alwaysactive

[Icons]
Name: "{autodesktop}\Fallout 4 Co-op"; Filename: "{app}\f4se_loader.exe"; WorkingDir: "{app}"; IconFilename: "{app}\Fallout4.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\f4se_loader.exe"; WorkingDir: "{app}"; Description: "Start Fallout 4 with F4SE now"; Flags: postinstall nowait skipifsilent unchecked; Check: HasF4SE

[Code]
var
  ReqPage: TWizardPage;
  F4SELabel, AddrLabel, HintLabel: TNewStaticText;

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

{ ---------- requirements: F4SE and Address Library ---------- }

function GameDir(): String;
begin
  Result := AddBackslash(WizardDirValue());
end;

function AnyFile(const Pattern: String): Boolean;
var
  R: TFindRec;
begin
  Result := FindFirst(Pattern, R);
  if Result then FindClose(R);
end;

function HasF4SE(): Boolean;
begin
  Result := FileExists(GameDir() + 'f4se_loader.exe') and AnyFile(GameDir() + 'f4se_1_11_*.dll');
end;

function HasAddressLibrary(): Boolean;
begin
  Result := AnyFile(GameDir() + 'Data\F4SE\Plugins\version-1-11-*.bin');
end;

procedure RefreshRequirements();
begin
  if HasF4SE() then F4SELabel.Caption := 'F4SE (Script Extender): installed'
  else F4SELabel.Caption := 'F4SE (Script Extender): MISSING';
  if HasAddressLibrary() then AddrLabel.Caption := 'Address Library: installed'
  else AddrLabel.Caption := 'Address Library: MISSING';
end;

function DownloadsDir(): String;
begin
  Result := AddBackslash(GetEnv('USERPROFILE')) + 'Downloads\';
end;

{ The newest file in Downloads matching the pattern, or '' }
function NewestDownload(const Pattern: String): String;
var
  R: TFindRec;
  BestTime: Int64;
  T: Int64;
begin
  Result := '';
  BestTime := -1;
  if FindFirst(DownloadsDir() + Pattern, R) then begin
    try
      repeat
        T := Int64(R.LastWriteTime.dwHighDateTime) * 4294967296 + Int64(R.LastWriteTime.dwLowDateTime);
        if T > BestTime then begin
          BestTime := T;
          Result := DownloadsDir() + R.Name;
        end;
      until not FindNext(R);
    finally
      FindClose(R);
    end;
  end;
end;

function RunHidden(const Exe, Params: String): Boolean;
var
  Code: Integer;
begin
  Result := Exec(Exe, Params, '', SW_HIDE, ewWaitUntilTerminated, Code) and (Code = 0);
end;

{ Extracts a .7z or .zip with Windows' own tar.exe into a fresh temp folder }
function Extract(const Archive, Into: String): Boolean;
begin
  DelTree(Into, True, True, True);
  ForceDirectories(Into);
  Result := RunHidden(ExpandConstant('{sys}\tar.exe'), '-xf "' + Archive + '" -C "' + Into + '"');
end;

function CopyTree(const Src, Dst: String): Boolean;
begin
  ForceDirectories(Dst);
  Result := RunHidden(ExpandConstant('{sys}\xcopy.exe'), '"' + RemoveBackslash(Src) + '\*" "' + RemoveBackslash(Dst) + '\" /E /I /Y /Q');
end;

{ F4SE comes as f4se_0_07_09.7z with one folder f4se_0_07_09\ holding the loader, the dll and Data\ }
function InstallF4SEFrom(const Archive: String): Boolean;
var
  Tmp: String;
  R: TFindRec;
  Inner: String;
begin
  Result := False;
  Tmp := ExpandConstant('{tmp}\f4se');
  if not Extract(Archive, Tmp) then exit;
  Inner := '';
  if FindFirst(Tmp + '\f4se_*', R) then begin
    if (R.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0 then Inner := Tmp + '\' + R.Name;
    FindClose(R);
  end;
  if Inner = '' then Inner := Tmp;
  if not FileExists(Inner + '\f4se_loader.exe') then exit;
  Result := RunHidden(ExpandConstant('{sys}\xcopy.exe'), '"' + Inner + '\f4se_*.*" "' + RemoveBackslash(GameDir()) + '\" /Y /Q');
  if Result and DirExists(Inner + '\Data') then Result := CopyTree(Inner + '\Data', GameDir() + 'Data');
end;

{ Address Library's zip holds F4SE\Plugins\version-*.bin (sometimes under Data\) }
function InstallAddressLibraryFrom(const Archive: String): Boolean;
var
  Tmp: String;
begin
  Result := False;
  Tmp := ExpandConstant('{tmp}\addrlib');
  if not Extract(Archive, Tmp) then exit;
  if DirExists(Tmp + '\Data') then Result := CopyTree(Tmp + '\Data', GameDir() + 'Data')
  else if DirExists(Tmp + '\F4SE') then Result := CopyTree(Tmp, GameDir() + 'Data');
end;

procedure OpenPage(const Url: String);
var
  Code: Integer;
begin
  ShellExec('open', Url, '', '', SW_SHOWNORMAL, ewNoWait, Code);
end;

procedure GetF4SEClick(Sender: TObject);
begin
  OpenPage('{#F4SEPage}');
end;

procedure GetAddrClick(Sender: TObject);
begin
  OpenPage('{#AddrLibPage}');
end;

procedure FromDownloadsClick(Sender: TObject);
var
  A, Msg: String;
begin
  Msg := '';
  if not HasF4SE() then begin
    A := NewestDownload('f4se_0_07_*.7z');
    if A = '' then A := NewestDownload('*f4se*.7z');
    if A = '' then A := NewestDownload('*42147*.7z');
    if A = '' then Msg := Msg + 'No F4SE download (f4se_0_07_*.7z) found in Downloads.' + #13#10
    else if not InstallF4SEFrom(A) then
      Msg := Msg + 'Could not unpack ' + ExtractFileName(A) + '. Open it with 7-Zip and copy everything inside its f4se folder into the Fallout 4 folder.' + #13#10;
  end;
  if not HasAddressLibrary() then begin
    A := NewestDownload('Address Library*.zip');
    if A = '' then A := NewestDownload('*Address*Library*.zip');
    if A = '' then A := NewestDownload('*47327*.zip');
    if A = '' then Msg := Msg + 'No Address Library download (a .zip with "Address Library" in its name) found in Downloads.' + #13#10
    else if not InstallAddressLibraryFrom(A) then
      Msg := Msg + 'Could not unpack ' + ExtractFileName(A) + '.' + #13#10;
  end;
  RefreshRequirements();
  if Msg <> '' then MsgBox(Msg, mbInformation, MB_OK);
end;

procedure CheckAgainClick(Sender: TObject);
begin
  RefreshRequirements();
end;

function NewButton(const Caption: String; Top: Integer; OnClick: TNotifyEvent): TNewButton;
begin
  Result := TNewButton.Create(ReqPage);
  Result.Parent := ReqPage.Surface;
  Result.Caption := Caption;
  Result.Top := Top;
  Result.Width := ScaleX(260);
  Result.Height := ScaleY(26);
  Result.OnClick := OnClick;
end;

function NewLabel(const Caption: String; Top: Integer): TNewStaticText;
begin
  Result := TNewStaticText.Create(ReqPage);
  Result.Parent := ReqPage.Surface;
  Result.Caption := Caption;
  Result.Top := Top;
  Result.Width := ReqPage.SurfaceWidth;
  Result.WordWrap := True;
  Result.AutoSize := True;
end;

procedure InitializeWizard();
begin
  ReqPage := CreateCustomPage(wpSelectDir, 'Requirements',
    'The co-op mod needs F4SE and Address Library (both free, from Nexus Mods).');
  F4SELabel := NewLabel('', ScaleY(0));
  AddrLabel := NewLabel('', ScaleY(20));
  HintLabel := NewLabel('Their authors only allow downloading them from Nexus. For each one that is missing: ' +
    'click its button, then Manual Download on the page (for F4SE, the 1.11.x / 0.7.x build; for Address Library, ' +
    'the file for 1.11.x). When the files are in your Downloads folder, click Install from Downloads.', ScaleY(48));
  NewButton('1. Get F4SE (opens Nexus)', ScaleY(120), @GetF4SEClick);
  NewButton('2. Get Address Library (opens Nexus)', ScaleY(152), @GetAddrClick);
  NewButton('3. Install from Downloads', ScaleY(192), @FromDownloadsClick);
  NewButton('Check again', ScaleY(224), @CheckAgainClick);
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if CurPageID = ReqPage.ID then RefreshRequirements();
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := (PageID = ReqPage.ID) and HasF4SE() and HasAddressLibrary();
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if (CurPageID = wpSelectDir) and not IsGameDir(WizardDirValue()) then begin
    MsgBox('Fallout4.exe is not in this folder. Choose your Fallout 4 folder (for example D:\SteamLibrary\steamapps\common\Fallout 4).',
      mbError, MB_OK);
    Result := False;
  end;
  if (CurPageID = ReqPage.ID) and not (HasF4SE() and HasAddressLibrary()) then
    Result := MsgBox('F4SE or Address Library is still missing, so the mod will not load yet. Continue anyway?',
      mbConfirmation, MB_YESNO) = IDYES;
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

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then EnablePlugin();
end;
