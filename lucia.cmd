@echo off
rem Lucia launcher (Windows): lucia.cmd start ^| setup ^| doctor ^| update ^| install
if not exist "%~dp0.venv\Scripts\python.exe" (
  echo Lucia isn't installed here yet: run install.ps1
  exit /b 1
)
"%~dp0.venv\Scripts\python.exe" "%~dp0bridge\lucia_cli.py" %*
