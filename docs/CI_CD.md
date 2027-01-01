# CI 与代码检查（GitHub Actions）

一句话：**代码检查都在 GitHub 上跑：静态检查、Go 单测和 C++ 编译都在 GitHub 托管 runner；C++ 用 Release 构建；本期不做自动部署，默认不依赖 186。**

仓库：<https://github.com/wanglei-fenyu/gb_server>（public）。GitHub Actions 已启用，工作流在 `.github/workflows/`。

## 1. 工作流一览

| 工作流 / 任务 | 触发 | Runner | 内容 |
|---|---|---|---|
| `ci.yml` / `static` | push 任意分支、PR、手动 | `ubuntu-24.04`（GitHub 托管） | `python tools/check_deps.py --strict`；`py_compile` 检查项目 Python 脚本语法；`python -m unittest discover -s tests/tools -v`（9 个用例） |
| `ci.yml` / `go` | 同上 | `ubuntu-24.04`（GitHub 托管） | 按 `go_services/go.mod` 安装 Go；`gofmt -l .`、`go build ./...`、`go vet ./...`、`go test -count=1 -timeout 5m ./...` |
| `cpp-github.yml` / `cpp-github` | push 任意分支、PR（仅 C++/测试/构建/脚本相关路径变化）、手动 | `ubuntu-24.04`（GitHub 托管） | Clang 22 + CMake 4.2.3 + Conan 2.28.1；按 `clang_release_pr` 做 Release 构建；`unit` + `lua-unit` |
| `cpp-linux.yml` / `cpp-linux`（可选加速） | 仅手动；需仓库变量 `CPP_CI_ENABLED=true` | `[self-hosted, Linux, X64, gb-cpp]`（186） | Debug 全量构建 + `unit` + `lua-unit` |

说明：

- Go 的集成用例在未设置 `SVC_TEST_NATS_URL` / `SVC_TEST_ETCD_URL` 时自动跳过；C++ `[unit]` 里依赖真实中间件的用例在未设置 `GB_TEST_*` 时也跳过，因此这些任务都不依赖 186 的中间件。
- `lua-integration`、`start_robot.*` 全链路自测需要真实 PG/Redis/Mongo/NATS/etcd，没有放进当前门禁。
- 本期不做自动部署，原因和后续可选路径见第 4 节。

## 2. C++ 在 GitHub 托管 runner 上怎么编译

`cpp-github.yml` 不改仓库里的工具链，只是把 CI 环境搭成和 186 同版本：

1. 清理托管 runner 里用不到的大目录（dotnet / Android / Boost / CodeQL 等），腾出磁盘；
2. 安装 Clang 22（apt.llvm.org 的 noble 仓库）、GCC 16 的 libstdc++（`ppa:ubuntu-toolchain-r/test` 的 `g++-16`、`libstdc++-16-dev`）和 `ninja-build`、`python3-venv`；Clang 22 会自动选中 GCC 16 的 libstdc++，与 186 一致；
3. 用独立 venv 安装 CMake 4.2.3 和 Conan 2.28.1；
4. 缓存 `~/.conan2/p`，键包含 `conanfile.py`、`profiles/clang_release_pr` 和 `tools/conan/**` 的哈希；失败时也会把已构建的依赖保存为带运行 ID 的缓存，下次优先复用；
5. 导出仓库自带的两个补丁配方：`conan export --name grpc --version 1.82.0 tools/conan/grpc`、`conan export --name cpprestsdk --version 2.10.19 tools/conan/cpprestsdk`；
6. `conan install . -pr=profiles/clang_release_pr -pr:b=profiles/clang_release_pr --build=missing -c tools.build:jobs=4`（同时指定 build profile，不依赖 runner 的默认 profile）；
7. `cmake --preset conan-release --fresh` → `cmake --build --preset conan-release --parallel 4`；
8. `python3 tests/scripts/run_tests.py unit lua-unit --bin build/Release/Release/bin/gb_tests`。

取舍和限制：

- **工具链与 186 对齐**：Clang 只是编译器，Linux 上 C++ 标准库由 GCC 的 libstdc++ 提供。186 的 Clang 22 实际选中 GCC 16 的 libstdc++；GitHub runner 默认只有 libstdc++ 14，会触发 gRPC 的 `std::bind_front`、cpprestsdk 的 C++23 不完整类型等兼容错误。因此 workflow 显式安装 GCC 16 的 libstdc++，仍然用 Clang 22 编译。
- **用 Release 而不是 Debug**：Debug 产物和依赖都太大，GitHub 标准托管 runner 的磁盘扛不住；Release 仍带 `-g`，但体积和耗时都可控一些。测试按 Release 跑。
- **第一次会慢**：Conan 依赖（protobuf/gRPC/OpenSSL/etcd-cpp-apiv3/mongo 等）需要从源码构建，之后命中 Conan 缓存会快不少。任务超时设为 240 分钟。
- **只对相关路径触发**：`cpp_services/**`、`tests/**`、`script/**`、`cmake/**`、`profiles/clang_release_pr`、`CMakeLists.txt`、`conanfile.py`、`tools/conan/**`、`tools/luasocket/**`、`resource/config/**`、`resource/proto/**` 以及 workflow 自身；纯文档改动不会跑 C++ 编译。
- **只编译和测试，不发布、不部署**：不生成 Release、不推镜像、不登录任何服务器。
- **不依赖 186**：只有确实想要更快的 Debug 全量构建时，才需要看第 3 节的可选自托管 runner。托管编译稳定后，可以直接删掉 `cpp-linux.yml`。

