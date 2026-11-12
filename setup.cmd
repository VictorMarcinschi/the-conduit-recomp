@echo off
rem The Conduit for Windows - console setup (the alternative to setup.exe; docs\PACKAGING.md).
rem Arguments are passed on to tools\installer\setup.ps1, for example:
rem   setup.cmd -GameFolder "E:\Wii\The Conduit (Europe)"
rem   setup.cmd -GameFolder "E:\Wii\The Conduit (Europe)" -InPlace
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\installer\setup.ps1" %*
set RC=%ERRORLEVEL%
rem (double-clicked: keep the window open to read the result)
echo %CMDCMDLINE% | find /i "/c" >nul && pause
exit /b %RC%
