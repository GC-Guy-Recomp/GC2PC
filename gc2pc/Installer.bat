@echo off
rem Converts every supported game in ..\Roms\GC (the launcher, gc2pc.bat, does the same one game at a time).
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Installer.ps1" %*
echo.
pause
