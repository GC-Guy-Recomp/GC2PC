@echo off
rem gc2pc launcher: lists your converted games, adds new ones, starts them.
start "" powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0Launcher.ps1"
