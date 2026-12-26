@echo off
setlocal enabledelayedexpansion

:: start_robot.bat - one-shot end-to-end self-test robot
:: Flow: register, login (pick game / game player login), connect gate, ping/pong, client messages, echo reply
:: Prereq: db/game/gateway/login from start_all.bat are ready, and go_services\bin\robot.exe is built.

set "PROJECT_ROOT=%~dp0"
set "INSTANCE_ID=1"
set "USERNAME=robot"
set "PASSWORD=robot_pass"
set "COUNT=3"
set "TIMEOUT=5s"
set "CFG_FILE=%PROJECT_ROOT%res\config\config.yml"

:loop
if "%~1"=="" goto :check_args
if /i "%~1"=="-i" (set "INSTANCE_ID=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-u" (set "USERNAME=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-p" (set "PASSWORD=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-n" (set "COUNT=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-t" (set "TIMEOUT=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-h" goto :show_help
echo Unknown option: %~1
goto :show_help

:check_args
set "PORT_STRIDE=100"
set "GO_HTTP_BASE=18000"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"^port_stride:" "%CFG_FILE%"') do set /a "PORT_STRIDE=%%a"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"  go_http:" "%CFG_FILE%"') do set /a "GO_HTTP_BASE=%%a"
set /a "LOGIN_HTTP=GO_HTTP_BASE+5*PORT_STRIDE+INSTANCE_ID-1"

set "ROBOT_EXE=%PROJECT_ROOT%go_services\bin\robot.exe"
if not exist "%ROBOT_EXE%" (
    echo ERROR: %ROBOT_EXE% not found
    echo        Build first: cd go_services ^&^& go build -trimpath -o bin\robot.exe .\cmd\robot
    exit /b 1
)

echo Running robot: login=http://127.0.0.1:%LOGIN_HTTP% user=%USERNAME% n=%COUNT%
"%ROBOT_EXE%" -login "http://127.0.0.1:%LOGIN_HTTP%" -u "%USERNAME%" -p "%PASSWORD%" -n %COUNT% -timeout %TIMEOUT%
exit /b %ERRORLEVEL%

:show_help
echo Usage: %~nx0 [OPTIONS]
echo   -i ID        Instance id (default 1, decides login go_http port)
echo   -u USERNAME  Test account (default robot)
echo   -p PASSWORD  Test password (default robot_pass)
echo   -n COUNT     Number of business messages (default 3)
echo   -t TIMEOUT   Per-request network timeout (default 5s)
echo   -h           Show this help
exit /b 0
