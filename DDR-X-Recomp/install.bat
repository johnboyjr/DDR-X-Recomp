@echo off
rem ---------------------------------------------------------------------------
rem DDR X recomp - installer. Double-click it (a window asks for your disc image), or drag
rem your Dance Dance Revolution X (USA) .iso onto this file.
rem   1. copies the files the game needs out of YOUR .iso into the "disc" folder here
rem      (about 1.4 GB; the .iso is only read, never changed)
rem   2. builds the game (build.bat: needs Python 3 and the Visual Studio 2022 C compiler)
rem Afterwards run.bat starts the game and the .iso is no longer needed.
rem Usage: install.bat [game.iso] [--check] [--all]    (see install.py)
rem ---------------------------------------------------------------------------
setlocal
cd /d "%~dp0"
where python >nul 2>nul || (echo Python 3 is needed and was not found. Install it from python.org ^(tick "Add python.exe to PATH"^), then run this again. & pause & exit /b 1)
python "%~dp0install.py" %*
if errorlevel 1 (pause & exit /b 1)
echo.
echo Building the game...
call "%~dp0build.bat"
if errorlevel 1 exit /b 1
echo.
echo All done. Start the game with run.bat
pause
