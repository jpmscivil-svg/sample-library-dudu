@echo off
rem Sample Library Dudu - P-1a trial launcher. Opens the app with its trial data folder inside this package
rem (Trial\Data). It never needs installing; nothing outside this folder is written except what you choose in the app.
setlocal
set "HERE=%~dp0"
if not exist "%HERE%Trial\Data" mkdir "%HERE%Trial\Data"
start "" "%HERE%SampleLibraryDudu.exe" --data "%HERE%Trial\Data"
