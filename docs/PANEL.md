# 启服面板（server_panel）

一个本地网页控制台，用来代替一排黑窗口：启停服务、看状态、翻日志、巡检、增删单个实例、改分组，
都在一个页面里完成。它不改服务本身，也不改启动参数和日志规则。

## 怎么打开

```bat
server_panel.bat
```

```bash
./server_panel.sh
```

- Windows 会弹出一个没有地址栏的 Edge 窗口，地址 `http://127.0.0.1:8899/`；找不到 Edge 时用默认浏览器打开同一地址。
- 面板跑在后台，不留黑框。关窗口或点「退出面板」**只退出面板**，已经起来的服务继续跑。
- 重复双击不会开第二个，只是把窗口重新打开。

| 参数 | 默认 | 说明 |
|---|---|---|
| `--port N` | `8899` | 面板端口，只监听 `127.0.0.1` |
| `-t Debug\|Release` | `Debug` | 对应 `build/<类型>/<类型>/bin` 的 C++ 程序 |
| `-o DIR` | `tools/quickstart` | 和 `quick_start.py` 共用同一份 pid 和配置 |
| `-c` / `-e` | `resource/config/config.yml` / `.env` | 源配置 |
| `--delay` | `0.3` | 全部启动时相邻实例间隔（秒） |
| `--no-browser` | 关 | 只起后端，不开窗口 |

## 页面怎么看

**顶栏**：版本、运行数/错误数、布局下拉、几个全局按钮。

- **全部启动**：按 db → game → scene → gateway → login → mail → chat 拉起当前布局里没在跑的实例；
  启动前会重新生成配置，所以改完布局或 `.env` 直接点启动就生效。
- **全部停止 / 全部重启**：强制结束进程（Windows `taskkill /F /T`，Linux 先 TERM 再 KILL）。
  注意这是强杀，C++ 的优雅关闭收不到信号；要优雅退出去对应窗口按 `Ctrl+C`。
- **巡检 / robot 自测**：和 `quick_start.py check` 是同一套逻辑。巡检查 C++ admin 端点和 Go 的
  `/healthz` `/readyz`；robot 再加登录→选 gate→进 game 的全链路。结果显示在「巡检结果」页签。
- **退出面板**：只退面板，不停服务。

**左列**：按 `tools/services.json` 的分类列出实例（核心 / 接入 / 登录与业务），每行是状态点、名字、主端口。
配了多个逻辑 Worker 的 C++ 实例会多一个小标签（如 `w4`）。

| 状态 | 含义 |
|---|---|
| 运行中（绿） | 进程活着，并且配置里的端口都在监听 |
| 启动中（黄） | 进程活着，但还有端口没起来，通常几秒后变绿 |
| 已停止（灰） | 进程不在了 |

「错误日志（当前）」卡片 = 运行中实例当前日志尾部最近 200 行里 error / critical 的条数，重启就清零。

## 日志页签

读的是服务自己写的 `logs/<服务>/<服务><编号>_<时间戳>.log`；文件还没有或为空时，退回到
`.console.log`（进程早期崩溃、日志库还没初始化时错误在那里）。

- Go 的 JSON 日志会整理成 `时间|级别|消息 key=value`；C++ 日志原样显示。
- 级别可选：全部 / info 及以上 / warn+error / 仅 error；关键字过滤不分大小写。
- 勾「跟随滚动」自动贴底，取消后方便往回翻。
- 页面每 1.2 秒拉一次最后 400 行，没变化不重绘；「日志目录」按钮直接打开文件夹。

## 巡检结果页签

显示最近一次巡检的时间和每一项结果，只存在面板进程内存里，不写文件、不改服务。

## 加 / 删一个实例

**添加**：左列顶部「＋ 添加实例」→ 选服务、填实例号（默认给空号），game / gateway 再选加入哪个组。
下方会列出端口和影响范围。点「添加并启动」后，面板会：

1. 把改动写回当前布局，重新生成配置；
2. 启动新实例，等端口起来；
3. 按需重启受影响的进程（见下表）。

服务名非法、实例号重复、编号超 1..100、exe 没编译，弹窗会直接提示并禁用按钮。
整套服务停着时也能单加实例并启动它；只想改布局不启动，用「布局」页签。

