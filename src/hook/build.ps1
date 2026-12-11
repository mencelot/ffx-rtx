# Builds the 32-bit proxy dinput8.dll (ffxhook) into ffx-rtx\build\.
# PowerShell, because the game path contains '&', which cmd.exe treats as a command separator.
$ErrorActionPreference = 'Continue'
$here = $PSScriptRoot
$out = (Resolve-Path (Join-Path $here '..\..')).Path + '\build'
New-Item -ItemType Directory -Force $out | Out-Null

function Import-VsEnv([string]$arch) {
    $vcvars = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars$arch.bat"
    Push-Location C:\
    $lines = cmd /c "`"$vcvars`" >nul 2>nul && set" 2>$null
    Pop-Location
    foreach ($l in $lines) { if ($l -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] } }
}
Import-VsEnv '32'

$clArgs = @('/nologo', '/O2', '/MT', '/EHsc', '/std:c++17', '/W3', '/Zi', '/LD',
          (Join-Path $here 'ffxhook.cpp'),
          "/Fe$out\dinput8.dll", "/Fo$out\ffxhook.obj", "/Fd$out\ffxhook.pdb",
          '/link', '/DLL', '/DEBUG', '/OPT:REF', 'user32.lib', 'kernel32.lib', 'dxguid.lib')
& cl.exe @clArgs 2>&1 | ForEach-Object { "$_" }
if ($LASTEXITCODE -ne 0) { Write-Output "BUILD_FAILED ($LASTEXITCODE)"; exit 1 }
Write-Output "BUILD_OK $out\dinput8.dll"
