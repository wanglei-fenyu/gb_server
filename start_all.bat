@echo off
setlocal enabledelayedexpansion

:: start_all.bat - launch the full server set (one window per process)
:: Usage: start_all.bat [-t Debug|Release] [-i instance_id]
:: Default: Debug, instance_id=1. For -i >1, config.yml instances must include
:: that id, or use tools/gen_deploy.py to generate a deployment directory first.

set "PROJECT_ROOT=%~dp0"
set "BUILD_TYPE=Debug"
set "INSTANCE_ID=1"

:loop
if "%~1"=="" goto :check_args
if /i "%~1"=="-t" (set "BUILD_TYPE=%~2" & shift & shift & goto :loop)
if /i "%~1"=="--type" (set "BUILD_TYPE=%~2" & shift & shift & goto :loop)
if /i "%~1"=="-i" (set "INSTANCE_ID=%~2" & shift & shift & goto :loop)
if /i "%~1"=="--instance" (set "INSTANCE_ID=%~2" & shift & shift & goto :loop)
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

set "RES_PATH=%PROJECT_ROOT%res"
set "ENV_FILE=%RES_PATH%\config\.env"
set "CFG_FILE=%RES_PATH%\config\config.yml"
set "BIN_DIR=%PROJECT_ROOT%build\%BUILD_TYPE%\%BUILD_TYPE%\bin"
set "GO_EXE=%PROJECT_ROOT%services\template\bin\template-server.exe"

if not exist "%ENV_FILE%" (
    echo ERROR: %ENV_FILE% not found.
    echo        Copy res\config\.env.example to res\config\.env and fill GB_ADMIN_TOKEN / GB_PG_PASSWORD / etc.
    exit /b 1
)
if not exist "%CFG_FILE%" (
    echo ERROR: %CFG_FILE% not found.
    exit /b 1
)

set "MISSING=0"
for %%E in (db_server.exe login_server.exe gateway_server.exe scene_server.exe) do (
    if not exist "%BIN_DIR%\%%E" (
        echo ERROR: Missing C++ exe: %BIN_DIR%\%%E
        set "MISSING=1"
    )
)
if "!MISSING!"=="1" (
    echo        Build first: build.bat   or   cmake --build --preset conan-debug --parallel
    exit /b 1
)

:: 端口提示按 config.yml 的 port_bases + type_slot * port_stride + (id - 1) 计算，不写死基准端口。
:: type_slot 由 APP_TYPE 唯一 bit 决定：dbmgr(1)=0 login(8)=3 space(32)=5 gateway(128)=7 template(256)=8
set "PORT_STRIDE=100"
set "ADMIN_BASE=30000"
set "GO_HTTP_BASE=18000"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"^port_stride:" "%CFG_FILE%"') do set /a "PORT_STRIDE=%%a"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"  admin:" "%CFG_FILE%"') do set /a "ADMIN_BASE=%%a"
for /f "tokens=2 delims=:" %%a in ('findstr /r /c:"  go_http:" "%CFG_FILE%"') do set /a "GO_HTTP_BASE=%%a"
set /a "OFFSET=INSTANCE_ID-1"
set /a "DB_ADM=ADMIN_BASE+0*PORT_STRIDE+OFFSET"
set /a "LOGIN_ADM=ADMIN_BASE+3*PORT_STRIDE+OFFSET"
set /a "SPACE_ADM=ADMIN_BASE+5*PORT_STRIDE+OFFSET"
set /a "GW_ADM=ADMIN_BASE+7*PORT_STRIDE+OFFSET"
set /a "TPL_HTTP=GO_HTTP_BASE+8*PORT_STRIDE+OFFSET"

echo Starting gb_server  [Build=%BUILD_TYPE%, Instance=%INSTANCE_ID%]
echo   dbmgr    admin=127.0.0.1:%DB_ADM%
echo   login    admin=127.0.0.1:%LOGIN_ADM%
echo   space    admin=127.0.0.1:%SPACE_ADM%
echo   gateway  admin=127.0.0.1:%GW_ADM%
echo   template go_http=127.0.0.1:%TPL_HTTP%   (if built)
echo.

start "dbmgr (admin %DB_ADM%)" cmd /k ""%BIN_DIR%\db_server.exe" -t 1 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%""
start "login (admin %LOGIN_ADM%)" cmd /k ""%BIN_DIR%\login_server.exe" -t 8 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%""
start "space (admin %SPACE_ADM%)" cmd /k ""%BIN_DIR%\scene_server.exe" -t 32 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%""
start "gateway (admin %GW_ADM%)" cmd /k ""%BIN_DIR%\gateway_server.exe" -t 128 -i %INSTANCE_ID% -r "%RES_PATH%" -e "%ENV_FILE%""

if exist "%GO_EXE%" (
    set "GB_CONFIG_FILE=%CFG_FILE%"
    set "GB_ENV_FILE=%ENV_FILE%"
    set "GB_INSTANCE_ID=%INSTANCE_ID%"
    start "template (http %TPL_HTTP%)" cmd /k ""%GO_EXE%""
) else (
    echo [SKIP] Go template exe not found: %GO_EXE%
    echo        Build it with: cd services\template ^&^& make build
)

echo.
echo All windows launched. Check health: python tools\check_health.py --ports %LOGIN_ADM%,%GW_ADM%,%SPACE_ADM%,%DB_ADM%
echo Stop all: stop_all.bat
exit /b 0

:show_help
echo Usage: %~nx0 [OPTIONS]
echo.
echo Options:
echo   -t, --type TYPE       Build type: Debug or Release (default: Debug)
echo   -i, --instance ID     Instance id 1..100 (default: 1)
echo   -h, --help            Show this help message
echo.
echo Examples:
echo   %~nx0
echo   %~nx0 -t Release
echo   %~nx0 -i 2        requires instances in config.yml to include 2
echo.
echo For multi-instance deployment, prefer:
echo   python tools\gen_deploy.py --login 3 --gateway 3 --template 1 --force
echo   deploy\start_all.bat     (stop: deploy\stop_all.bat)
exit /b 0
