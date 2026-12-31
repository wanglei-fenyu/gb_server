@echo off
REM Generate Go protobuf code for all resource\proto\**\*.proto into go_services\protobuf\.
REM All protos share go_package "gbserver/go_services/protobuf;msgpb", so output is one
REM flat package (file names are proto basenames, must be unique across domains).
setlocal enabledelayedexpansion
pushd "%~dp0"
set "ROOT=%~dp0..\.."
set "PLUGIN=%ROOT%\tools\protoc-gen-go.exe"

if not exist "%PLUGIN%" (
    echo [proto_go] Building protoc-gen-go plugin ...
    pushd "%ROOT%\go_services"
    go build -o "%PLUGIN%" google.golang.org/protobuf/cmd/protoc-gen-go
    popd
)

if not exist "%ROOT%\go_services\protobuf" mkdir "%ROOT%\go_services\protobuf"

set "FILES="
for /f "delims=" %%f in ('dir /b /s *.proto') do (
    set "REL=%%f"
    set "REL=!REL:%~dp0=!"
    set "REL=!REL:\=/!"
    set "FILES=!FILES! !REL!"
)

"%ROOT%\tools\protoc.exe" --proto_path=. --plugin=protoc-gen-go="%PLUGIN%" --go_out="%ROOT%\go_services" --go_opt=paths=import --go_opt=module=gbserver/go_services !FILES!
if errorlevel 1 exit /b 1
echo [proto_go] Generated: go_services\protobuf\
popd
endlocal
