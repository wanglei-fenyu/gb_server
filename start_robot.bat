@echo off
setlocal enabledelayedexpansion

:: start_robot.bat — 一键全链路自测机器人
:: 流程：注册 → 登录（含选址 / game 玩家登录）→ 连 gate → ping/pong → 客户端消息 → echo 回包
:: 前置：start_all.bat 启动的 db/game/gateway/login 已就绪，且 go_services\bin\robot.exe 已编译。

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
    echo ERROR: 未找到 %ROBOT_EXE%
    echo        先编译：cd go_services ^&^& go build -trimpath -o bin\robot.exe .\cmd\robot
    exit /b 1
)

echo Running robot: login=http://127.0.0.1:%LOGIN_HTTP% user=%USERNAME% n=%COUNT%
"%ROBOT_EXE%" -login "http://127.0.0.1:%LOGIN_HTTP%" -u "%USERNAME%" -p "%PASSWORD%" -n %COUNT% -timeout %TIMEOUT%
exit /b %ERRORLEVEL%

:show_help
echo Usage: %~nx0 [OPTIONS]
echo   -i ID        实例号（默认 1，决定 login 的 go_http 端口）
echo   -u USERNAME  自测账号（默认 robot）
echo   -p PASSWORD  自测密码（默认 robot_pass）
echo   -n COUNT     业务消息条数（默认 3）
echo   -t TIMEOUT   单次网络超时（默认 5s）
echo   -h           本帮助
exit /b 0
