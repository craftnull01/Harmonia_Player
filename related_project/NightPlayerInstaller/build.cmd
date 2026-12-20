@echo off
rem SPDX-FileCopyrightText: 2026 ZYFDroid
rem SPDX-License-Identifier: Unlicense
rem
rem 构建 NightPlayerInstaller（Release）。需要 .NET SDK 或 VS 的 MSBuild。
rem 用法：build.cmd            生成 NightPlayerInstaller\bin\Release\NightPlayerInstaller.exe
rem       build.cmd /restore   带 NuGet 还原
setlocal
dotnet build "%~dp0NightPlayerInstaller\NightPlayerInstaller.csproj" -c Release -v m %*
if errorlevel 1 exit /b %errorlevel%
echo.
echo 产物：%~dp0NightPlayerInstaller\bin\Release\NightPlayerInstaller.exe
