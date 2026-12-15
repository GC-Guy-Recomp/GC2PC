@echo off
rem gc2pc DLSS Setup (T99z90): checks the graphics card, uses gc2pc's ReShade build, downloads the DLSS files from
rem their authors' own pages and puts them into every converted game.  See README.txt, DLSS.
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0DLSS_Setup.ps1" %*
