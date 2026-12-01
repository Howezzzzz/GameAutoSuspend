@echo off
chcp 65001 >nul
setlocal
set "ROOT=%~dp0"

where dotnet >nul 2>nul
if errorlevel 1 (
    echo [错误] 未找到 dotnet。请先安装 .NET 9 SDK：
    echo        https://dotnet.microsoft.com/download/dotnet/9.0
    exit /b 1
)

echo 正在编译 GameAutoSuspend ...
dotnet build "%ROOT%GameAutoSuspend.csproj" -c Release --nologo
if errorlevel 1 (
    echo [错误] 编译失败。
    exit /b 1
)

echo.
echo 编译成功。可执行文件：
echo   "%ROOT%bin\Release\net9.0-windows\GameAutoSuspend.exe"
echo.
echo 建议：右键该 exe - 属性 - 兼容性 - 勾选“以管理员身份运行此程序”。
endlocal
