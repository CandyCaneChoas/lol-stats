; LoL Stats installer (Inno Setup 6). Built by build.ps1, which passes /DAppVersion from update.go.
; Installs per user (no admin prompt) into %LOCALAPPDATA%\Programs\LoL Stats.

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif

[Setup]
AppId={{052E597D-85D8-4C91-9AFA-B5B0ADD45F53}
AppName=LoL Stats
AppVersion={#AppVersion}
AppVerName=LoL Stats {#AppVersion}
AppPublisher=CandyCaneChaos
DefaultDirName={localappdata}\Programs\LoL Stats
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
OutputDir=dist
OutputBaseFilename=LoLStats-Setup-{#AppVersion}
SetupIconFile=LoLStats.ico
UninstallDisplayIcon={app}\LoLStats.exe
UninstallDisplayName=LoL Stats
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
; Close a running LoL Stats (window, engine and overlay) before replacing the exes on an update.
CloseApplications=force
RestartApplications=no

[Tasks]
Name: "desktopicon"; Description: "Create a &desktop shortcut"; Flags: unchecked
Name: "startup"; Description: "&Start LoL Stats when Windows starts (it waits in the tray)"; Flags: unchecked

[Files]
Source: "build\LoLStats.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "build\lolstats-engine.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "README.md"; DestDir: "{app}"; Flags: ignoreversion isreadme

[Icons]
Name: "{autoprograms}\LoL Stats"; Filename: "{app}\LoLStats.exe"
Name: "{autodesktop}\LoL Stats"; Filename: "{app}\LoLStats.exe"; Tasks: desktopicon
Name: "{userstartup}\LoL Stats"; Filename: "{app}\LoLStats.exe"; Parameters: "--tray"; Tasks: startup

[Run]
Filename: "{app}\LoLStats.exe"; Description: "Open LoL Stats now"; Flags: nowait postinstall skipifsilent

; Settings in %APPDATA%\LoLStats are kept on uninstall, like most apps, so a reinstall remembers them.
