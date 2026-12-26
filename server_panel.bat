@echo off
REM server_panel.bat - open the gb_server control panel (local web UI, services run without console windows)
REM Usage: server_panel.bat [--port 8899] [-t Debug|Release] [-o DIR] [--no-browser]
setlocal
where python >nul 2>nul
if errorlevel 1 (
    echo [ERROR] python not found in PATH. Install Python 3 and add it to PATH.
    exit /b 9009
)
cd /d "%~dp0"
where pythonw >nul 2>nul
if not errorlevel 1 (
    start "" pythonw "%~dp0tools\server_panel.py" %*
    exit /b 0
)
python "%~dp0tools\server_panel.py" %*
exit /b %ERRORLEVEL%
