@echo off
rem Windows front end for setup/build.sh: runs the build in WSL (Windows Subsystem for Linux, Windows 10 2004+ or 11).
rem
rem usage: setup\build.bat ["<Fallout New Vegas folder>"] ["<out folder>"]
rem   With no arguments (e.g. double-clicked) it uses the default Steam library if the game is there, else asks.
rem   The out folder defaults to dist\ in this repository. See README.md, "Building on Windows".
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "REPO=%%~fI"
set "GAME=%~1"
set "OUT=%~2"
set "ASKED="

if not defined GAME (
  set "ASKED=1"
  if exist "%ProgramFiles(x86)%\Steam\steamapps\common\Fallout New Vegas\FalloutNV.exe" (
    set "GAME=%ProgramFiles(x86)%\Steam\steamapps\common\Fallout New Vegas"
  ) else (
    set /p "GAME=Path to your Fallout New Vegas folder (Steam > Manage > Browse local files): "
  )
)
if not defined GAME goto :usage
set "GAME=%GAME:"=%"
if "%GAME:~-1%"=="\" set "GAME=%GAME:~0,-1%"
if not exist "%GAME%\FalloutNV.exe" (
  echo error: "%GAME%" is not a Fallout New Vegas folder ^(no FalloutNV.exe^)
  goto :fail
)
if not defined OUT set "OUT=%REPO%\dist"
if "%OUT:~-1%"=="\" set "OUT=%OUT:~0,-1%"
if not exist "%OUT%\" mkdir "%OUT%" || goto :fail
for %%I in ("%OUT%") do set "OUT=%%~fI"

where wsl.exe >nul 2>&1 || goto :nowsl
rem pass these to build.sh if set
set "WSLENV=FNV_JOBS:FNV_SKIP_DATA:%WSLENV%"
wsl.exe -e true >nul 2>&1 || goto :nodistro

echo Game:   %GAME%
echo Output: %OUT%
echo.
echo Installing the build packages in WSL (if missing)...
wsl.exe -u root --cd "%REPO%" -e bash setup/wsl.sh deps || goto :fail
wsl.exe --cd "%REPO%" -e bash setup/wsl.sh build "%GAME%" "%OUT%" "%TEMP%" || goto :fail

echo.
echo Done. Copy to the device: exFAT games SD card, or the network share \\^<device IP^>\games-roms ^(turn on Samba in the device's Network Settings, user root, password rocknix unless changed^):
echo   %OUT%\fnv                     -^>  roms\ports\fnv
echo   %OUT%\Fallout New Vegas.sh    -^>  roms\ports\Fallout New Vegas.sh
if defined ASKED pause
exit /b 0

:usage
echo usage: setup\build.bat "<Fallout New Vegas folder>" ["<out folder>"]
goto :fail

:nowsl
echo error: WSL is not installed. In an administrator PowerShell run:  wsl --install -d Ubuntu
echo then restart Windows, open Ubuntu once to create a user, and run this again.
goto :fail

:nodistro
echo error: WSL has no Linux distribution. Run:  wsl --install -d Ubuntu
echo then open Ubuntu once to create a user, and run this again.
goto :fail

:fail
echo.
echo The build failed; see the messages above and README.md (Troubleshooting).
if defined ASKED pause
exit /b 1
