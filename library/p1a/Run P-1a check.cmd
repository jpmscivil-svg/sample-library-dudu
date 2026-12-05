@echo off
rem Sample Library Dudu - P-1a automated check. Runs P1a-Check.ps1 (verifies the exe, self-tests, benchmark, before/after
rem digest of your test folder around one app session, evidence zip). Read P1a-INSTRUCTIONS.txt first.
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0P1a-Check.ps1" %*
echo.
pause
