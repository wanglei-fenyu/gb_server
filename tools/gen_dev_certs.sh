#!/usr/bin/env bash
# 生成开发/测试用自签证书到 resource/ssl（CA + server + client）。
#
# 生成物（*.key/*.crt/*.csr/*.srl）已被 .gitignore 忽略，禁止提交到仓库；
# 生产环境请使用正式 CA 签发，并通过部署系统注入，不要走本脚本。
#
# 用法：
#   tools/gen_dev_certs.sh            # 生成/覆盖 resource/ssl 下证书
#   CERT_DAYS=365 tools/gen_dev_certs.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
SSL_DIR="${ROOT_DIR}/resource/ssl"
DAYS="${CERT_DAYS:-825}"

if ! command -v openssl >/dev/null 2>&1; then
    echo "ERROR: openssl not found in PATH" >&2
    exit 1
fi

mkdir -p "${SSL_DIR}"
cd "${SSL_DIR}"
EXT_SERVER=".server.ext.tmp"
EXT_CLIENT=".client.ext.tmp"
trap 'rm -f "${EXT_SERVER}" "${EXT_CLIENT}"' EXIT

echo "[1/3] CA"
openssl req -x509 -newkey rsa:4096 -nodes -sha256 -days "${DAYS}" \
    -keyout ca.key -out ca.crt \
    -subj "/C=CN/ST=BeiJing/L=BeiJing/O=gb_server-dev/CN=gb_server Dev CA" \
    -addext "basicConstraints=critical,CA:TRUE,pathlen:0" \
    -addext "keyUsage=critical,keyCertSign,cRLSign"

echo "[2/3] server"
openssl req -newkey rsa:2048 -nodes -sha256 \
    -keyout server.key -out server.csr \
    -subj "/C=CN/ST=BeiJing/L=BeiJing/O=gb_server-dev/CN=server.example.com" \
    -addext "subjectAltName=DNS:server.example.com,DNS:localhost,IP:127.0.0.1"
cat > "${EXT_SERVER}" <<'EOF'
basicConstraints=CA:FALSE
keyUsage=critical,digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
EOF
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
    -out server.crt -days "${DAYS}" -sha256 \
    -extfile "${EXT_SERVER}" -copy_extensions copy

echo "[3/3] client"
openssl req -newkey rsa:2048 -nodes -sha256 \
    -keyout client.key -out client.csr \
    -subj "/C=CN/ST=BeiJing/L=BeiJing/O=gb_server-dev/CN=client.example.com" \
    -addext "subjectAltName=DNS:client.example.com"
cat > "${EXT_CLIENT}" <<'EOF'
basicConstraints=CA:FALSE
keyUsage=critical,digitalSignature,keyEncipherment
extendedKeyUsage=clientAuth
EOF
openssl x509 -req -in client.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
    -out client.crt -days "${DAYS}" -sha256 \
    -extfile "${EXT_CLIENT}" -copy_extensions copy

# 私钥仅当前用户可读（Windows 下 chmod 语义受限，忽略失败）
chmod 600 ca.key server.key client.key 2>/dev/null || true

echo "Done: ${SSL_DIR} (ca/server/client .crt + .key, valid ${DAYS} days)"
