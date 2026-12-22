@echo off
rem Drag your game folder (the one with PS3_GAME in it) onto this file, or run: setup.bat "D:\my game folder"
setlocal
set "GAME=%~1"
if not defined GAME goto run
if "%GAME:~-1%"=="\" set "GAME=%GAME%."
:run
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup.ps1" -Disc "%GAME%"
pause
