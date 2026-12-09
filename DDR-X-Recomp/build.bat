@echo off
rem Everything below is also written to build_log.txt (so problems can be looked at later).
if defined DDRX_BUILD_INNER goto inner
set DDRX_BUILD_INNER=1
call "%~f0" %* > "%~dp0build_log.txt" 2>&1
set "RC=%ERRORLEVEL%"
set DDRX_BUILD_INNER=
type "%~dp0build_log.txt"
if not "%RC%"=="0" (echo. & echo BUILD FAILED - the game was NOT updated. Details are in build_log.txt & pause)
exit /b %RC%
:inner
setlocal
rem ---------------------------------------------------------------------------
rem DDR X recomp - Windows build (Visual Studio 2022 C compiler + Python 3).
rem Usage:  build.bat [path\to\SLUS_217.67]
rem SLUS_217.67 comes from YOUR disc: install.bat copies it (and the rest of the game's
rem files) out of your .iso into the "disc" folder here, and that copy is used.
rem Without an installed disc: %USERPROFILE%\Downloads\Dance Dance Revolution X\extracted\SLUS_217.67
rem ---------------------------------------------------------------------------
set "ELF=%~1"
if "%ELF%"=="" if exist "%~dp0disc\disc.idx" set "ELF=%~dp0disc\SLUS_217.67"
if "%ELF%"=="" set "ELF=%USERPROFILE%\Downloads\Dance Dance Revolution X\extracted\SLUS_217.67"
if not exist "%ELF%" (echo Can't find "%ELF%" - run install.bat first, it copies the game's files from your .iso & exit /b 1)
set "HERE=%~dp0"

echo [1/3] Recompiling the game's program into C...
rem Skipped when gen\ already holds code made by this same recomp.py + overrides.txt:
rem after a runtime-only update just run build.bat again and it only redoes what changed.
set "REGEN=1"
if exist "%HERE%gen\files.txt" if exist "%HERE%gen\recomp.py.last" if exist "%HERE%gen\overrides.txt.last" (
  fc /b "%HERE%recomp.py" "%HERE%gen\recomp.py.last" >nul 2>nul && fc /b "%HERE%overrides.txt" "%HERE%gen\overrides.txt.last" >nul 2>nul && set "REGEN=0"
)
rem The Options / Information / Workout screens (DATA00-02.BIN next to the program) are part
rem of the game code: if they are there now and gen\ was made without them, make it again.
for %%i in ("%ELF%") do set "ELFDIR=%%~dpi"
if exist "%ELFDIR%DATA00.BIN" if not exist "%HERE%gen\ovl_1.c" set "REGEN=1"
if "%REGEN%"=="1" (
  python "%HERE%recomp.py" "%ELF%" "%HERE%gen" || (echo Python failed - is Python 3 installed? & exit /b 1)
  del /q "%HERE%gen\*.obj" "%HERE%gen\*.c.last" 2>nul
  copy /y "%HERE%recomp.py" "%HERE%gen\recomp.py.last" >nul
  copy /y "%HERE%overrides.txt" "%HERE%gen\overrides.txt.last" >nul
) else (
  echo     game code unchanged - skipped
)
copy /y "%HERE%rt\*.c" "%HERE%gen\" >nul
copy /y "%HERE%rt\*.h" "%HERE%gen\" >nul
rem VU1 (3D unit) programs the game has run (saved in vu1progs by the game) -> compiled C.
rem First play: the game saves them; build again and the 3D stages use the compiled versions.
python "%HERE%vu1recomp.py" "%HERE%vu1progs" "%HERE%gen\vu1gen.h" || (echo Python failed - is Python 3 installed? & exit /b 1)
fc /b "%HERE%gen\vu1gen.h" "%HERE%gen\vu1gen.h.last" >nul 2>nul || (del /q "%HERE%gen\vu1.obj" 2>nul & copy /y "%HERE%gen\vu1gen.h" "%HERE%gen\vu1gen.h.last" >nul)
del /q "%HERE%gen\plat_posix.c" 2>nul
rem a changed header: rt.h / plat.h are used by every file (rebuild everything);
rem gs_gl.h / glapi.h only by gs.c, ipu_tables.h only by ipu.c
for %%h in ("%HERE%rt\*.h") do (
  fc /b "%%~fh" "%HERE%gen\%%~nxh.last" >nul 2>nul || (call :header_changed "%%~nxh" & copy /y "%%~fh" "%HERE%gen\%%~nxh.last" >nul)
)
goto after_headers
:header_changed
if /i "%~1"=="gs_gl.h" (del /q "%HERE%gen\gs.obj" 2>nul & exit /b)
if /i "%~1"=="glapi.h" (del /q "%HERE%gen\gs.obj" "%HERE%gen\plat_win32.obj" 2>nul & exit /b)
if /i "%~1"=="ipu_tables.h" (del /q "%HERE%gen\ipu.obj" 2>nul & exit /b)
del /q "%HERE%gen\*.obj" "%HERE%gen\*.c.last" 2>nul
exit /b
:after_headers

echo [2/3] Finding the Visual Studio C compiler...
where cl >nul 2>nul
if errorlevel 1 (
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul
)
where cl >nul 2>nul || (echo No C compiler found. In Visual Studio Installer add "Desktop development with C++". & exit /b 1)

echo [3/3] Compiling the files that changed...
cd /d "%HERE%gen"
set ALL=
for /f "usebackq" %%f in ("files.txt") do call set "ALL=%%ALL%% %%f"
set "ALL=%ALL% rt.c kernel.c hw.c cpu2.c iop.c cdvd.c dma.c vu1.c gs.c mc.c iopcpu.c spu2.c ipu.c wheels.c lights.c plat_win32.c"
set CHANGED=
for %%f in (%ALL%) do (
  if not exist "%%~nf.obj" (call set "CHANGED=%%CHANGED%% %%f") else (fc /b "%%f" "%%f.last" >nul 2>nul || call set "CHANGED=%%CHANGED%% %%f")
)
if defined CHANGED (
  echo    %CHANGED%
  rem /MP2: two files at a time. Unlimited /MP ran the compiler out of memory on a laptop
  rem ("D8040 error creating or communicating with child process"), so nothing got built.
  cl /nologo /c /O2 /GS- /std:c11 /w /MP2 /D_CRT_SECURE_NO_WARNINGS %CHANGED% || (echo Compile failed. & exit /b 1)
  for %%f in (%CHANGED%) do copy /y "%%f" "%%f.last" >nul
) else (
  echo     nothing changed
)
set OBJS=
for %%f in (%ALL%) do call set "OBJS=%%OBJS%% %%~nf.obj"
link /nologo /OUT:ddrx.exe %OBJS% user32.lib gdi32.lib winmm.lib opengl32.lib setupapi.lib hid.lib /STACK:33554432 || (echo Link failed. & exit /b 1)
echo.
echo Built "%HERE%gen\ddrx.exe". Start it with run.bat
