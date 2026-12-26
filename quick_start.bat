@echo off
REM quick_start.bat - edit LAYOUT at the top of tools\quick_start.py to launch any number of instances
REM Usage: quick_start.bat [plan, start, status, check, stop] [options]
REM Options: -t Debug or Release, -o DIR, -e ENV, -c CONFIG, -b, --delay N, --robot
where python >nul 2>nul
if errorlevel 1 (
    echo [ERROR] python not found in PATH. Install Python 3 and add it to PATH.
    exit /b 9009
)
python "%~dp0tools\quick_start.py" %*
exit /b %ERRORLEVEL%
