@echo off
rem gc2pc: make the GameCube Menu (Ports\GameCube Menu) from your own GameCube BIOS file
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0GameCube_Menu_tools.ps1" -Action MakeMenu
