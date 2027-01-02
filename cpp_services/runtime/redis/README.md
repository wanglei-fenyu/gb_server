# 进程级 Redis 运行时（runtime/redis）

## 目录里有什么

模块 `gb.runtime.redis` 独占本目录，文件扁平放置：

| 文件 | 作用 |
|---|---|
| `redis.cppm` | 主接口：导出 `gb::RedisRuntime`（并 `export import gb.middleware.redis`，一次 import 即可用连接与命令类型） |
| `redis-runtime.cpp` | 实现单元：进程级单例、初始化/关闭、取连接 |

## 分层职责

- **`component/middleware/redis/`（L2，`gb.middleware.redis`）**：连接池、配置加载、连接命令、值类型、`SliceDirectory` 契约——纯 Redis 原语。
- **`runtime/redis/`（L3，`gb.runtime.redis`）**：进程级单例 + 生命周期 + 统一取连接入口——`RedisRuntime`。
- **`assembly/`（L4）**：装配——启动时 `InitFromConfig`，停服时 `Close`，并让 Lua `redis.*` 复用同一连接池。
- **`server/`（L5）**：业务代码直接 `import gb.runtime.redis;` 读写。

## 谁有

`db` / `game` / `scene` / `gateway` 四个 C++ 服务启动时由 `gb.assembly` 统一按 `config.yml` 的 `redis:` 段初始化，
不需要各自再初始化；配置非法时只告警并保持未初始化（`GetConnection()` 返回 `nullptr`），但 `db` 依赖 Redis，
会在自己的启动阶段检查并失败。db 的 `AuthService / RouteStore / SceneStore` 复用同一个池。

## C++ 用法（Handler / Worker 线程）

```cpp
import gb.runtime.redis;

auto& rt = gb::RedisRuntime::Instance();
if (!rt.IsInitialized())
{
    // 无 Redis 能力：按“缓存依赖不可用”处理（不要当成 key 不存在）
}
RedisConnection* conn = rt.GetConnection();   // round-robin；暂无健康连接时为 nullptr
if (!conn)
    return;                                    // 连接池正在重连
conn->AsyncGet(key, [](RedisError err, std::string value) {
    // 回调在共享 IO 线程；要访问 Worker 线程状态请 Post 回去
});
```

- 连接对象提供 `AsyncGet / AsyncSet / AsyncSetEx / AsyncSetNx / AsyncDel / AsyncEval / AsyncHGet / ...`
  （见 `component/middleware/redis/redis-connection.cppm`）。
- `GetConnection()` 返回的是池内连接，不要缓存/长期持有；需要池本身（例如注入已有组件）用 `rt.Pool()`。
- 连接池异步建连、断线自动重连；启动阶段不等 Redis ready。
- 回调运行在共享 IO 线程（与 `MongoManager` 相同约定）：改 Worker 本地状态时用 `Worker::Post` 回来。
- 失败语义由调用方区分：`IsInitialized()`/`GetConnection()==nullptr` 表示依赖不可用，不等于 key 不存在。

## Lua 用法

服务进程里 `redis.Get/Set/AsyncGet/...` 自动走同一个 `RedisRuntime` 连接池，**脚本无需再调用 `redis.Connect`**；
`redis.IsHealthy()` 也看运行时池。没有 ServerApp 的单测/独立脚本仍保留原行为（`redis.Connect` 建 Lua 自己的池）。

## 生命周期

- 启动：`DefaultServerAssembly::OnServicesReady`（NATS 之后、etcd 之前）调用 `InitFromConfig`。
- 停用（阶段 1）：`OnStopEndpoints` 里 `RedisRuntime::Instance().Close()`：断开连接、取消自动重连/定时器
  并清空对外连接视图（`GetConnection()` 返回 `nullptr`），但把池与连接对象移入 retired 存储，
  仍持有 `Pool()` / `GetConnection()` 原始指针的组件（如 db 的 AuthService/RouteStore/SceneStore）
  在 Worker 停止前不会访问到已释放对象。
- 释放（阶段 4）：`OnRelease` 里 `RedisRuntime::Instance().Release()`，此时 Worker/NATS 已排空、
  IO 线程已停止，才真正销毁 retired 池与连接对象。`Release()` 必须在 IO 线程 join 之后、
  IO 池对象销毁之前调用（连接析构走“IO 已停止”路径，不再等待析构屏障）。

## 验证

- 单测：`tests/unit/runtime/redis_runtime_test.cpp`（无 Redis 环境也能跑：初始化/关闭/幂等/不可用返回空、
  Close 后原始池指针仍可安全访问到 Release）。
- 186 实机：各服务启动日志出现 `RedisRuntime: async pool init started` + `Redis pool connection [x/y] connected`，
  Redis `connected_clients` 数量与 7 个 C++ 进程 × `pool_size` 对应；`relogintest`/robot/`quick_start.py check` 通过。
