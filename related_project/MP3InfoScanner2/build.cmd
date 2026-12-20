@echo off
setlocal
rem Locate the newest Visual Studio MSBuild via vswhere, then build this solution.
rem The first build runs NuGet restore once (this project has no external packages,
rem so restore only generates the assets file).

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERROR] vswhere.exe not found. Install Visual Studio 2022/2026 with MSBuild.
    exit /b 1
)

set "MSBUILD="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do set "MSBUILD=%%i"

if not defined MSBUILD (
    echo [ERROR] MSBuild.exe not found. Install the Visual Studio Build Tools.
    exit /b 1
)

echo Using MSBuild: %MSBUILD%
"%MSBUILD%" "%~dp0MP3InfoScanner2.sln" /restore /p:Configuration=Release /v:m /nologo
if errorlevel 1 (
    echo.
    echo [ERROR] Build failed.
    exit /b 1
)

echo.
echo Build OK: %~dp0NightPlayerNanoInfoScanner\bin\Release\net48\NightPlayerNanoInfoScanner.exe
exit /b 0
