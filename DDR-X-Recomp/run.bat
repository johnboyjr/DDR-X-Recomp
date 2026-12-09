@echo off
rem DDR X recomp - start the game. Usage: run.bat [SLUS_217.67] [game .iso or installed disc folder]
rem With nothing given: the "disc" folder made by install.bat, if there is one.
rem Keys: arrows = pad, Enter = START, Backspace = SELECT, X = CROSS (OK), S = CIRCLE,
rem       A = SQUARE, D = TRIANGLE, Q/W = L1/R1. An Xbox-style pad works too.
rem       Tab = PC options menu (pauses the game). F11 = full screen.
rem The memory card is the "memcard0" folder next to this file.
set "ELF=%~1"
set "ISO=%~2"
if "%ELF%"=="" if exist "%~dp0disc\disc.idx" set "ELF=%~dp0disc\SLUS_217.67"
if "%ISO%"=="" if exist "%~dp0disc\disc.idx" set "ISO=%~dp0disc"
if "%ELF%"=="" set "ELF=%USERPROFILE%\Downloads\Dance Dance Revolution X\extracted\SLUS_217.67"
if "%ISO%"=="" set "ISO=%USERPROFILE%\Downloads\Dance Dance Revolution X\Dance Dance Revolution X.iso"
cd /d "%~dp0"
if not exist "%ISO%" (echo Can't find the game's disc: "%ISO%" & echo Run install.bat first - it copies the game's files from your .iso into this folder. & pause & exit /b 1)
rem Song packs: every new StepMania pack (zip or folder) in songs\ is converted to a song
rem wheel in wheels\ before the game starts (needs Python with NumPy, and FFmpeg). F2 / F3 in
rem the game switch wheels. See README.md, "Song packs".
if not exist "%~dp0songs" mkdir "%~dp0songs"
dir /b "%~dp0songs" 2>nul | findstr /v /i "\.done$ \.failed$" >nul && python "%~dp0songtools\ddrx_wheels.py" scan "%ISO%" "%~dp0songs" "%~dp0wheels"
"%~dp0gen\ddrx.exe" "%ELF%" "%ISO%" 2> "%~dp0log.txt"
if errorlevel 1 (echo.& echo The game stopped. Details are in log.txt in this folder.& pause)
