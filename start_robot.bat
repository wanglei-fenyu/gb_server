@echo off
setlocal enabledelayedexpansion

:: start_robot.bat - configurable test/load robot
:: Reads resource/config/robot.yml by default (including target.login_url).
:: Use -login URL or -i ID to override the login target explicitly.
:: Prereq: db/game/gateway/login ready, and go_services\bin\robot.exe built.

set "PROJECT_ROOT=%~dp0"
set "INSTANCE_ID="
set "LOGIN_ARG="
set "EXTRA_ARGS="

:loop
if "%~1"=="" goto :check_args
if /i "%~1"=="-i" (set "INSTANCE_ID=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-login" (set "EXTRA_ARGS=!EXTRA_ARGS! -login ""%~2""" & shift & shift & goto :loop)
if /i "%~1"=="-c" (set "EXTRA_ARGS=!EXTRA_ARGS! -config ""%~2""" & shift & shift & goto :loop)
if /i "%~1"=="-u" (set "EXTRA_ARGS=!EXTRA_ARGS! -u ""%~2""" & shift & shift & goto :loop)
if /i "%~1"=="-p" (set "EXTRA_ARGS=!EXTRA_ARGS! -p ""%~2""" & shift & shift & goto :loop)
if /i "%~1"=="-n" (set "EXTRA_ARGS=!EXTRA_ARGS! -n %~2" & shift & shift & goto :loop)
if /i "%~1"=="-t" (set "EXTRA_ARGS=!EXTRA_ARGS! -timeout %~2" & shift & shift & goto :loop)
if /i "%~1"=="-h" goto :show_help
set "EXTRA_ARGS=!EXTRA_ARGS! %~1"
shift
goto :loop

:check_args
if defined INSTANCE_ID (
    set "CFG_FILE=%PROJECT_ROOT%resource\config\config.yml"
    set "PORT_STRIDE=100"
    set "GO_HTTP_BASE=18000"
    for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"^port_stride:" "%CFG_FILE%"') do set /a "PORT_STRIDE=%%a"
    for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"  go_http:" "%CFG_FILE%"') do set /a "GO_HTTP_BASE=%%a"
    set /a "LOGIN_HTTP=GO_HTTP_BASE+5*PORT_STRIDE+INSTANCE_ID-1"
    set "LOGIN_ARG=-login ""http://127.0.0.1:!LOGIN_HTTP!"""
)

set "ROBOT_EXE=%PROJECT_ROOT%go_services\bin\robot.exe"
if not exist "%ROBOT_EXE%" (
    echo ERROR: %ROBOT_EXE% not found
    echo        Build first: cd go_services ^&^& go build -trimpath -o bin\robot.exe .\cmd\robot
    exit /b 1
)

echo Running robot: !LOGIN_ARG! args=!EXTRA_ARGS!
"%ROBOT_EXE%" !LOGIN_ARG! !EXTRA_ARGS!
exit /b %ERRORLEVEL%

:show_help
echo Usage: %~nx0 [OPTIONS]
echo   -i ID             Derive local login go_http port from config.yml (overrides robot.yml login_url)
echo   -login URL        Override target.login_url in robot.yml
echo   -c PATH           Pass -config PATH to robot (default resource/config/robot.yml)
echo   -u USERNAME       Override account (single fixed account)
echo   -p PASSWORD       Override password
echo   -n COUNT          Override client_echo message count
echo   -t TIMEOUT        Override per-step timeout (e.g. 5s)
echo   -cases 1,2,3      Override cases array; also supports @scenario
echo   -keep-alive       Stay connected to gate with periodic heartbeat (Ctrl+C to stop)
echo   -ping-interval D  Keep-alive heartbeat interval (e.g. 5s, default 5s)
echo   -echo-interval D  Optional keep-alive echo interval (e.g. 2s, 0=off)
echo   -dry-run          Print execution plan without network calls
echo   -list             List all registered cases
echo   Any other option is forwarded to robot.exe (e.g. -concurrency 50 -duration 30s)
echo   -h                Show this help
exit /b 0
