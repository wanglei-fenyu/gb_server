@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

REM Parse args: build.bat [rebuild]   pass "rebuild" to clean build dir first
set REBUILD=0
if /i "%~1"=="rebuild" set REBUILD=1

echo ==========================================
echo Start Windows build flow
echo ==========================================

if %REBUILD%==1 (
    echo [rebuild] detected, cleaning build directory...
    if exist "build" (
        rmdir /s /q "build"
        echo [rebuild] build directory removed
    ) else (
        echo [rebuild] build directory not found, skip cleaning
    )
    echo.
)

REM Set up VS 2026 environment
echo Initializing Visual Studio 2026 x64 environment...
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64

REM Verify compiler is available
where cl >nul 2>nul
if %errorlevel% neq 0 (
    echo ERROR: VS environment init failed
    pause
    exit /b 1
)
echo VS x64 environment initialized successfully!
echo.

echo Step 1/3: Install dependencies (conan install)...
echo   Export patched recipes (grpc C3539 + cpprestsdk stdext, VS2026 fixes)...
conan export --name grpc --version 1.82.0 tools/conan/grpc
if %errorlevel% neq 0 (
    echo ERROR: grpc patched recipe export failed
    pause
    exit /b %errorlevel%
)
conan export --name cpprestsdk --version 2.10.19 tools/conan/cpprestsdk
if %errorlevel% neq 0 (
    echo ERROR: cpprestsdk patched recipe export failed
    pause
    exit /b %errorlevel%
)
echo   Patched recipes exported
conan install . -pr=profiles/msvc_debug_pr --build=missing
if %errorlevel% neq 0 (
    echo ERROR: conan install failed
    pause
    exit /b %errorlevel%
)
echo Step 1/3 done!
echo.

echo Step 2/3: Generate build files (cmake configure)...
cmake --preset conan-debug
if %errorlevel% neq 0 (
    echo ERROR: cmake configure failed
    pause
    exit /b %errorlevel%
)
echo Step 2/3 done!
echo.

echo ==========================================
echo About to run step 3/3: build project
echo ==========================================
echo.
echo Command: cmake --build --preset conan-debug --parallel
echo.
set /p confirm="Continue to build? (Y/N): "

if /i "!confirm!" neq "Y" (
    echo Build cancelled by user
    pause
    exit /b 0
)

echo.
echo Step 3/3: Building project...
cmake --build --preset conan-debug --parallel
if %errorlevel% neq 0 (
    echo ERROR: cmake build failed
    pause
    exit /b %errorlevel%
)

echo.
echo ==========================================
echo Build completed successfully!
echo ==========================================
echo.
echo Output directory: build\Debug\Debug\bin
pause
