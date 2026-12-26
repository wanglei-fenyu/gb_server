@echo off
REM 由 res/proto/*.proto 生成 Go 侧 protobuf 代码到 go_services\protobuf\。
REM 与 C++ 侧 proto.bat 对应；proto.bat 会在末尾自动调用本脚本。
setlocal
pushd "%~dp0"
set "ROOT=%~dp0..\.."
set "PLUGIN=%ROOT%\tools\protoc-gen-go.exe"

if not exist "%PLUGIN%" (
    echo [proto_go] 编译 protoc-gen-go 插件 ...
    pushd "%ROOT%\go_services"
    go build -o "%PLUGIN%" google.golang.org/protobuf/cmd/protoc-gen-go
    popd
)

if not exist "%ROOT%\go_services\protobuf" mkdir "%ROOT%\go_services\protobuf"
"%ROOT%\tools\protoc.exe" --proto_path=. --plugin=protoc-gen-go="%PLUGIN%" --go_out="%ROOT%\go_services\protobuf" --go_opt=paths=source_relative *.proto
echo [proto_go] 生成完成: go_services\protobuf\
popd
endlocal
