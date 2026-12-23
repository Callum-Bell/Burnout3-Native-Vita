@echo off
rem Build the PS Vita VPK from your own Burnout 3 disc image.
rem Drag your NTSC-U (SLUS-21050) .iso onto this file, or run:
rem     build_from_iso.bat C:\path\to\Burnout3.iso [bootstrap.py options]
rem
rem This file only finds Python (an installed Python 3.10+, else a pinned embeddable
rem Python downloaded into the work folder and checked against its sha256) and then runs
rem tools\release\bootstrap.py, which does the actual work and logs it.
rem Everything happens in this folder: the work goes to build\, the finished VPK to release\.
rem When this folder's path is too long or has spaces or non-ASCII letters, bootstrap.py works in
rem %LOCALAPPDATA%\b3vb (or %SystemDrive%\b3vb) instead and says so; the VPK still goes to release\.
rem Set B3VB_WORK to use another short plain work folder.
rem Set B3VB_NOPAUSE=1 to skip the final "press a key" prompt.
rem No admin rights are needed; nothing is installed system-wide.
setlocal EnableExtensions

echo(
echo(    ____  __  ______  _   ______  __  ________   _____
echo(   / __ )/ / / / __ \/ ^| / / __ \/ / / /_  __/  ^|__  /
echo(  / __  / / / / /_/ /  ^|/ / / / / / / / / /      /_ ^<
echo( / /_/ / /_/ / _, _/ /^|  / /_/ / /_/ / / /     ___/ /
echo(/_____/\____/_/ ^|_/_/ ^|_/\____/\____/ /_/     /____/
echo(                                        T A K E D O W N
echo(                                        native for PS Vita
echo(

set "HERE=%~dp0"
set "PYVER=3.13.15"
rem Keep PYVER / PYSHA equal to python_embed.version / .sha256 in toolchain.json (sha256 checked
rem against the python.org release page, 2026-12-17).
set "PYSHA=d1f04d990aee1253d8569e8e5104e30fa9f5fa830899f14843448872d936a2cf"
set "PYURL=https://www.python.org/ftp/python/%PYVER%/python-%PYVER%-embed-amd64.zip"

if "%~1"=="" (
    echo Drag your Burnout 3 NTSC-U disc image ^(.iso^) onto this file.
    echo To continue a run that was stopped, drag the same image onto it again.
    set "RC=2"
    goto done
)

set "WORK=%HERE%build"
if not exist "%WORK%" mkdir "%WORK%" || (
    echo Cannot write to this folder. Unpack the source somewhere you can write to, e.g. C:\Burnout3-Native-Vita
    set "RC=1"
    goto done
)
set "PYDIR=%WORK%\python-%PYVER%"
rem PYEXE is kept unquoted and quoted only where it is used: the work folder may contain spaces or
rem parentheses (a user name like "Sam (Home)"), which must never appear unquoted inside a ( ) block.
set "PYEXE="
set "PYARG="

rem 1. the embeddable Python from an earlier run (.b3vb-ok is written only after a complete unpack)
if exist "%PYDIR%\.b3vb-ok" if exist "%PYDIR%\python.exe" set "PYEXE=%PYDIR%\python.exe"
if defined PYEXE goto run

rem 2. the py launcher
where py >nul 2>nul && (
    py -3 -c "import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)" >nul 2>nul && (
        set "PYEXE=py"
        set "PYARG=-3"
        goto run
    )
)

rem 3. python.exe on PATH (skipping the WindowsApps alias, which opens the Store)
for /f "delims=" %%P in ('where python 2^>nul') do (
    echo %%P | find /i "\WindowsApps\" >nul || (
        "%%P" -c "import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)" >nul 2>nul && (
            set "PYEXE=%%P"
            goto run
        )
    )
)

rem 4. download the pinned embeddable Python (curl.exe, tar.exe and certutil ship with Windows 10 1803+)
if /i "%PYSHA%"=="TODO-verify" (
    echo No Python 3.10 or newer was found, and the embeddable Python download is not pinned yet.
    echo Install Python 3.10+ from python.org ^(no admin needed: "install for me only"^) and run this again.
    set "RC=1"
    goto done
)
echo Downloading Python %PYVER% ^(embeddable^) into "%PYDIR%" ...
set "PYZIP=%WORK%\python-%PYVER%-embed-amd64.zip"
rem at most 64 MB (the pinned file is 11 MB) and 30 minutes; a stalled connection gives up after 60 s below 1 KB/s
curl.exe -L --fail --retry 3 --connect-timeout 30 --max-time 1800 --speed-limit 1024 --speed-time 60 --max-filesize 67108864 -o "%PYZIP%" "%PYURL%" || (
    echo Download failed: %PYURL%
    set "RC=1"
    goto done
)
set "GOT="
for /f "skip=1 delims=" %%H in ('certutil -hashfile "%PYZIP%" SHA256') do if not defined GOT set "GOT=%%H"
set "GOT=%GOT: =%"
if /i not "%GOT%"=="%PYSHA%" (
    echo The Python download does not have the expected sha256 %PYSHA%. Deleted.
    del "%PYZIP%"
    set "RC=1"
    goto done
)
if exist "%PYDIR%" rmdir /s /q "%PYDIR%"
mkdir "%PYDIR%" 2>nul
tar.exe -xf "%PYZIP%" -C "%PYDIR%" || (
    echo Could not unpack the Python download.
    set "RC=1"
    goto done
)
del "%PYZIP%"
set "PYEXE=%PYDIR%\python.exe"
if not exist "%PYEXE%" (
    echo Unpacked Python has no python.exe
    set "RC=1"
    goto done
)
echo ok>"%PYDIR%\.b3vb-ok"

:run
echo Using Python: "%PYEXE%" %PYARG%
rem bootstrap.py prints its work folder and log path, and resumes after the last finished step.
if defined B3VB_WORK goto run_root
"%PYEXE%" %PYARG% -I "%HERE%tools\release\bootstrap.py" %*
set "RC=%ERRORLEVEL%"
goto ran
:run_root
"%PYEXE%" %PYARG% -I "%HERE%tools\release\bootstrap.py" --root "%B3VB_WORK%" %*
set "RC=%ERRORLEVEL%"
:ran
if "%RC%"=="0" (echo Finished.) else if "%RC%"=="2" (echo Stopped: see the message above.) else (echo Stopped: see the message above and bootstrap.log in the work folder it names. Run this again to continue.)

:done
if not defined B3VB_NOPAUSE pause
exit /b %RC%
