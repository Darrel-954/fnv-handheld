@echo off
rem Windows version of setup/update.sh: pulls the latest changes and rebuilds in WSL.
rem
rem usage: update.bat ["<Fallout New Vegas folder>"] ["<out folder>"] [--device NAME --distro NAME]
rem   Without a folder it asks (and suggests the one it found). First run needs --device/--distro
rem   (./build.sh --list shows them); later runs reuse the saved choices.
setlocal EnableExtensions

for %%I in ("%~dp0.") do set "REPO=%%~fI"
set "GAME="
set "OUT="
set "FNV_DEVICE="
set "FNV_DISTRO="
:parse
if "%~1"=="" goto :parsed
if /i "%~1"=="--device" ( set "FNV_DEVICE=%~2" & shift & shift & goto :parse )
if /i "%~1"=="--distro" ( set "FNV_DISTRO=%~2" & shift & shift & goto :parse )
if not defined GAME ( set "GAME=%~1" & shift & goto :parse )
if not defined OUT ( set "OUT=%~1" & shift & goto :parse )
shift
goto :parse
:parsed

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
set "WSLENV=FNV_JOBS:FNV_SKIP_DATA:FNV_DEVICE:FNV_DISTRO:%WSLENV%"
call "%REPO%\setup\wsl_distro.bat"
if not defined WSLD goto :nodistro

echo.
echo WSL:    %WSLD%
echo Game:   %GAME%
echo Output: %OUT%
echo.
echo Updating to the latest version and rebuilding...
wsl.exe -d "%WSLD%" --cd "%REPO%" -e bash setup/wsl.sh update "%GAME%" "%OUT%" "%TEMP%" || goto :fail

echo.
echo ==========================================================================================
echo  Done. Copy %OUT%\Fallout New Vegas.sh and %OUT%\fnv to the SD card again (the binary
echo  in fnv\ is new; your saves and settings in fnv\docs are not touched by the build).
echo ==========================================================================================
if defined ASKED pause
exit /b 0

:usage
echo usage: update.bat ["<Fallout New Vegas folder>"] ["<out folder>"] [--device NAME --distro NAME]
goto :fail

:nowsl
echo error: WSL is not installed. See WINDOWS.md (in an administrator PowerShell: wsl --install -d Ubuntu).
goto :fail

:nodistro
echo error: WSL has no Ubuntu or Debian distribution that starts. See WINDOWS.md (wsl --install -d Ubuntu, then
echo open Ubuntu once). "wsl -l -v" lists what is installed; to use another distribution with apt-get, run
echo   set FNV_WSL_DISTRO=^<its name^>
echo in a command prompt, then update.bat from that prompt.
goto :fail

:fail
echo.
echo The update failed; see the messages above, WINDOWS.md and README.md (Troubleshooting).
if defined ASKED pause
exit /b 1
