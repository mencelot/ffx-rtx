@echo off
rem Builds the 32-bit proxy dinput8.dll (ffxhook) into ..\..\build\
rem NOTE: the game path contains '&': every path is quoted, and set "VAR=value" is used.
setlocal
set "HERE=%~dp0"
set "OUT=%~dp0..\..\build"
if not exist "%OUT%" mkdir "%OUT%"
pushd C:\
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
popd
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /Zi /LD "%HERE%ffxhook.cpp" "/Fe%OUT%\dinput8.dll" "/Fo%OUT%\ffxhook.obj" "/Fd%OUT%\ffxhook.pdb" ^
   /link /DLL /DEBUG /OPT:REF user32.lib kernel32.lib dxguid.lib || exit /b 1
echo BUILD_OK
