@echo off
rem Sample Library Dudu - P-1a launcher (wrapper revision 2). Opens the app on the trial data folder that "Run P-1a check.cmd"
rem created (Trial\Data). It does not create that folder itself: run the check first.
setlocal
set "HERE=%~dp0"
if not exist "%HERE%Trial\Data\.dudu-trial-created" (
  echo The trial data folder does not exist yet. Run "Run P-1a check.cmd" first - see P1a-INSTRUCTIONS.txt.
  pause
  exit /b 1
)
start "" "%HERE%SampleLibraryDudu.exe" --data "%HERE%Trial\Data"
