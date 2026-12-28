@echo off
setlocal enabledelayedexpansion

set "PROJECT_ROOT=%~dp0"
cd /d "%PROJECT_ROOT%"
set RES_PATH=%PROJECT_ROOT%resource
set BUILD_TYPE=
set EXE_NAME=
set SERVER_PRESET=
set APP_TYPE_VALUE=
set INSTANCE_ID=1
set ENV_FILE=
set LUA_ENTRY=
set GROUP_ID=
set WEIGHT=

:: Server presets: server_name -> exe_name, app_type_value, lua entry
:: Usage: start_process.bat -s <db|game|login|gateway|mail|chat> -t <Debug|Release> [-i 1..100] [-g 1..100] [-w 1..100] [-e .env]
::   -g group id (default 1): only game / gateway register etcd group keys
::   -w weight   (default 1): machine weight, only game

:loop
if "%~1"=="" goto :check_args
if /i "%~1"=="-t" set "BUILD_TYPE=%~2" & shift & shift & goto :loop
if /i "%~1"=="--type" set "BUILD_TYPE=%~2" & shift & shift & goto :loop
if /i "%~1"=="-n" set "EXE_NAME=%~2" & shift & shift & goto :loop
if /i "%~1"=="--name" set "EXE_NAME=%~2" & shift & shift & goto :loop
if /i "%~1"=="-s" set "SERVER_PRESET=%~2" & shift & shift & goto :loop
if /i "%~1"=="--server" set "SERVER_PRESET=%~2" & shift & shift & goto :loop
if /i "%~1"=="-i" set "INSTANCE_ID=%~2" & shift & shift & goto :loop
if /i "%~1"=="--instance" set "INSTANCE_ID=%~2" & shift & shift & goto :loop
if /i "%~1"=="-g" set "GROUP_ID=%~2" & shift & shift & goto :loop
if /i "%~1"=="--group" set "GROUP_ID=%~2" & shift & shift & goto :loop
if /i "%~1"=="-w" set "WEIGHT=%~2" & shift & shift & goto :loop
if /i "%~1"=="--weight" set "WEIGHT=%~2" & shift & shift & goto :loop
if /i "%~1"=="-e" set "ENV_FILE=%~2" & shift & shift & goto :loop
if /i "%~1"=="--env" set "ENV_FILE=%~2" & shift & shift & goto :loop
if /i "%~1"=="-a" set "APP_TYPE_VALUE=%~2" & shift & shift & goto :loop
if /i "%~1"=="--app-type" set "APP_TYPE_VALUE=%~2" & shift & shift & goto :loop
if /i "%~1"=="-h" goto :show_help
if /i "%~1"=="--help" goto :show_help
echo Unknown option: %~1
goto :show_help

:check_args
if "%BUILD_TYPE%"=="" (
    echo Build type not specified.
    :ask_type
    set /p "BUILD_TYPE=Enter build type (Debug/Release): "
    if /i "!BUILD_TYPE!"=="Debug" goto :type_ok
    if /i "!BUILD_TYPE!"=="Release" goto :type_ok
    echo Invalid input. Please enter 'Debug' or 'Release'.
    goto :ask_type
)
:type_ok

:: Validate instance id: digits only, 1..100
set "BAD_ID="
if "%INSTANCE_ID%"=="" set "BAD_ID=1"
for /f "delims=0123456789" %%A in ("%INSTANCE_ID%") do set "BAD_ID=1"
if defined BAD_ID (
    echo ERROR: Instance id must be 1..100, got %INSTANCE_ID%
    pause
    exit /b 2
)
if %INSTANCE_ID% LSS 1 (
    echo ERROR: Instance id must be 1..100, got %INSTANCE_ID%
    pause
    exit /b 2
)
if %INSTANCE_ID% GTR 100 (
    echo ERROR: Instance id must be 1..100, got %INSTANCE_ID%
    pause
    exit /b 2
)

:: Validate optional group id / weight: 1..100
if defined GROUP_ID (
    set "BAD_G="
    for /f "delims=0123456789" %%A in ("%GROUP_ID%") do set "BAD_G=1"
    if defined BAD_G (
        echo ERROR: Group id must be 1..100, got %GROUP_ID%
        pause
        exit /b 2
    )
    if %GROUP_ID% LSS 1 (
        echo ERROR: Group id must be 1..100, got %GROUP_ID%
        pause
        exit /b 2
    )
    if %GROUP_ID% GTR 100 (
        echo ERROR: Group id must be 1..100, got %GROUP_ID%
        pause
        exit /b 2
    )
)
if defined WEIGHT (
    set "BAD_W="
    for /f "delims=0123456789" %%A in ("%WEIGHT%") do set "BAD_W=1"
    if defined BAD_W (
        echo ERROR: Weight must be 1..100, got %WEIGHT%
        pause
        exit /b 2
    )
    if %WEIGHT% LSS 1 (
        echo ERROR: Weight must be 1..100, got %WEIGHT%
        pause
        exit /b 2
    )
    if %WEIGHT% GTR 100 (
        echo ERROR: Weight must be 1..100, got %WEIGHT%
        pause
        exit /b 2
    )
)

