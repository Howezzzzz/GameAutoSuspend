@echo off
setlocal enableextensions
set "ROOT=%~dp0"

rem ---------------------------------------------------------------------------
rem Path auto-detection. Override MSVC / SDK / SDKV below if detection fails.
rem ---------------------------------------------------------------------------
if not defined MSVC call :detect_msvc
if not defined SDK  set "SDK=C:\Program Files (x86)\Windows Kits\10"
if not defined SDKV call :detect_sdkv
if not defined MSVC goto err_nocl
if not defined SDKV goto err_norc

set "INCLUDE=%MSVC%\include;%SDK%\Include\%SDKV%\ucrt;%SDK%\Include\%SDKV%\um;%SDK%\Include\%SDKV%\shared;%SDK%\Include\%SDKV%\winrt"
set "LIB=%MSVC%\lib\x64;%SDK%\Lib\%SDKV%\ucrt\x64;%SDK%\Lib\%SDKV%\um\x64"

rem Tools are called by bare name with their folders on PATH.
rem Reason: cl.exe / rc.exe mis-parse their own quoted command line when launched
rem as "C:\Program Files (x86)\...\cl.exe" - they take the path fragments as
rem source files and spew D9024/D9027 warnings.
set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKV%\x64;%PATH%"

rem NOTE: this script deliberately avoids "if ( ... )" blocks. The MSVC/SDK paths
rem contain "(x86)"; expanding such a variable inside a parenthesised block makes
rem cmd close the block early ("\Microsoft was unexpected at this time").

if not exist "%MSVC%\bin\Hostx64\x64\cl.exe" goto err_nocl
if not exist "%SDK%\bin\%SDKV%\x64\rc.exe" goto err_norc

pushd "%ROOT%"

rem Icons are stored as base64 text in this repo. Decode them before rc.exe.
echo [0/4] decode icons from assets\*.b64
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$files = @('logo.ico','logo.png','logo_small.png'); foreach ($f in $files) { $b64 = Join-Path 'assets' ($f + '.b64'); $out = Join-Path 'assets' $f; if (Test-Path $b64) { [IO.File]::WriteAllBytes($out, [Convert]::FromBase64String([IO.File]::ReadAllText($b64).Trim())) } }"
if errorlevel 1 goto err_decode
if not exist "assets\logo.ico" goto err_decode

echo [1/4] rc.exe : resources (logo.ico)
rc /nologo /fo GameAutoSuspendNative.res GameAutoSuspendNative.rc
if errorlevel 1 goto err_rc

echo [2/4] cl.exe : compile + link (static CRT /MT)
cl /nologo /utf-8 /EHsc /MT /O2 /DUNICODE /D_UNICODE /Fe:"GameAutoSuspendNative.exe" GameAutoSuspendNative.cpp GameAutoSuspendNative.res /link /SUBSYSTEM:WINDOWS user32.lib kernel32.lib shell32.lib gdi32.lib uxtheme.lib dwmapi.lib advapi32.lib
if errorlevel 1 goto err_cl

echo [3/4] mt.exe : embed requireAdministrator manifest
mt -nologo -manifest GameAutoSuspendNative.exe.manifest -outputresource:"GameAutoSuspendNative.exe;#1"
if errorlevel 1 goto err_mt
popd

echo.
echo BUILD OK : %ROOT%GameAutoSuspendNative.exe
echo x64 / static CRT / no .NET / no VC++ redist / elevates via UAC at runtime
endlocal
exit /b 0

rem ---------------------------------------------------------------------------
:detect_msvc
set "_vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%_vswhere%" goto :eof
for /f "usebackq tokens=*" %%i in (`"%_vswhere%" -latest -products * -property installationPath`) do set "_vsinst=%%i"
if not defined _vsinst goto :eof
for /d %%d in ("%_vsinst%\VC\Tools\MSVC\14.*") do set "MSVC=%%~fd"
goto :eof

:detect_sdkv
set "_sdkroot=%ProgramFiles(x86)%\Windows Kits\10\Include"
if not exist "%_sdkroot%" goto :eof
for /d %%d in ("%_sdkroot%\10.*") do set "SDKV=%%~nxd"
goto :eof
rem ---------------------------------------------------------------------------

:err_decode
popd
echo [ERROR] failed to decode icons from assets\*.b64
exit /b 1

:err_rc
popd
echo [ERROR] resource compile failed
exit /b 1

:err_cl
popd
echo [ERROR] C++ compile or link failed
exit /b 1

:err_mt
popd
echo [ERROR] mt.exe manifest embedding failed
exit /b 1

:err_nocl
echo [ERROR] MSVC x64 compiler not found. Edit MSVC at the top of this file.
exit /b 1

:err_norc
echo [ERROR] Windows SDK rc.exe not found. Edit SDK / SDKV at the top of this file.
exit /b 1
