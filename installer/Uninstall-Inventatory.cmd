@echo off
rem The full path: by its name alone, cmd starts a program of the current folder first.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0Uninstall-Inventatory.ps1"
exit /b %errorlevel%
