# Builds build\fnv64.dll (64-bit, for tools\tex_index.py) from tools\fnv64.c.
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$vcvars = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
Push-Location C:\; $lines = cmd /c "`"$vcvars`" >nul 2>nul && set" 2>$null; Pop-Location
foreach ($l in $lines) { if ($l -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] } }
New-Item -ItemType Directory -Force "$root\build" | Out-Null
& cl.exe /nologo /O2 /LD "$PSScriptRoot\fnv64.c" "/Fe$root\build\fnv64.dll" "/Fo$root\build\fnv64.obj" 2>&1 | ForEach-Object { "$_" }
if ($LASTEXITCODE -ne 0) { 'BUILD_FAILED'; exit 1 } else { "BUILD_OK $root\build\fnv64.dll" }
