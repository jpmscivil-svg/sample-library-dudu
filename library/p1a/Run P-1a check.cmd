@echo off
rem Sample Library Dudu - P-1a automated check (wrapper revision 2). Runs P1a-Check.ps1; read P1a-INSTRUCTIONS.txt first.
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0P1a-Check.ps1" %*
echo.
pause