## 3. 可选：186 自托管 runner（加速）

默认不需要。只有希望用 186 上现成的 Clang 22 / Conan 缓存做 Debug 全量构建时，才需要配置。

前提：186 能访问 `github.com`；`clang-22`、`clang++-22`、CMake ≥ 4.2、Conan 2.x、Ninja、Python 3 已在 PATH；**用 `fys` 用户运行 runner**，这样能复用 `~/.conan2` 缓存（换用户会重新编依赖）。

1. 仓库 **Settings → Actions → Runners → New self-hosted runner**，选 Linux x64，以 `fys` 身份配置，标签加 `gb-cpp`（`self-hosted`、`Linux`、`X64` 自动带上）。
2. 需要常驻就安装为服务：`sudo ./svc.sh install fys && sudo ./svc.sh start`。
3. 仓库 **Settings → Secrets and variables → Actions → Variables** 新建 `CPP_CI_ENABLED=true`。未设置时自托管任务保持 skipped。
4. 手动触发 **Actions → C++ Linux (self-hosted) → Run workflow**。日常 push/PR 不会自动走 186。

安全约束：

- 这是公开仓库。`cpp-linux.yml` 只监听手动触发 `workflow_dispatch`，**不监听 `pull_request` / `push`**；fork PR 和日常推送都不会自动在 186 上执行代码。
- 不要给 `cpp-linux.yml` 加 PR 触发器。需要 PR 的 C++ 检查时，用 `cpp-github.yml` 的托管 runner（已经覆盖 PR）。
- runner 使用低权限账号，186 上只放开发和测试凭据。

## 4. 自动部署（本期不做）

当前只做代码检查，不包含自动发布/部署：不创建 Release、不推送镜像、不登录 186 替换进程。`deploy/` 目录继续只负责监控栈；发版仍按 [运维手册](operations/README.md) 的“构建 → 停旧进程 → 替换 → 启动验收”手工执行。

以后需要时再单独加 workflow，可选路径：

- 打 tag 构建 Release 并打包制品（**排除 `.env`、证书私钥和 token**），上传 artifact 或 GitHub Release，人工部署；
- 用 GitHub Environment 配置审批，再通过自托管 runner 或 SSH 部署（GitHub 托管 runner 访问不到内网 `192.168.31.186`）；
- 容器化后推 GHCR，再由 186 拉取。

## 5. 验证情况与已知缺口

本地（Windows）已验证：

- `python tools/check_deps.py --strict`：0 违规。
- `python -m py_compile tools/*.py tests/tools/*.py tests/scripts/*.py`：13 个项目脚本语法通过。
- `python -m unittest discover -s tests/tools -v`：9 个用例通过。
- `gofmt`：已统一 12 个存量 Go 文件的格式（纯格式变更）；LF 副本上 `gofmt -l .` 无输出。
- `go build ./...`、`go vet ./...`、`go test -count=1 -timeout 5m ./...`：全部通过（Go 1.26.0）。
- protobuf 生成物：在临时目录重跑 `proto.bat` + `proto_to_lua.py`，`cpp_services/protobuf` 与 `go_services/protobuf` 均无差异。
- workflow：`actionlint` 检查通过（自定义标签配置在 `.github/actionlint.yaml`）。

尚未验证：

- `cpp-github.yml` 在 GitHub 托管 runner 上的实际结果：需要 commit + push 后看 Actions；第一次冷编译预计较久，可能还需要根据日志调整系统依赖或缓存。
- `cpp-linux.yml` 自托管任务（默认不启用，本机没有注册 runner）。

已知缺口：

- protobuf 生成物同步检查还没加入 workflow：自动检查需要 Linux 上的 `protoc`（`conan install` 会从 protobuf 包拷贝到 `tools/protoc`）、Go 和 Python `protobuf`；等托管编译或自托管 runner 就绪后再接。
- C++ 的 `clang-format` / `clang-tidy` 还没有作为门禁：全仓 `clang-format` 存在存量差异，`clang-tidy` 需要编译数据库；建议后续按改动文件增量接入。
- 还没有 Dependabot、定时集成测试和分支保护；这些都可以后续再加，不影响现在的 PR 门禁。

## 6. 还能让 GitHub 做什么

- **Dependabot**：自动升级 Go 模块和 Actions 版本（`.github/dependabot.yml`）。
- **分支保护**：把 `static`、`go`、`cpp-github` 设为必需检查。
- **定时任务**：`schedule` 触发托管或自托管 runner，在 186 的中间件环境上跑 `lua-integration` 或全链路 robot 测试。
- **依赖/代码扫描**：Go 可用 CodeQL；C++20 Modules 对 CodeQL 的支持还不确定，别急着上。