**删除**：选中实例，点右侧「删除实例」。面板会先校验删完后的布局仍合法，再停进程、
从 `instances` 和 `groups` 里一起移除、写回配置，最后重启受影响的进程。日志文件不删。

**为什么基本不用重启别的进程**：`config.yml` 里已经没有分组配置，组号和权重只是每个 game / gateway
启动时的 `-g` / `-w` 参数；db 从 etcd 实时汇总在线 game 的组权重并重建选组环，gateway 和 game 也实时
watch etcd 里的同组实例（见下一节「改分组」的说明）。所以加删实例只启停该实例本身，不会动已运行的进程：

| 你改了什么 | 自动重启（只动正在运行的） |
|---|---|
| 加 / 删 game / gateway / db / scene / login / mail / chat | 无（etcd 发现实时生效，只启停该实例本身） |
| 改分组 weight | 该组内权重变化的那几台 game（gateway 不需要 `-w`；db 也不用重启） |

弹窗会先列出要被重启的实例；真要重启时，上面的客户端连接会断一下，gateway / game 一般一两秒内自动重连。

**改哪个文件**：当前布局是 `default` 时，改的是 `tools/quick_start.py` 顶部的 `LAYOUT`
（只替换那一段字符串，写前先做语法检查）；是另存的配置时，只改 `tools/profiles/<名字>.yml`。

删的是某个组里最后一个 game 或 gateway 时，组不能空，弹窗会改为「连同组一起删除」：
确认后把该组的所有成员实例（game / gateway）一并从 `instances` 和 `groups` 移除，并停止它们；
只想保留实例的话，先去「分组」页签把成员挪到别的组再删。最后一个分组不能删除。

## 改分组

「分组」页签里每个组一张卡片：组号、权重输入框、组内 game / gateway 勾选框、「删除本组」。
选中单个 game / gateway 后，详情标题旁也有「所属组」下拉可以直接换组。

- 一个实例只能属于一个组：勾到新组会自动从旧组去掉。
- 这里的分组只是**布局便签**，保存时不会写进 `config.yml`，而是转成每个实例的启动参数：
  game / gateway 带 `-g <组号>`，game 再带 `-w <权重>`。
- `weight` 表示**该组内每台 game 的机器性能权重**（`-w`，1..100），不是组的固定配置：
  同组在线 game 的 `-w` 相加就是组权重，由 db 从 etcd 实时汇总并重建选组环；权重越大，这个组的
  game 容量越大，分到的玩家越多。
- 新建组后要每类至少勾一个（每组至少一个 game 和一个 gateway）才能保存；删整组同理，
  先把成员移到别的组或一起删掉。
- 页签上方会实时提示「保存后哪些运行中的实例会重启」，全部合法才允许保存。

保存时会做：校验 → 写回布局（`default` 写回 `quick_start.py` 的 `LAYOUT`，命名配置写回
`tools/profiles/<名字>.yml`）→ 重新生成配置 → 重启受影响的运行中实例。

改分组/权重会重启谁（只动正在运行的）：

| 改动 | 重启 |
|---|---|
| game 换组 | 这个 game 自己（重新写 etcd 组键；db 和同组其它实例实时跟随） |
| gateway 换组 | 这个 gateway 自己 |
| 加 / 删 game / gateway | 只启停这个实例本身 |
| 改 weight | 该组里运行的 game（重新带新 `-w` 注册；gateway 和 db 不用重启） |

所以「新开一组」只要添加实例并保存，不用改 `config.yml`，也不用重启 db / 其它组。

## 布局页签

文本框内容就是 `quick_start.py` 顶部 `LAYOUT` 的两段：`instances` 开哪些实例，`groups` 怎么分组
（`groups` 只是启动参数便签，不会写进 `config.yml`；`weight` 生成 game 的 `-w`，组权重由 db 运行时汇总）。
平时用「分组」页签点选就行，这里适合整段粘贴、对照、另存配置。

- **校验**：只检查不保存，规则和 `quick_start.py` 一致（服务名、实例号、组与实例一致、端口冲突、
  `GB_ADVERTISE_IP` 可连接）。通过后右侧列出每个实例的组和端口。
- **保存为配置**：通过后写到 `tools/profiles/<名字>.yml`（名字限字母数字下划线短横线，1..32 字符）。
  `default` 不能覆盖保存；要改 default，用单实例增删、分组编辑，或直接改 `quick_start.py`。
