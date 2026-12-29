set SRC_PROTO=*.proto
if not exist "..\..\cpp_services\protobuf" mkdir "..\..\cpp_services\protobuf"
"../../tools/protoc.exe" --proto_path=. --cpp_out=../../cpp_services/protobuf/ %SRC_PROTO%
call "%~dp0proto_go.bat"