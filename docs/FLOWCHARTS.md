# 登录 / 注册 / 重登（顶号）流程图

> 对应当前实现（提交 `8b22592`）：`go_services/internal/modules/login`、`cpp_services/server/db`、
> `cpp_services/server/game`、`cpp_services/server/gateway`。设计背景与取舍见
> [`RELOGIN_AND_PLAYER_DATA.md`](RELOGIN_AND_PLAYER_DATA.md)。
>
> 每张图的可编辑 Mermaid 源在 `docs/diagrams/*.mmd`，渲染色块约定：
> 蓝=客户端，绿=login（Go），橙=db（C++），紫=game，青=gateway，灰=Redis/Mongo，红=失败分支，黄=判断/备注。

## 1. 注册流程

![注册流程](diagrams/register_flow.png)

源文件：[`diagrams/register_flow.mmd`](diagrams/register_flow.mmd)

要点：
- 入口 `POST /api/register`，只做**建号**：不签发 token、不建 Redis 会话、不返回 gateway；客户端注册成功后需再调用 `/api/login`。
- 顺序：JSON/凭据格式校验 → 注册 IP 限流（10 次/分钟）→ db `AuthService::Register`（再次校验、Snowflake `player_id`、查重、Argon2id、写 `users`、写 `players` 冲突重试）→ 返回 `player_id`。
- 若已发现 gateway，db 会顺带把 `gateway:<username>` 写入 Redis（无 gateway 时跳过）。
- HTTP 状态：解析失败/非法 JSON → 400；请求体超限 → 413；用户名或密码格式非法 → **401** `invalid credentials`；限流 → 429；
  db 返回 `code != 0`（重名/内部错误）→ **409**；NATS 调用失败 → 502 / 503 / 504。

## 2. 登录流程（HTTP 阶段：验密 → 选路 → 游戏登录 → 会话激活）

![登录流程](diagrams/login_flow.png)

源文件：[`diagrams/login_flow.mmd`](diagrams/login_flow.mmd)

要点：
- **`AuthLogin` 只验密 + 发 token，不写 Redis 会话**；旧会话在整条链路成功前不受影响。
- `route.pick` 粘性复用同一 game/group，但**每次登录都分配新 epoch**；没有可用 game → 503。
- game 侧：实时选同组 gateway、从 db（PG `players`）加载基础数据、`PlayerTable::Add`（拒绝旧/同 epoch）、`RouteSet` 写路由；写路由失败回滚 PlayerTable。
- game 不可达/超时（`ErrNoResponders`/`ErrTimeout`）时，login 按 epoch 回滚路由 → 排除失败实例重新选路 → 只重试一次。
- **`session_activate` 是会话切换点**：先校验 `route.epoch == req.epoch`，再用 Redis Lua 原子写
  `session:<hash(token)> = username` 与 `session_user:<username> = hash(token)`；失败按 epoch 回滚路由，旧会话保持有效。
- 返回客户端的登录结果：`{player_id, token, gateway, group, game_instance, epoch, expires_in}`。
- HTTP 状态：`AuthLogin.code != 0` → 401；`no game available` / `game login failed` / 激活 code=2 → 503；
  激活 code=1（被更新的登录覆盖）→ 409 `login superseded`；NATS 调用失败 → 502 / 503 / 504。

## 3. 登录（续）：连 gateway 与首包绑定

![登录首包绑定流程](diagrams/login_bind_flow.png)

源文件：[`diagrams/login_bind_flow.mmd`](diagrams/login_bind_flow.mmd)

要点：
- **绑定由业务首包触发**（`ClientMessage` / `PlayerDataGet` / `PlayerDataSet` / `EnterScene` / Mail / Chat）；
  **Ping 不触发绑定**——gateway 本地直接回 Pong，只刷新已绑定连接的活跃时间。
- 未绑定/重登/伪造连接都要先 `session_verify`（Redis 两把 key 对比 + PG 校验 player_id），再 `route.get` 校验落点在本组，才 `Bind`。
- 已绑定连接直接转发前仍校验请求 token 与绑定 token 一致。
- `Bind` 新会话会踢掉同玩家旧连接（见重登流程）；回包按 `(player_id, sequence)` 的 pending 表找回连接。

## 4. 重登（顶号）流程

![重登流程](diagrams/relogin_flow.png)

源文件：[`diagrams/relogin_flow.mmd`](diagrams/relogin_flow.mmd)

要点：
- 与首次登录同一条链路，差异在：`route.pick` **粘性复用同一 game 但分配新 epoch E2**；game 把玩家 token 从 T1 换成 T2；`session_activate` 覆盖 Redis 两把 key。
- 新会话在 **同一 gateway 实例**绑定：立刻 `PurgeBySession(旧)` + 关闭旧连接；**跨 gateway 实例**：旧连接最多等一个周期复核（约 20s），
  `session_verify(T1)` 因 `session_user` 已指向 `hash(T2)` 返回 code=1 → 踢旧连接。
- 旧连接关闭 → 离线通知携带它绑定时记录的旧 epoch E1：
  - game 侧 `player.epoch(E2) != E1` → `stale_epoch` 忽略，新会话玩家不被移除；`route.del(E1)` 按 epoch 条件不删新路由。
  - 旧连接在关闭前用旧 token T1 发业务消息 → game 比较 token 失败（`token_mismatch`）丢弃，无回包。
- 新会话首次访问玩家数据时，内存态缓存 epoch 不匹配 → 自动重新从 Mongo 加载（`PlayerData` 内存态实现）。
- 若重登被调度到**另一个 game 实例**（如原实例不可达）：旧 game 上残留的是旧 epoch 的旧副本，会按正常离线被清理；不影响新 game 的 E2 会话。

### 已知边界（如实列出，尚未修复）

1. **场景离线未校验 epoch**：旧连接关闭时 gateway 向 `scene.*.broadcast.player.offline` 发布离线通知（带 E1），
   scene 侧 `EvictOfflineLocal` 目前只按 player_id 清理；若新会话已进入场景，旧连接晚到的离线通知可能把新会话从场景误清出。
   建议：scene 侧记录玩家进入场景时的 epoch，离线通知 epoch 不匹配则忽略（或由 gateway 在收到新 epoch 后补发进入/重建）。
2. **旧连接未关闭前的原始中转窗口**：gateway 对 Mail / Chat 原始字节中转只检查会话绑定，不校验 token；
   跨 gateway 实例时旧连接最长约 20s 内仍可发起（同实例立即被踢）。如需收窄，可缩短复核周期或改为给旧连接主动推送 kick。
3. 本图描述的是**消息/连接层**；玩家数据 Mongo 内存态目前是**首次访问懒加载**（登录时预加载尚未实现）。

## 重新生成图片

`.mmd` 为唯一源文件（改图改 `.mmd`，不要直接改 PNG）。用 mermaid-cli 重新渲染即可，例如：

```bash
npx -p @mermaid-js/mermaid-cli mmdc -i docs/diagrams/login_flow.mmd -o docs/diagrams/login_flow.png -b white -s 1.5
```
