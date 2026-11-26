# Builds LoLStats.exe and the installer (dist\LoLStats-Setup-<version>.exe).
# Needs Go and Inno Setup 6. Usage, from this folder:  powershell -ExecutionPolicy Bypass -File build.ps1
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$version = [regex]::Match((Get-Content update.go -Raw), 'appVersion = "([^"]+)"').Groups[1].Value
if (-not $version) { throw 'appVersion not found in update.go' }

go test ./...
if ($LASTEXITCODE) { throw 'tests failed' }
go build -ldflags="-s -w -H windowsgui" -o LoLStats.exe .
if ($LASTEXITCODE) { throw 'go build failed' }

$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe") |
  Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 not found (winget install JRSoftware.InnoSetup)' }
& $iscc /Q "/DAppVersion=$version" installer.iss
if ($LASTEXITCODE) { throw 'installer build failed' }
"Built LoLStats.exe and dist\LoLStats-Setup-$version.exe"
