@echo off
rem Double-click installer for Windows: runs install.ps1 next to it.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1"
pause
