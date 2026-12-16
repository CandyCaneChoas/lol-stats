# Builds build\LoLStats.exe (C++ window), build\lolstats-engine.exe (Go engine) and the installer
# dist\LoLStats-Setup-<version>.exe. Needs Go, MinGW-w64 g++ (winget install BrechtSanders.WinLibs.POSIX.UCRT)
# and Inno Setup 6. Usage, from this folder:  powershell -ExecutionPolicy Bypass -File build.ps1
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$version = [regex]::Match((Get-Content update.go -Raw), 'appVersion = "([^"]+)"').Groups[1].Value
if (-not $version) { throw 'appVersion not found in update.go' }
New-Item -ItemType Directory -Force build\obj | Out-Null

if (-not (Get-Command g++ -ErrorAction SilentlyContinue)) {
  $env:Path += ';' + (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\BrechtSanders.WinLibs*\mingw64\bin" -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
}
if (-not (Get-Command g++ -ErrorAction SilentlyContinue)) { throw 'g++ not found (winget install BrechtSanders.WinLibs.POSIX.UCRT)' }

# --- icon and file details (the .syso is picked up by go build) ---
function Build-Details($out, $file, $desc) {
  $rc = "#define VER $($version -replace '\.', ','),0`n#define VERSTR `"$version`"`n#define FILEDESC `"$desc`"`n#define FILENAME `"$file`"`n#include `"app.rc`"`n"
  [IO.File]::WriteAllText("$PSScriptRoot\ui\details.tmp.rc", $rc)
  windres ui\details.tmp.rc -I ui -O coff -o $out
  $failed = $LASTEXITCODE
  Remove-Item ui\details.tmp.rc
  if ($failed) { throw 'windres failed' }
}
Build-Details 'rsrc_windows_amd64.syso' 'lolstats-engine.exe' 'LoL Stats data engine'
Build-Details 'build\obj\app.res' 'LoLStats.exe' 'LoL Stats'

# --- Go engine ---
go test ./...
if ($LASTEXITCODE) { throw 'tests failed' }
go build -ldflags="-s -w -H windowsgui" -o build\lolstats-engine.exe .
if ($LASTEXITCODE) { throw 'go build failed' }

# --- C++ window ---
$inc = '-Iui/third_party', '-Iui/third_party/imgui', '-Iui/third_party/imgui/backends'
# 32-bit characters so emoji in names and status messages render; NDEBUG: no debug asserts in release builds
$defs = '-DIMGUI_USE_WCHAR32', '-DNDEBUG'
$jobs = @()
foreach ($f in Get-ChildItem ui\third_party\imgui\*.cpp, ui\third_party\imgui\backends\*.cpp) {   # the library only needs building once
  $o = "build\obj\$($f.BaseName).o"
  if (-not (Test-Path $o)) { $jobs += Start-Process g++ -ArgumentList (@('-std=c++20', '-O2', '-DIMGUI_DISABLE_DEMO_WINDOWS') + $defs + $inc + @('-c', $f.FullName, '-o', $o)) -NoNewWindow -PassThru }
}
foreach ($f in 'core', 'main', 'dashboard', 'overlay') {
  $jobs += Start-Process g++ -ArgumentList (@('-std=c++20', '-O2', '-Wall', '-Wno-unused-function') + $defs + $inc + @('-c', "ui\$f.cpp", '-o', "build\obj\$f.o")) -NoNewWindow -PassThru
}
$jobs | Wait-Process
if ($jobs | Where-Object { $_.ExitCode }) { throw 'C++ compile failed' }
g++ -static -mwindows -municode -o build\LoLStats.exe (Get-ChildItem build\obj\*.o).FullName build\obj\app.res -ld3d11 -ld3dcompiler -ldxgi -lwinhttp -ldwmapi -lgdi32 -lole32 -lshell32 -luuid -limm32
if ($LASTEXITCODE) { throw 'link failed' }

# --- installer ---
$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe") |
  Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 not found (winget install JRSoftware.InnoSetup)' }
& $iscc /Q "/DAppVersion=$version" installer.iss
if ($LASTEXITCODE) { throw 'installer build failed' }
"Built build\LoLStats.exe, build\lolstats-engine.exe and dist\LoLStats-Setup-$version.exe"
