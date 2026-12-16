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
AppPublisherURL=https://github.com/CandyCaneChoas/lol-stats
VersionInfoVersion={#AppVersion}
VersionInfoDescription=LoL Stats installer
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

[UninstallRun]
; The uninstaller (unlike Setup) can't close running apps itself, and a running exe can't be deleted.
; Ending the window also ends the engine and the overlay (the engine quits when the window goes away).
Filename: "{sys}\taskkill.exe"; Parameters: "/F /IM LoLStats.exe"; Flags: runhidden; RunOnceId: "StopWindow"
Filename: "{sys}\taskkill.exe"; Parameters: "/F /IM lolstats-engine.exe"; Flags: runhidden; RunOnceId: "StopEngine"

; Settings in %APPDATA%\LoLStats are kept on uninstall, like most apps, so a reinstall remembers them.
