@echo off
setlocal
rem Generate/complete resource\config\.env from .env.example and sync deploy\prometheus\secrets\admin_token.
rem Equivalent to tools/init_env.sh; logic lives in tools\init_env.py.
rem
rem Usage:
rem   tools\init_env.bat
rem   tools\init_env.bat --host-ip 192.168.31.124
rem   tools\init_env.bat --force-token

where python >nul 2>nul
if errorlevel 1 (
    echo [ERROR] python not found in PATH. Install Python 3 and add it to PATH.
    exit /b 1
)

python "%~dp0init_env.py" %*
if errorlevel 1 (
    echo [ERROR] init_env failed
    exit /b 1
)
exit /b 0
