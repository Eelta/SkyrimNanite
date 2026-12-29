@echo off
setlocal
cd /d "%~dp0"
py -3 -B -c "import sys, tkinter; sys.exit(sys.version_info < (3,10))" >nul 2>&1
if not errorlevel 1 (
  py -3 -B "scripts\SkyrimNanite.py" "%~1"
  goto done
)
python -B -c "import sys, tkinter; sys.exit(sys.version_info < (3,10))" >nul 2>&1
if errorlevel 1 (
  echo Install Python 3.10 or newer with Tcl/Tk support, then try again.
  pause
  exit /b 1
)
python -B "scripts\SkyrimNanite.py" "%~1"
:done
if errorlevel 1 (
  echo Could not open the builder. Extract the entire kit before running it.
  pause
  exit /b 1
)
