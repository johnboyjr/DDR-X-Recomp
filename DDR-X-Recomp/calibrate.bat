@echo off
rem ---------------------------------------------------------------------------
rem DDR X recomp - camera calibration. Drag the slow-motion video of the camera test
rem (in the game: Tab -> Timing -> Camera test) onto this file, or double-click it and
rem choose the video. It works out how far this PC's sound is behind its picture and how
rem long the screen takes to answer a tap, and saves a timing offset for the game's
rem Timing page ("Use the camera test's result"). Needs Python with NumPy, and FFmpeg.
rem Usage: calibrate.bat [video file]        (see songtools\camcal.py)
rem ---------------------------------------------------------------------------
cd /d "%~dp0"
python "%~dp0songtools\camcal.py" %*
echo.
pause
