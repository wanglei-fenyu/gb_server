@echo off
REM Generate Go protobuf code from resource/proto/*.proto into go_services\protobuf\.
REM Counterpart of the C++ proto.bat; proto.bat calls this script at the end.
setlocal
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
"%ROOT%\tools\protoc.exe" --proto_path=. --plugin=protoc-gen-go="%PLUGIN%" --go_out="%ROOT%\go_services\protobuf" --go_opt=paths=source_relative *.proto
echo [proto_go] Generated: go_services\protobuf\
popd
endlocal
