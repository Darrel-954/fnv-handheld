@echo off
rem Windows version of setup/update.sh: pulls the latest changes and rebuilds in WSL.
rem
rem usage: update.bat ["<game folder>"] ["<out folder>"] [--game fnv^|fo3^|tes5] [--device NAME --distro NAME]
rem   It first asks which game (unless --game, FNV_BUILD_GAME or the folder given says it), then, without a
rem   folder, where the game is (and suggests the one it found). First run needs --device/--distro
rem   (./build.sh --list shows them); later runs reuse the saved choices.
setlocal EnableExtensions

for %%I in ("%~dp0.") do set "REPO=%%~fI"
set "GAME="
set "OUT="
set "FNV_DEVICE="
set "FNV_DISTRO="
set "GID=%FNV_BUILD_GAME%"
:parse
if "%~1"=="" goto :parsed
if /i "%~1"=="--game" ( set "GID=%~2" & shift & shift & goto :parse )
if /i "%~1"=="--device" ( set "FNV_DEVICE=%~2" & shift & shift & goto :parse )
if /i "%~1"=="--distro" ( set "FNV_DISTRO=%~2" & shift & shift & goto :parse )
if not defined GAME ( set "GAME=%~1" & shift & goto :parse )
if not defined OUT ( set "OUT=%~1" & shift & goto :parse )
shift
goto :parse
:parsed

set "ASKED="
rem ---- which game: --game / FNV_BUILD_GAME, else the folder given, else ask (the first question)
if not defined GID if defined GAME if exist "%GAME%\Fallout3.exe" set "GID=fo3"
if not defined GID if defined GAME if exist "%GAME%\FalloutNV.exe" set "GID=fnv"
if not defined GID if defined GAME if exist "%GAME%\TESV.exe" set "GID=tes5"
if defined GID goto :havegid
set "ASKED=1"
echo Which game are you updating?
echo   1) Fallout: New Vegas
echo   2) Fallout 3 (Game of the Year Edition)
echo   3) The Elder Scrolls V: Skyrim (the 2011 edition, not Special Edition)
:askgid
set "A="
set /p "A=Game [1-3]: "
if "%A%"=="1" set "GID=fnv"
if "%A%"=="2" set "GID=fo3"
if "%A%"=="3" set "GID=tes5"
if not defined GID goto :askgid
:havegid
if /i "%GID%"=="fnv" goto :gfnv
if /i "%GID%"=="fo3" goto :gfo3
if /i "%GID%"=="tes5" goto :gtes5
if /i "%GID%"=="skyrim" goto :gtes5
echo error: unknown game "%GID%" (fnv, fo3 or tes5)
goto :fail
:gfnv
set "GID=fnv"
set "GNAME=Fallout: New Vegas"
set "GFOLDER=Fallout New Vegas"
set "GEXE=FalloutNV.exe"
set "GDIR1=Fallout New Vegas"
set "GDIR2=Fallout New Vegas"
set "GOUT=fnv"
goto :gset
:gfo3
set "GID=fo3"
set "GNAME=Fallout 3"
set "GFOLDER=Fallout 3"
set "GEXE=Fallout3.exe"
set "GDIR1=Fallout 3 goty"
set "GDIR2=Fallout 3"
set "GOUT=fo3"
goto :gset
:gtes5
set "GID=tes5"
set "GNAME=The Elder Scrolls V: Skyrim"
set "GFOLDER=Skyrim"
set "GEXE=TESV.exe"
set "GDIR1=Skyrim"
set "GDIR2=Skyrim"
set "GOUT=skyrim"
:gset
set "FNV_BUILD_GAME=%GID%"

if defined GAME goto :havegame
set "ASKED=1"
set "FOUND="
set "STEAM="
for /f "tokens=2,*" %%A in ('reg query "HKCU\Software\Valve\Steam" /v SteamPath 2^>nul ^| find "SteamPath"') do set "STEAM=%%B"
if defined STEAM set "STEAM=%STEAM:/=\%"
if defined STEAM if exist "%STEAM%\steamapps\common\%GDIR1%\%GEXE%" set "FOUND=%STEAM%\steamapps\common\%GDIR1%"
if defined STEAM if not defined FOUND if exist "%STEAM%\steamapps\common\%GDIR2%\%GEXE%" set "FOUND=%STEAM%\steamapps\common\%GDIR2%"
if not defined FOUND if exist "%ProgramFiles(x86)%\Steam\steamapps\common\%GDIR1%\%GEXE%" set "FOUND=%ProgramFiles(x86)%\Steam\steamapps\common\%GDIR1%"
if not defined FOUND if exist "%ProgramFiles(x86)%\Steam\steamapps\common\%GDIR2%\%GEXE%" set "FOUND=%ProgramFiles(x86)%\Steam\steamapps\common\%GDIR2%"
echo Where is %GNAME% installed?
if defined FOUND echo Found: "%FOUND%"  - press Enter to use it
set /p "GAME=%GFOLDER% folder: "
if not defined GAME set "GAME=%FOUND%"

:havegame
if not defined GAME goto :usage
set "GAME=%GAME:"=%"
if "%GAME:~-1%"=="\" set "GAME=%GAME:~0,-1%"
if not exist "%GAME%\%GEXE%" (
  echo error: "%GAME%" is not a %GNAME% folder ^(no %GEXE%^)
  goto :fail
)
if not defined OUT set "OUT=%REPO%\output"
if "%OUT:~-1%"=="\" set "OUT=%OUT:~0,-1%"
if not exist "%OUT%\" mkdir "%OUT%" || goto :fail
for %%I in ("%OUT%") do set "OUT=%%~fI"

where wsl.exe >nul 2>&1 || goto :nowsl
set "WSLENV=FNV_JOBS:FNV_SKIP_DATA:FNV_DEVICE:FNV_DISTRO:FNV_BUILD_GAME:%WSLENV%"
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
echo  Done. Copy %OUT%\%GFOLDER%.sh and %OUT%\%GOUT% to the SD card again (the binary
echo  in %GOUT%\ is new; your saves and settings in %GOUT%\docs are not touched by the build).
echo ==========================================================================================
if defined ASKED pause
exit /b 0

:usage
echo usage: update.bat ["<game folder>"] ["<out folder>"] [--game fnv^|fo3^|tes5] [--device NAME --distro NAME]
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
