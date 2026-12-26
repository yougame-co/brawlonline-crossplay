@echo off
rem Opens your installed Brawl Online launcher with the test build in this folder, for this one start only.
rem To go back, close the launcher and open it the normal way.
setlocal EnableExtensions DisableDelayedExpansion
set "HERE=%~dp0"
set "KEY=0001c8fc-61b6-580f-8a5e-931bc8a44cf5"
if not exist "%HERE%Dolphin.exe" goto unzip
if not exist "%HERE%PPOnline.rel" goto unzip
set "DIR="
set "VER="
for %%r in (HKLM HKCU) do for /f "tokens=2,*" %%a in ('^""%SystemRoot%\System32\reg.exe" query "%%r\Software\%KEY%" /v InstallLocation 2^>nul^"') do if /i "%%a"=="REG_SZ" set "DIR=%%b"
for %%r in (HKLM HKCU) do for /f "tokens=2,*" %%a in ('^""%SystemRoot%\System32\reg.exe" query "%%r\Software\Microsoft\Windows\CurrentVersion\Uninstall\%KEY%" /v DisplayVersion 2^>nul^"') do if /i "%%a"=="REG_SZ" set "VER=%%b"
rem Expand registry values only after cmd has parsed the commands.
setlocal EnableDelayedExpansion
if not defined DIR set "DIR=!LOCALAPPDATA!\Programs\Brawl Online"
if not exist "!DIR!\Brawl Online.exe" set "DIR=!LOCALAPPDATA!\Programs\Brawl Online"
if not exist "!DIR!\Brawl Online.exe" goto missing
if defined VER if not "!VER!"=="0.2.77" goto version
"%SystemRoot%\System32\tasklist.exe" /fi "imagename eq Brawl Online.exe" 2>nul | "%SystemRoot%\System32\find.exe" /i "Brawl Online.exe" >nul && goto running
set "PPO_DOLPHIN_PATH=!HERE!Dolphin.exe"
set "PPO_PLUGIN_PATH=!HERE!PPOnline.rel"
start "" "!DIR!\Brawl Online.exe"
if errorlevel 1 goto failed
exit /b 0

:failed
echo Could not open Brawl Online. Check your installation and try again.
goto end
:unzip
echo Please unpack the whole ZIP first, then open this file from the unpacked folder.
goto end
:missing
echo Please install Brawl Online 0.2.77 first, then open this file again.
goto end
:version
echo This test build needs Brawl Online 0.2.77. Check your launcher version.
goto end
:running
echo The Brawl Online launcher is still running. Please close it completely, then open this file again.
:end
echo.
pause
exit /b 1
