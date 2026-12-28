@echo off
setlocal enabledelayedexpansion
rem Generate self-signed dev/test certificates into resource\ssl (CA + server + client).
rem Output (*.key/*.crt/*.csr/*.srl) is gitignored and must never be committed;
rem For production use certificates signed by a real CA, injected by the deploy system.

set "ROOT_DIR=%~dp0.."
set "SSL_DIR=%ROOT_DIR%\resource\ssl"
if "%CERT_DAYS%"=="" set "CERT_DAYS=825"

where openssl >nul 2>nul
if errorlevel 1 (
    echo ERROR: openssl not found in PATH
    echo        Install OpenSSL or run this script from Git Bash ^(tools/gen_dev_certs.sh^).
    exit /b 1
)

if not exist "%SSL_DIR%" mkdir "%SSL_DIR%"
pushd "%SSL_DIR%" || exit /b 1

echo [1/3] CA
openssl req -x509 -newkey rsa:4096 -nodes -sha256 -days %CERT_DAYS% ^
    -keyout ca.key -out ca.crt ^
    -subj "/C=CN/ST=BeiJing/L=BeiJing/O=gb_server-dev/CN=gb_server Dev CA" ^
    -addext "basicConstraints=critical,CA:TRUE,pathlen:0" ^
    -addext "keyUsage=critical,keyCertSign,cRLSign"
if errorlevel 1 goto :fail

echo [2/3] server
openssl req -newkey rsa:2048 -nodes -sha256 ^
    -keyout server.key -out server.csr ^
    -subj "/C=CN/ST=BeiJing/L=BeiJing/O=gb_server-dev/CN=server.example.com" ^
    -addext "subjectAltName=DNS:server.example.com,DNS:localhost,IP:127.0.0.1"
if errorlevel 1 goto :fail
(
echo basicConstraints=CA:FALSE
echo keyUsage=critical,digitalSignature,keyEncipherment
echo extendedKeyUsage=serverAuth
) > server.ext.tmp
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial ^
    -out server.crt -days %CERT_DAYS% -sha256 ^
    -extfile server.ext.tmp -copy_extensions copy
set "ERR=%errorlevel%"
del /q server.ext.tmp >nul 2>nul
if not "%ERR%"=="0" goto :fail

echo [3/3] client
openssl req -newkey rsa:2048 -nodes -sha256 ^
    -keyout client.key -out client.csr ^
    -subj "/C=CN/ST=BeiJing/L=BeiJing/O=gb_server-dev/CN=client.example.com" ^
    -addext "subjectAltName=DNS:client.example.com"
if errorlevel 1 goto :fail
(
echo basicConstraints=CA:FALSE
echo keyUsage=critical,digitalSignature,keyEncipherment
echo extendedKeyUsage=clientAuth
) > client.ext.tmp
openssl x509 -req -in client.csr -CA ca.crt -CAkey ca.key -CAcreateserial ^
    -out client.crt -days %CERT_DAYS% -sha256 ^
    -extfile client.ext.tmp -copy_extensions copy
set "ERR=%errorlevel%"
del /q client.ext.tmp >nul 2>nul
if not "%ERR%"=="0" goto :fail

popd
echo Done: %SSL_DIR% (ca/server/client .crt + .key, valid %CERT_DAYS% days)
exit /b 0

:fail
del /q server.ext.tmp client.ext.tmp >nul 2>nul
popd
echo ERROR: certificate generation failed
exit /b 1
