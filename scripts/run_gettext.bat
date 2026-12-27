@echo off
REM Snapmaker_Orca gettext
REM Created by SoftFever on 27/5/23.

REM Check for --full argument
set FULL_MODE=0
for %%a in (%*) do (
    if "%%a"=="--full" set FULL_MODE=1
)

if %FULL_MODE%==1 (
    REM list.txt, the template and every .po file; the keywords are in the script too
    python scripts\i18n_catalog.py update || exit /b 1
)
REM Print the current directory
echo %cd%

REM Run the script for each .po file
for /r "./localization/i18n/" %%f in (*.po) do (
    call :processFile "%%f"
)
goto :eof

:processFile
    set "file=%~1"
    set "dir=%~dp1"
    set "name=%~n1"
    set "lang=%name:Snapmaker_Orca_=%"
    if not exist "./resources/i18n/%lang%" mkdir "./resources/i18n/%lang%"
    .\tools\msgfmt.exe --check-format -o "./resources/i18n/%lang%/EdgeSlicer.mo" "%file%"
goto :eof
