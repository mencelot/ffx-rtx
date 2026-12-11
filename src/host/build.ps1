# Builds the 64-bit Remix host into ffx-rtx\host\ffxhost.exe (the host's run directory: rtx.conf, logs, tex\).
$ErrorActionPreference = 'Continue'
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here '..\..')).Path
$out = "$root\host"
New-Item -ItemType Directory -Force $out | Out-Null

function Import-VsEnv([string]$arch) {
    $vcvars = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars$arch.bat"
    Push-Location C:\
    $lines = cmd /c "`"$vcvars`" >nul 2>nul && set" 2>$null
    Pop-Location
    foreach ($l in $lines) { if ($l -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] } }
}
Import-VsEnv '64'

# FFX_ASAN=1 in the environment: AddressSanitizer build (needs clang_rt.asan_dynamic-x86_64.dll next to the exe; copied).
$asan = @(); if ($env:FFX_ASAN -eq '1') { $asan = @('/fsanitize=address')
    $dll = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\*\bin\Hostx64\x64\clang_rt.asan_dynamic-x86_64.dll" | Select-Object -Last 1
    Copy-Item $dll.FullName $out -Force }
$clArgs = @('/nologo', '/O2', '/MT', '/EHsc', '/std:c++17', '/W3', '/Zi', '/D_CRT_SECURE_NO_WARNINGS',
            "/I$root\remix\include") + $asan + @(
            (Join-Path $here 'ffxhost.cpp'),
            "/Fe$out\ffxhost.exe", "/Fo$root\build\ffxhost.obj", "/Fd$root\build\ffxhost.pdb",
            '/link', '/DEBUG', 'user32.lib', 'kernel32.lib')
& cl.exe @clArgs 2>&1 | ForEach-Object { "$_" }
if ($LASTEXITCODE -ne 0) { Write-Output "BUILD_FAILED ($LASTEXITCODE)"; exit 1 }
Write-Output "BUILD_OK $out\ffxhost.exe"
