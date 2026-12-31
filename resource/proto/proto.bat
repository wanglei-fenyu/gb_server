@echo off
REM Generate C++ protobuf code for all resource\proto\**\*.proto into cpp_services\protobuf\<domain>\.
REM Output mirrors the domain directories; include root is cpp_services\protobuf (e.g. auth\auth.pb.h).
setlocal enabledelayedexpansion
pushd "%~dp0"

set "TARGET=..\..\cpp_services\protobuf"
if not exist "%TARGET%" mkdir "%TARGET%"

set "FILES="
for /f "delims=" %%f in ('dir /b /s *.proto') do (
    set "REL=%%f"
    set "REL=!REL:%~dp0=!"
    set "REL=!REL:\=/!"
    set "FILES=!FILES! !REL!"
)

if "!FILES!"=="" (
    echo [proto] no .proto files found
    exit /b 1
)

"..\..\tools\protoc.exe" --proto_path=. --cpp_out="%TARGET%/" !FILES!
if errorlevel 1 exit /b 1

call "%~dp0proto_go.bat"
popd
endlocal