:: Resolve server preset if -s was given
if defined SERVER_PRESET (
    if /i "!SERVER_PRESET!"=="db" (
        set "EXE_NAME=db_server.exe"
        if not defined APP_TYPE_VALUE set "APP_TYPE_VALUE=1"
        set "LUA_ENTRY=server/db/main.lua"
    ) else if /i "!SERVER_PRESET!"=="game" (
        set "EXE_NAME=game_server.exe"
        if not defined APP_TYPE_VALUE set "APP_TYPE_VALUE=2"
        set "LUA_ENTRY=server/game/main.lua"
    ) else if /i "!SERVER_PRESET!"=="scene" (
        set "EXE_NAME=scene_server.exe"
        if not defined APP_TYPE_VALUE set "APP_TYPE_VALUE=3"
        set "LUA_ENTRY=server/scene/main.lua"
    ) else if /i "!SERVER_PRESET!"=="gateway" (
        set "EXE_NAME=gateway_server.exe"
        if not defined APP_TYPE_VALUE set "APP_TYPE_VALUE=4"
        set "LUA_ENTRY=server/gateway/main.lua"
    ) else if /i "!SERVER_PRESET!"=="login" (
        set "EXE_NAME=login-server.exe"
        if not defined APP_TYPE_VALUE set "APP_TYPE_VALUE=5"
        set "GO_SVC=1"
    ) else if /i "!SERVER_PRESET!"=="mail" (
        set "EXE_NAME=mail-server.exe"
        if not defined APP_TYPE_VALUE set "APP_TYPE_VALUE=6"
        set "GO_SVC=1"
    ) else if /i "!SERVER_PRESET!"=="chat" (
        set "EXE_NAME=chat-server.exe"
        if not defined APP_TYPE_VALUE set "APP_TYPE_VALUE=7"
        set "GO_SVC=1"
    ) else (
        echo Unknown server preset: !SERVER_PRESET!
        echo Available: db, game, scene, gateway, login, mail, chat
        pause
        exit /b 2
    )
)

:: Fallback: prompt for EXE_NAME if still empty
if "%EXE_NAME%"=="" (
    echo Executable name not specified.
    set /p "EXE_NAME=Enter executable name (e.g., login_server.exe): "
    if "!EXE_NAME!"=="" (
        echo Error: Executable name cannot be empty.
        pause
        exit /b 1
    )
)

:: Default app_type to 0 (global) if not resolved from preset
if "%APP_TYPE_VALUE%"=="" set "APP_TYPE_VALUE=0"

if "%ENV_FILE%"=="" set "ENV_FILE=%RES_PATH%\config\.env"

if defined GO_SVC (
    set "CLIENT_EXE=%PROJECT_ROOT%go_services\bin\%EXE_NAME%"
) else (
    set "CLIENT_EXE=%PROJECT_ROOT%build\%BUILD_TYPE%\%BUILD_TYPE%\bin\%EXE_NAME%"
)

echo Starting server...
echo Build type: %BUILD_TYPE%
echo Executable: %CLIENT_EXE%
echo Resource:   %RES_PATH%
echo Instance:   %INSTANCE_ID%
if defined GROUP_ID (echo Group:      %GROUP_ID%) else (echo Group:      1 ^(default; game / gateway only^))
if defined WEIGHT (echo Weight:     %WEIGHT%) else (echo Weight:     1 ^(default; game only^))
if defined LUA_ENTRY (
    echo Lua entry:  script/%LUA_ENTRY%
) else (
    echo Lua entry:  script/^(derived from lua.entry / service name^)
)
echo.

if not exist "%CLIENT_EXE%" (
    echo ERROR: Executable not found at %CLIENT_EXE%
    pause
    exit /b 1
)

:: Secrets are read from resource/config/.env by default (process env vars take priority, .env is the fallback).
if not exist "%ENV_FILE%" (
    echo ERROR: %ENV_FILE% not found.
    echo        Copy resource/config/.env.example to resource/config/.env and fill GB_ADMIN_TOKEN / GB_PG_PASSWORD / etc.
    pause
    exit /b 1
)

set "EXTRA_ARGS="
if defined GROUP_ID set "EXTRA_ARGS=!EXTRA_ARGS! -g %GROUP_ID%"
if defined WEIGHT set "EXTRA_ARGS=!EXTRA_ARGS! -w %WEIGHT%"
"%CLIENT_EXE%" -t %APP_TYPE_VALUE% -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%"!EXTRA_ARGS!
pause
exit /b 0

:show_help
echo Usage: %~nx0 [OPTIONS]
echo.
echo Options:
echo   -s, --server NAME   Server preset: db, game, scene, gateway, login, mail, chat
echo   -t, --type TYPE     Build type: Debug or Release
echo   -i, --instance ID   Instance id 1..100 (default: 1; port = base + app_type*stride + id - 1)
echo   -g, --group ID      Group id 1..100 (default: 1; only game / gateway register group keys)
echo   -w, --weight N      Machine weight 1..100 (default: 1; only game: higher gets more players)
echo   -e, --env FILE      .env path (default: resource\config\.env)
echo   -n, --name NAME     Executable name (e.g., game_server.exe)
echo   -a, --app-type N    APP_TYPE value (only meaningful with -n; preset sets it automatically)
echo   -h, --help          Show this help message
echo.
echo Lua entry is derived per service (config.yml lua.entry overrides):
echo   db -^> server/db/main.lua      game -^> server/game/main.lua
echo   scene -^> server/scene/main.lua gateway -^> server/gateway/main.lua
echo   Go services (login=5, mail=6, chat=7) use go_services\bin\^<name^>-server.exe
echo.
echo Examples:
echo   %~nx0 -s login -t Debug
echo   %~nx0 -s gateway -t Debug -i 2
echo   %~nx0 -s game -t Debug -i 2 -g 2 -w 3
echo   %~nx0 -s mail -t Debug
echo   %~nx0 -n game_server.exe -t Debug -a 2
pause
exit /b 0
