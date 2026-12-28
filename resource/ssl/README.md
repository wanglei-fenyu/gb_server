# resource/ssl — 仅开发/测试用自签证书

> 📖 项目手册总索引：[docs/README.md](../../docs/README.md)。

本目录用于存放 TLS 证书（CA、服务端、客户端）。**所有 `.key` / `.crt` / `.csr` / `.srl`
均被 `.gitignore` 忽略，禁止提交到仓库。**

## 生成

```bash
# Linux / macOS / Git Bash
tools/gen_dev_certs.sh

# Windows
tools\gen_dev_certs.bat
```

生成文件：

| 文件 | 用途 |
|---|---|
| `ca.key` / `ca.crt` | 开发 CA（签发 server/client 证书） |
| `server.key` / `server.crt` | 服务端证书（SAN: `server.example.com`、`localhost`、`127.0.0.1`） |
| `client.key` / `client.crt` | 客户端证书 |

`*.cnf` 为历史遗留的 openssl 配置文件，保留在仓库中仅作参考，新脚本不再依赖。

## 注意

- 这些证书只用于本地开发与测试（服务进程 mTLS 与回环 HTTP 测试）。
- 生产环境由正式 CA 签发，并通过部署系统/密钥管理注入到运行环境，不要放进仓库或镜像。
- 旧版证书与私钥曾提交进 Git 历史，已视为泄露；如需沿用旧证书请重新生成，并清理历史
  （如 `git filter-repo`）后再推送。
