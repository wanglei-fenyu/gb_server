@echo off
setlocal enabledelayedexpansion

:: start_all.bat - launch the full server set (one window per process)
:: Usage: start_all.bat [-t Debug|Release] [-i instance_id] [-g group_id] [-w weight]
:: Default: Debug, instance_id=1, group=1, weight=1.
::   -g group id passed to game / gateway; -w weight passed to game only.
:: For -i >1, config.yml instances must include that id, or use tools/gen_deploy.py
:: to generate a deployment directory first.

set "PROJECT_ROOT=%~dp0"
cd /d "%PROJECT_ROOT%"
set "BUILD_TYPE=Debug"
set "INSTANCE_ID=1"
set "GROUP_ID=1"
set "WEIGHT=1"

:loop
if "%~1"=="" goto :check_args
if /i "%~1"=="-t" (set "BUILD_TYPE=%~2" & shift & shift & goto :loop)
if /i "%~1"=="--type" (set "BUILD_TYPE=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-i" (set "INSTANCE_ID=%~2" & shift & shift & goto :loop)
if /i "%~1"=="--instance" (set "INSTANCE_ID=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-g" (set "GROUP_ID=%~2" & shift & shift & goto :loop)
if /i "%~1"=="--group" (set "GROUP_ID=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-w" (set "WEIGHT=%~2" & shift & shift & goto :loop)
if /i "%~1"=="--weight" (set "WEIGHT=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-h" goto :show_help
if /i "%~1"=="--help" goto :show_help
echo Unknown option: %~1
goto :show_help

:check_args
if /i not "%BUILD_TYPE%"=="Debug" if /i not "%BUILD_TYPE%"=="Release" (
    echo ERROR: Build type must be Debug or Release, got "%BUILD_TYPE%"
    exit /b 2
)
if "%INSTANCE_ID%"=="" (
    echo ERROR: Instance id must be 1..100
    exit /b 2
)
for /f "delims=0123456789" %%a in ("%INSTANCE_ID%") do (
    echo ERROR: Instance id must be 1..100, got "%INSTANCE_ID%"
    exit /b 2
)
if %INSTANCE_ID% LSS 1 (
    echo ERROR: Instance id must be 1..100
    exit /b 2
)
if %INSTANCE_ID% GTR 100 (
    echo ERROR: Instance id must be 1..100
    exit /b 2
)
for %%V in (GROUP_ID WEIGHT) do (
    if not "!%%V!"=="" (
        for /f "delims=0123456789" %%a in ("!%%V!") do (
            echo ERROR: !%%V! must be 1..100, got "!%%V!"
            exit /b 2
        )
        if !%%V! LSS 1 (
            echo ERROR: !%%V! must be 1..100
            exit /b 2
        )
        if !%%V! GTR 100 (
            echo ERROR: !%%V! must be 1..100
            exit /b 2
        )
    )
)

set "RES_PATH=%PROJECT_ROOT%resource"
set "ENV_FILE=%RES_PATH%\config\.env"
set "CFG_FILE=%RES_PATH%\config\config.yml"
set "BIN_DIR=%PROJECT_ROOT%build\%BUILD_TYPE%\%BUILD_TYPE%\bin"
set "GO_BIN_DIR=%PROJECT_ROOT%go_services\bin"

if not exist "%ENV_FILE%" (
    echo ERROR: %ENV_FILE% not found.
    echo        Copy resource\config\.env.example to resource\config\.env and fill GB_ADMIN_TOKEN / GB_PG_PASSWORD / etc.
    exit /b 1
)
if not exist "%CFG_FILE%" (
    echo ERROR: %CFG_FILE% not found.
    exit /b 1
)

set "MISSING=0"
for %%E in (db_server.exe game_server.exe scene_server.exe gateway_server.exe) do (
    if not exist "%BIN_DIR%\%%E" (
        echo ERROR: Missing C++ exe: %BIN_DIR%\%%E
        set "MISSING=1"
    )
)
if "!MISSING!"=="1" (
    echo        Build first: build.bat   or   cmake --build --preset conan-debug --parallel
    exit /b 1
)

:: Port hints are computed from config.yml: port_bases + app_type * port_stride + (id - 1); no hardcoded bases.
:: APP_TYPE is contiguous: db=1 game=2 scene=3 gateway=4 login=5 mail=6 chat=7
set "PORT_STRIDE=100"
set "ADMIN_BASE=30000"
set "GO_HTTP_BASE=18000"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"^port_stride:" "%CFG_FILE%"') do set /a "PORT_STRIDE=%%a"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"  admin:" "%CFG_FILE%"') do set /a "ADMIN_BASE=%%a"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"  go_http:" "%CFG_FILE%"') do set /a "GO_HTTP_BASE=%%a"
set /a "OFFSET=INSTANCE_ID-1"
set /a "DB_ADM=ADMIN_BASE+1*PORT_STRIDE+OFFSET"
set /a "GAME_ADM=ADMIN_BASE+2*PORT_STRIDE+OFFSET"
set /a "SCENE_ADM=ADMIN_BASE+3*PORT_STRIDE+OFFSET"
set /a "GW_ADM=ADMIN_BASE+4*PORT_STRIDE+OFFSET"
set /a "LOGIN_HTTP=GO_HTTP_BASE+5*PORT_STRIDE+OFFSET"
set /a "MAIL_HTTP=GO_HTTP_BASE+6*PORT_STRIDE+OFFSET"
set /a "CHAT_HTTP=GO_HTTP_BASE+7*PORT_STRIDE+OFFSET"

echo Starting gb_server  [Build=%BUILD_TYPE%, Instance=%INSTANCE_ID%, Group=%GROUP_ID%, Weight=%WEIGHT%]
echo   db      admin=127.0.0.1:%DB_ADM%
echo   game    admin=127.0.0.1:%GAME_ADM%
echo   scene   admin=127.0.0.1:%SCENE_ADM%
echo   gateway admin=127.0.0.1:%GW_ADM%
echo   login   go_http=127.0.0.1:%LOGIN_HTTP%   (if built)
echo   mail    go_http=127.0.0.1:%MAIL_HTTP%   (if built)
echo   chat    go_http=127.0.0.1:%CHAT_HTTP%   (if built)
echo.

start "db%INSTANCE_ID% (admin %DB_ADM%)" cmd /k ""%BIN_DIR%\db_server.exe" -t 1 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%""
start "game%INSTANCE_ID% (admin %GAME_ADM%, group %GROUP_ID%, weight %WEIGHT%)" cmd /k ""%BIN_DIR%\game_server.exe" -t 2 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%" -g %GROUP_ID% -w %WEIGHT%"
start "scene%INSTANCE_ID% (admin %SCENE_ADM%)" cmd /k ""%BIN_DIR%\scene_server.exe" -t 3 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%""
start "gateway%INSTANCE_ID% (admin %GW_ADM%, group %GROUP_ID%)" cmd /k ""%BIN_DIR%\gateway_server.exe" -t 4 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%" -g %GROUP_ID%"

if exist "%GO_BIN_DIR%\login-server.exe" (
    start "login%INSTANCE_ID% (http %LOGIN_HTTP%)" cmd /k ""%GO_BIN_DIR%\login-server.exe" -t 5 -i %INSTANCE_ID% -e "%ENV_FILE%" -r "%RES_PATH%""
) else (
    echo [SKIP] Go login-server.exe not found: %GO_BIN_DIR%\login-server.exe
    echo        Build it with: cd go_services ^&^& go build -o bin\login-server.exe .\cmd\login
)
if exist "%GO_BIN_DIR%\mail-server.exe" (
    start "mail%INSTANCE_ID% (http %MAIL_HTTP%)" cmd /k ""%GO_BIN_DIR%\mail-server.exe" -t 6 -i %INSTANCE_ID% -e "%ENV_FILE%" -r "%RES_PATH%""
) else (
    echo [SKIP] Go mail-server.exe not found: %GO_BIN_DIR%\mail-server.exe
    echo        Build it with: cd go_services ^&^& go build -o bin\mail-server.exe .\cmd\mail
)
if exist "%GO_BIN_DIR%\chat-server.exe" (
    start "chat%INSTANCE_ID% (http %CHAT_HTTP%)" cmd /k ""%GO_BIN_DIR%\chat-server.exe" -t 7 -i %INSTANCE_ID% -e "%ENV_FILE%" -r "%RES_PATH%""
) else (
    echo [SKIP] Go chat-server.exe not found: %GO_BIN_DIR%\chat-server.exe
    echo        Build it with: cd go_services ^&^& go build -o bin\chat-server.exe .\cmd\chat
)

echo.
echo All windows launched. Check health: python tools\check_health.py --ports %GW_ADM%,%SCENE_ADM%,%GAME_ADM%,%DB_ADM%
echo Stop all: stop_all.bat
exit /b 0

:show_help
echo Usage: %~nx0 [OPTIONS]
echo.
echo Options:
echo   -t, --type TYPE       Build type: Debug or Release (default: Debug)
echo   -i, --instance ID     Instance id 1..100 (default: 1)
echo   -g, --group ID        Group id 1..100 (default: 1; passed to game / gateway)
echo   -w, --weight N        Machine weight 1..100 (default: 1; passed to game)
echo   -h, --help            Show this help message
echo.
echo Examples:
echo   %~nx0
echo   %~nx0 -t Release
echo   %~nx0 -i 2        requires instances in config.yml to include 2
echo.
echo For multi-instance deployment, prefer:
echo   python tools\gen_deploy.py --login 3 --gateway 3 --scene 1 --mail 1 --chat 1 --force
echo   deploy\start_all.bat     (stop: deploy\stop_all.bat)
exit /b 0
