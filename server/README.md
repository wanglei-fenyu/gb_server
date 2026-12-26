# 服务器进程（server）

一句话：**4 个可执行进程，每个目录下是 `main.cpp` + 一个 App 子类 + CMakeLists**。
它们都继承 `src/app/server_app.h` 的 `ServerApp`，共享同一套生命周期与网络基础设施。

## 目录里有什么

| 目录 | App 类 | APP_TYPE | 职责 | 业务 TCP / HTTP | admin（instance_id=1） |
|---|---|---|---|---|---|
| `db_server/` | `DbServer` | 1 (`APP_DB`) | 数据库服，提供认证 HTTP 接口 | 11100 / 20100 | 30100 |
| `game_server/` | `GameApp` | 2 (`APP_GAME`) | 游戏服 | 11200 / — | 30200 |
| `scene_server/` | `SceneApp` | 3 (`APP_SCENE`) | 场景服 | 11300 / — | 30300 |
| `gateway_server/` | `GatewayApp` | 4 (`APP_GATEWAY`) | 网关 | 11400 / — | 30400 |

> 登录服已经移到 Go（`go_services/cmd/login`，`APP_LOGIN=5`，`go_http` 18500）。
> 它在 `/api/register`、`/api/login` 校验完请求参数后，通过 NATS 调 db 做注册 / 密码校验 / 选组，
> 再让选中的 game 记录玩家并选同组 gateway，最后把 gateway 地址和 token 返回客户端。

每个目录固定三个文件：`main.cpp`、`XxxApp.h/.cpp`（db_server 是 `DbServer.h/.cpp`）、`CMakeLists.txt`。

## main.cpp 统一写法

```cpp
int main(int argc, char* argv[]) {
    MyApp app(argc, argv);
    if (app.Init() != 0) return 1;
    app.Run();
    return 0;
}
```

启动参数最少 `-t <app_type> -r <res_path>`。日常用根目录脚本：

```bat
start_process.bat -s db      -t Debug
start_process.bat -s game    -t Debug
start_process.bat -s gateway -t Debug
start_process.bat -s login   -t Debug
```

脚本会检查 `GB_ADMIN_TOKEN` 等环境变量，详见 [运维手册](../docs/operations/README.md)。

## 只有 db_server 有对外业务接口

`db_server` 基于 `server_http.hpp` 提供认证接口（**只接受 JSON 请求体，≤ 8KiB**）：

| 接口 | 说明 |
|---|---|
| `POST /api/register` | 注册 |
| `POST /api/login` | 登录，返回 `{gateway, token, expires_in}` |
| `POST /api/session/verify` | 校验会话 token |
| `POST /api/logout` | 注销（幂等） |

密码用 Argon2id 存储、会话 token 存 Redis（只存 SHA-256）、登录/注册有限流。
完整说明见 [安全模块](../src/security/README.md)。

> ⚠️ `gateway_server` 目前仍是空壳，尚未在客户端握手中调用 `/api/session/verify`。
> 这是待补的业务功能，不是 bug。

## 管理面（每个进程都有）

三个探针免鉴权，其余需 Bearer token：

```bash
curl http://127.0.0.1:30400/healthz          # 存活（gateway 实例 1）
curl http://127.0.0.1:30400/readyz           # 就绪（未就绪 503）
curl -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30400/metrics
curl -X POST -H "Authorization: Bearer $GB_ADMIN_TOKEN" \
  http://127.0.0.1:30400/admin/lua/reload -d '{}'
```

端点清单见 [可观测模块](../src/observability/README.md)。

## 构建约定

所有可执行文件都会 glob 收集 `src/` 下**全部**源文件 + `protobuf/` 生成代码 + 自身目录源码，
因此不存在"按文件选择性编译"；新增源文件放进 `src/` 后需要重新 `cmake` 生成。见 [构建配置](../cmake/README.md)。
