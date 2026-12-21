@echo off
rem Picks the WSL distribution build.bat and update.bat use, in WSLD (empty when there is none):
rem   1. FNV_WSL_DISTRO, if set (any distribution with apt-get, e.g. set FNV_WSL_DISTRO=Ubuntu-22.04);
rem   2. the one named Ubuntu (what "wsl --install" creates);
rem   3. the first Ubuntu-* or Debian one that starts (Microsoft Store installs are versioned: Ubuntu-24.04).
rem The default distribution is not used: it may be one without apt-get (docker-desktop, Alpine, ...).
set "WSLD="
if defined FNV_WSL_DISTRO (
  set "WSLD=%FNV_WSL_DISTRO%"
  goto :eof
)
wsl.exe -d Ubuntu -e true >nul 2>&1 && (
  set "WSLD=Ubuntu"
  goto :eof
)
rem wsl -l writes UTF-16 unless WSL_UTF8 is set; for /f cannot read UTF-16
set "WSL_UTF8=1"
for /f "usebackq delims=" %%D in (`wsl.exe -l -q 2^>nul`) do if not defined WSLD call :try "%%D"
set "WSL_UTF8="
goto :eof

:try
set "N=%~1"
if /i "%N:~0,7%"=="Ubuntu-" goto :start
if /i "%N:~0,6%"=="Debian" goto :start
goto :eof
:start
wsl.exe -d "%N%" -e true >nul 2>&1 && set "WSLD=%N%"
goto :eof
