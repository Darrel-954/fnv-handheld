@echo off
rem Windows version of build.sh: runs the same build in WSL (Windows Subsystem for Linux; see WINDOWS.md).
rem
rem usage: build.bat ["<Fallout New Vegas folder>"] ["<out folder>"]
rem   Double-click it, or run it from a command prompt. Without a folder it asks (and suggests the one it found).
rem   The result goes to output\ in this folder.
setlocal EnableExtensions

for %%I in ("%~dp0.") do set "REPO=%%~fI"
set "GAME=%~1"
set "OUT=%~2"
set "ASKED="

if defined GAME goto :havegame
set "ASKED=1"
set "FOUND="
set "STEAM="
for /f "tokens=2,*" %%A in ('reg query "HKCU\Software\Valve\Steam" /v SteamPath 2^>nul ^| find "SteamPath"') do set "STEAM=%%B"
if defined STEAM set "STEAM=%STEAM:/=\%"
if defined STEAM if exist "%STEAM%\steamapps\common\Fallout New Vegas\FalloutNV.exe" set "FOUND=%STEAM%\steamapps\common\Fallout New Vegas"
if not defined FOUND if exist "%ProgramFiles(x86)%\Steam\steamapps\common\Fallout New Vegas\FalloutNV.exe" set "FOUND=%ProgramFiles(x86)%\Steam\steamapps\common\Fallout New Vegas"
echo Where is Fallout: New Vegas installed?
echo (Steam: right-click the game, Manage, Browse local files, then copy the path from Explorer's address bar)
if defined FOUND echo Found: "%FOUND%"  - press Enter to use it
set /p "GAME=Fallout New Vegas folder: "
if not defined GAME set "GAME=%FOUND%"

:havegame
if not defined GAME goto :usage
set "GAME=%GAME:"=%"
if "%GAME:~-1%"=="\" set "GAME=%GAME:~0,-1%"
if not exist "%GAME%\FalloutNV.exe" (
  echo error: "%GAME%" is not a Fallout New Vegas folder ^(no FalloutNV.exe^)
  goto :fail
)
if not defined OUT set "OUT=%REPO%\output"
if "%OUT:~-1%"=="\" set "OUT=%OUT:~0,-1%"
if not exist "%OUT%\" mkdir "%OUT%" || goto :fail
for %%I in ("%OUT%") do set "OUT=%%~fI"

where wsl.exe >nul 2>&1 || goto :nowsl
rem pass these to build.sh if set
set "WSLENV=FNV_JOBS:FNV_SKIP_DATA:%WSLENV%"
call "%REPO%\setup\wsl_distro.bat"
if not defined WSLD goto :nodistro

echo.
echo WSL:    %WSLD%
echo Game:   %GAME%
echo Output: %OUT%
echo.
echo Installing the build packages in WSL (if missing)...
wsl.exe -d "%WSLD%" -u root --cd "%REPO%" -e bash setup/wsl.sh deps || goto :fail
wsl.exe -d "%WSLD%" --cd "%REPO%" -e bash setup/wsl.sh build "%GAME%" "%OUT%" "%TEMP%" || goto :fail

echo.
echo ==========================================================================================
echo  Finished. Now copy these two items to the SD card yourself, into the roms\ports folder of
echo  the games partition (the same place as other PortMaster-style ports):
echo.
echo    %OUT%\Fallout New Vegas.sh
echo    %OUT%\fnv
echo.
echo  Then start "Fallout New Vegas" from Ports. README.md, "Copy to the SD card", has the details.
echo ==========================================================================================
if defined ASKED explorer.exe "%OUT%"
if defined ASKED pause
exit /b 0

:usage
echo usage: build.bat "<Fallout New Vegas folder>" ["<out folder>"]
goto :fail

:nowsl
echo error: WSL is not installed. See WINDOWS.md (in an administrator PowerShell: wsl --install -d Ubuntu).
goto :fail

:nodistro
echo error: WSL has no Ubuntu or Debian distribution that starts. See WINDOWS.md (wsl --install -d Ubuntu, then
echo open Ubuntu once). "wsl -l -v" lists what is installed; to use another distribution with apt-get, run
echo   set FNV_WSL_DISTRO=^<its name^>
echo in a command prompt, then build.bat from that prompt.
goto :fail

:fail
echo.
echo The build failed; see the messages above, WINDOWS.md and README.md (Troubleshooting).
if defined ASKED pause
exit /b 1
