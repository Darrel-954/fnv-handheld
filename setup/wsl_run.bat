@echo off
rem Runs "bash setup/wsl.sh <args>" in the WSL distribution build.bat and update.bat picked (WSLD), from REPO, as
rem the user in WSLU (empty: the default user; set WSLU=-u root for deps). Usage: call setup\wsl_run.bat <args>
rem
rem WSL can fail to start a distribution that answered a moment before (WSL_E_DISTRO_NOT_FOUND right after
rem setup\wsl_distro.bat's check passed, issue #2). wsl.sh writes the marker file FNV_WSL_MARK as its first step, so a
rem failure without the marker means our script never ran: then this waits and tries again, up to 3 times. A failure
rem after the script started is the build's own and is returned as it is.
setlocal
set "FNV_WSL_MARK=%TEMP%\fnv_wsl_started_%RANDOM%%RANDOM%"
set "WSLENV=FNV_WSL_MARK/p:%WSLENV%"
set /a WTRY=0
:again
set /a WTRY+=1
del "%FNV_WSL_MARK%" >nul 2>&1
wsl.exe -d "%WSLD%" %WSLU% --cd "%REPO%" -e bash setup/wsl.sh %*
set "WRC=%ERRORLEVEL%"
if "%WRC%"=="0" goto :done
if exist "%FNV_WSL_MARK%" goto :done
if %WTRY% geq 3 (
  echo WSL could not start "%WSLD%" ^(error %WRC%^). Try "wsl --shutdown", or run setup/wsl.sh from the
  echo distribution's own terminal ^(WINDOWS.md, Troubleshooting^).
  goto :done
)
echo WSL did not start "%WSLD%" ^(error %WRC%^); trying again in 5 seconds...
rem ping, not timeout: timeout fails when stdin is not a console
ping -n 6 127.0.0.1 >nul 2>&1
goto :again
:done
del "%FNV_WSL_MARK%" >nul 2>&1
if "%WRC%"=="0" exit /b 0
exit /b 1