- **切换布局**：用顶栏下拉。有实例在跑时不允许切换（会提示先全部停止），
  切换后点启动才会按新布局重新生成配置。
- **载入 default / 重新载入**：放弃编辑，重新读一份。

## 文件和实现要点

| 路径 | 作用 |
|---|---|
| `tools/server_panel.py` | 后端：标准库 HTTP 服务 + 进程/端口探测 + 接口 |
| `tools/panel_ui/index.html` | 单页界面，CSS/JS 都在里面，无外部依赖 |
| `tools/services.json` | 服务目录（类型、分类、分组关系），脚本和面板共用 |
| `tools/profiles/<名字>.yml` | 面板另存的布局配置，保存时才创建 |
| `<out>/.pids.json` | 进程表，和 `quick_start.py` 共用 |
| `<out>/.panel.json` / `.panel_token` | 当前选中的布局名 / 面板接口令牌 |
| `logs/_panel/panel.log` | 面板自己的日志，出问题先看这里 |

- 进程管理没有另起一套：布局解析、校验、生成配置、拉起、杀进程树、巡检都调 `quick_start.py` 里的函数。
- 状态是现算的（pid 是否活着 + 端口是否在监听），面板重启不丢状态。
- 端口判断是**读系统监听表**（Windows `GetExtendedTcpTable`，Linux `/proc/net/tcp`），不是去连端口，
  所以不会把服务日志刷出一堆空连接。
- 写配置只在内容变化时原子替换，避免服务读到写了一半的文件；Lua 脚本不复制，直接指向仓库 `script/`。
- 面板只监听 `127.0.0.1`，POST 请求要带页面里随机生成的 `X-Panel-Token` 头，别的网页没法跨站调它。

## 接口一览（需要写脚本调时看）

POST 都要带 `X-Panel-Token`（令牌在页面源码里）。

| 方法与路径 | 说明 |
|---|---|
| `GET /api/health` | `{"service":"gb-panel"}`，判断面板是否在跑 |
| `GET /api/state` | 实例列表、状态、端口监听、错误计数、上次巡检、布局配置 |
| `GET /api/logs?label=game2&lines=300&level=warn&q=etcd` | 某个实例的日志尾部 |
| `GET /api/layout?profile=default` | 当前或指定布局的文本 |
| `POST /api/start` `/api/stop` `/api/restart` | 请求体 `{"label":"game2"}` |
| `POST /api/all/start` `/api/all/stop` `/api/all/restart` | 整批操作 |
| `POST /api/check` | `{"robot": false}`；巡检并记录结果 |
| `POST /api/layout/validate` `/api/layout/save` `/api/layout/apply` | 校验文本 / 另存配置 / 切换配置 |
| `POST /api/layout/add` | `{"service":"game","instance":3,"group":1}` |
| `POST /api/layout/remove` | `{"label":"game3"}`，停进程并从布局移除，返回自动重启了哪些实例 |
| `POST /api/layout/group/move` | `{"label":"game3","group":2}` |
| `POST /api/layout/groups/save` | `{"groups":[{"id":1,"weight":1,"game":[1,2],"gateway":[1,2]}]}`；仅改布局便签，保存后只重启 `-g`/`-w` 变化的运行中实例 |
| `POST /api/open_log_dir` | `{"label":"game2"}`，打开该服务的日志目录 |
| `POST /api/panel/quit` | 只退出面板 |

## 常见问题

- **双击没窗口 / 提示端口占用**：看 `logs/_panel/panel.log`；端口冲突就 `server_panel.bat --port 8900`。
- **页面提示「缺少面板令牌，请刷新页面」**：面板进程重启过，刷新页面即可。
- **关掉窗口后服务还在跑**：设计如此。重新打开面板点「全部停止」，或 `quick_start.sh stop`。
- **停止时日志少了最后几行**：强杀来不及刷盘，正常；要优雅退出用窗口模式 `Ctrl+C`。
- **切布局提示还有实例在运行**：先「全部停止」再切；切换只影响下次启动。
- **删不掉某个组 / 保存分组报「xxx 未归属任何 group」**：每组至少要有一个 game 和一个 gateway，
  先把要保留的实例勾到别的组，再删空组。
- **面板里看不到新加的服务类型**：确认 `tools/services.json` 和 `resource/config/config.yml` 的
  `service_types` 都加了同一条，然后重启面板进程。
