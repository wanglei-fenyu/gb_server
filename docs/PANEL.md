# 启服面板（server_panel）

一个本地网页控制台，用来替代一排黑窗口启停服务：所有实例收在一个窗口里，看状态、启停、
翻日志、巡检、改多实例布局、单独加/删一个实例、编辑分组都在里面。它不改变服务本身，也不改启动参数和日志规则。

## 怎么打开

```bat
server_panel.bat
```

Linux / macOS：

```sh
./server_panel.sh
```

双击后会弹出一个 Edge 应用窗口（没有地址栏和标签页，任务栏一个图标），地址是
`http://127.0.0.1:8899/`。没装 Edge 或不在 Windows 上时，改用默认浏览器打开同一个地址。
面板自己用 `pythonw` 在后台跑，不会留一个黑框；关掉窗口或点右上角「退出面板」只结束面板，
已经启动的服务进程继续运行。

面板已经在跑时再双击一次，不会起第二个进程，只会把窗口重新打开。

| 参数 | 默认 | 说明 |
|---|---|---|
| `--port N` | `8899` | 面板端口，只监听 `127.0.0.1` |
| `-t Debug\|Release` | `Debug` | 对应 `build/<类型>/<类型>/bin` 下的 C++ 可执行文件 |
| `-o DIR` | `tools/quickstart` | 生成目录，和 `quick_start.py` 默认一致，pid 与配置两边共用；已加入 `.gitignore`，可随时删 |
| `-c FILE` / `-e FILE` | `res/config/config.yml` / `.env` | 源配置；入口 `.env` 里的 `GB_ADVERTISE_IP` 也会用来探端口 |
| `--delay SEC` | `0.3` | 全部启动时相邻实例的间隔 |
| `--no-browser` | 关 | 只起后端，不打开窗口（调试或远程转发时用） |

## 界面

顶栏从左到右：版本与输出目录信息、运行数和错误数、布局配置下拉、全局按钮。

- **全部启动**：按 `db → game → scene → gateway → login → mail → chat` 顺序拉起当前布局里
  所有没在运行的实例，已在运行的跳过。启动前会先重新生成一份 `<out>/res/config/config.yml`，
  所以改了布局或 `.env` 后再点启动就生效。
- **全部停止**：确认后逐个结束进程。Windows 走 `taskkill /F /T`，Linux 先发 SIGTERM、3 秒没退再
  SIGKILL。这是强制结束，C++ 的四阶段优雅关闭收不到信号，个别日志尾部可能来不及刷盘；
  要优雅退出仍然用窗口模式在对应窗口按 Ctrl+C。
- **全部重启**：全部停止再全部启动。
- **巡检** 和 **robot 自测**：和 `quick_start.py check` 用的是同一套代码。巡检逐个请求 C++ 的 admin
  端点和 Go 的 `/healthz` `/readyz`；robot 再加上 3 次登录、选 gate、进 game 的全链路自测。
  结果在「巡检结果」页签里，顶部「最近巡检」卡片显示通过或未通过。
- **退出面板**：只退出面板进程。

左列按 `tools/services.json` 里的 `category` 分类列出实例（现在的目录是核心：db / game / scene，
接入：gateway，登录与业务：login / mail / chat），每行是状态点、名字、主端口；C++ 实例配了多个逻辑 Worker 时（`config.yml` 的 `worker.<服务名>` > 1）名字和端口之间会多一个小标签（如 `w4`），选中后详情行也会显示 `worker N`。

实例状态有三种：

| 状态 | 判定 |
|---|---|
| 运行中（绿） | 进程活着，并且 `config.yml` 里给该服务声明的端口都在监听 |
| 启动中（黄） | 进程活着，但还有端口没起来，通常几秒后变绿 |
| 已停止（灰） | 没有存活的进程 |

「错误日志（当前）」卡片是所有运行中实例当前日志尾部最近 200 行里 `error` / `critical`
的条数合计，不是历史累计，重启就清零。

## 日志页签

面板读的是服务自己写的 `logs/<服务>/<服务><编号>_<时间戳>.log`；文件不存在或为空时退回到
编排层抓的 `.console.log`（进程早期崩溃、日志库还没初始化时，错误在里面）。
所以面板里看到的就是 `logs/` 目录下那份内容。

- Go 服务的 JSON 行会整理成 `时间|级别|消息 key=value`，去掉每条都一样的 `service` / `app_type` /
  `instance` 字段；C++ 的 `[info]|...` 原样显示。
- 级别下拉分四档：全部、info 及以上、warn / error、仅 error。关键字过滤不区分大小写。
- 勾着「跟随滚动」时新日志会贴到底部；取消后保持当前位置，方便往回翻。
- 页面每 1.2 秒拉一次尾部 400 行，内容没变化就不重绘。
- 「日志目录」按钮直接打开 `logs/<服务名>/`。

## 巡检结果页签

显示最近一次巡检的时间和逐项结果，退出面板前会一直保留在面板进程里。巡检不会写文件，
也不会改动任何服务。

## 添加 / 删除一个实例

不想动整套布局，只想多加一个 game 3，或者删掉某个实例，直接在面板里做。

**添加**：左列顶部点「＋ 添加实例」。弹窗里选服务、填实例号（默认给一个没占用的空号），
game / gateway 再选加入哪个组。下面会列出端口和影响范围，点「添加并启动」后，面板会：

1. 把改动写回当前布局并重新生成 `<out>/res/config/config.yml`；
2. 启动新实例，等它的端口起来；
3. 按需重启依赖分组的进程（见下表）。

服务名非法、实例号重复、编号超出 1..100、没有编译好的 exe，弹窗会直接提示并禁用按钮。
即使整套服务停着，新加的实例也会被单独启动；如果只想先改布局不启动，用「布局」页签。

**删除**：选中实例，点右侧「删除实例」并确认。面板先校验删完后的布局还是合法的，
再停掉这个实例（如果在运行）、从 `instances` 与 `groups` 里同时移除、写回配置并重新生成，
最后重启受影响的进程。日志文件保留不删。

**为什么有时候会顺带重启别的进程**：db 的选址候选、gateway 的 game 表、game 的同组 gateway 表，
都是进程启动时从 config.yml 读进内存的，改文件不会热更新。所以增删、换组这些和分组有关的操作，
需要重启已经运行的受影响进程：

| 操作 | 自动重启（只动正在运行的） |
|---|---|
| 添加 / 删除 game | db + 该组的 gateway |
| 添加 / 删除 gateway | 该组的 game |
| 添加 / 删除 db / scene / login / mail / chat | 无 |

规则来自 `tools/services.json` 的 `grouped` 和 `watch_groups_of`：同组其它分组成员会重启，
`watch_groups_of` 里列了该服务的（db 填了 game）也会跟着重启。弹窗和确认框会先把即将重启的
实例列出来；这些实例上的客户端连接会断开，gateway / game 重新建链一般一两秒内恢复。
添加 game 时先等新实例端口就绪，再去重启依赖方；新加的实例本身不在重启名单里。

**写到哪个文件**：当前布局是 `default` 时，改的是 `tools/quick_start.py` 顶部的 `LAYOUT`
（只替换那一段字符串，其余源码不动，写盘前会先做一次语法检查），之后用 `quick_start.bat`
也会带着新实例；当前布局是另存的配置时，只改 `tools/profiles/<名字>.yml`。

两种删除会被拦下，进程和文件都不会动：删的是某个组里最后一个 game 或 gateway
（组不能没有成员），或者删完布局校验不通过。按提示到「分组」页签把成员挪一挪，或者连同该组其它成员一起去掉。

## 编辑分组

哪些 game 和 gateway 属于同一组，在「分组」页签里点选修改；选中单个 game / gateway 后，
详情标题旁也有「所属组」下拉可以直接换组。

「分组」页签里每个组一张卡片：组号、权重输入框、组内 game / gateway 的勾选框、「删除本组」。
顶部有「＋ 新建组」「重新载入」「保存分组」。

- 勾选一个实例到另一个组时，会自动把它从原来的组里去掉（一个实例只能属于一个组）。
- 权重是一致性 hash 的容量权重，正整数，越大分到的流量越多；只改权重不会重启任何进程。
- 新建组后要把每类成员都至少勾一个（一个组里至少一个 game 和一个 gateway）才能保存；
  删掉整个组同理，先把组里的实例都移到别的组或一起删掉，否则保存时会提示哪个实例还没归组。
- 改完但没保存时，页签上方会实时列出「哪些运行中的实例会重启」；全部合法才允许点「保存分组」。
- 保存时面板依次：校验（每个组每类成员至少一个、每个实例恰好属于一个组、权重 ≥ 1）→ 写回当前布局
  （`default` 回写 `tools/quick_start.py` 的 `LAYOUT`，命名配置写回 `tools/profiles/<名字>.yml`）→
  重新生成配置 → 重启受影响的运行中实例。

换组时会重启谁（只动正在运行的）：

| 改动 | 重启 |
|---|---|
| 某个 game 换组 / 组里增删 game | 这个 game 自己、变动涉及的组里的 gateway、db |
| 某个 gateway 换组 / 组里增删 gateway | 这个 gateway 自己、变动涉及的组里的 game |
| 只改 weight | 不重启 |

「变动涉及的组」指旧组和新组都算：比如把 game3 从组 1 移到组 2，组 1 和组 2 的 gateway 都要重启。
这些进程都是启动时读一次分组，不重启就会继续按旧分组转发。保存后的结果提示里会列实际重启了哪些实例。

## 布局页签

文本框里就是 `quick_start.py` 顶部 `LAYOUT` 的那两段：`instances` 决定每类服务开哪些实例号，
`groups` 决定哪些 game 和 gateway 属于同一组。分组平时在「分组」页签点选修改，这里适合整段粘贴、
对照或另存配置；服务类型清单以 `tools/services.json` 为准。

- **校验**：只检查不保存。规则和 `quick_start.py` 完全一致（服务名、实例号范围、组与实例一致、
  端口不冲突、`.env` 里的 `GB_ADVERTISE_IP` 可连接）。通过后右侧列出每个实例的组和端口，
  文本框整理成标准格式。
- **保存为配置**：校验通过后写到 `tools/profiles/<名字>.yml`。名字只能用字母、数字、下划线和
  短横线，1 到 32 个字符。`default` 对应脚本里的 `LAYOUT`，不能保存覆盖；要改 default 用上面
  的单实例增删、「分组」页签的分组编辑，或直接编辑 `tools/quick_start.py`。
- **切换布局**：用顶栏的布局下拉。只要有实例在运行就会拒绝切换（会提示先全部停止），
  免得运行中的端口表和布局对不上；单实例增删不要求先停。切换后再点启动，才会按新布局
  重新生成 `res/config/config.yml`。
- **载入 default / 重新载入**：放弃编辑，重新读一份文本进来。

## 文件与实现

| 路径 | 作用 |
|---|---|
| `tools/server_panel.py` | 后端：标准库 HTTP 服务 + 进程/端口探测 + 接口 |
| `tools/panel_ui/index.html` | 单页控制台，CSS/JS 都在里面，没有外部依赖 |
| `tools/services.json` | 服务目录（服务类型、分类、分组关系），面板和启服脚本共用，见 [工具手册·新增一种服务类型](../tools/README.md#新增一种服务类型改-toolsservicesjson) |
| `tools/service_catalog.py` | 读取校验 `services.json` |
| `server_panel.bat` / `server_panel.sh` | 启动入口（bat 为纯 ASCII） |
| `tools/profiles/<名字>.yml` | 面板里另存的布局配置，保存时才创建 |
| `<out>/.pids.json` | 进程表，与 `quick_start.py` 共用；面板心中的「实例」就是它 |
| `<out>/.panel.json` | 当前选中的布局配置名 |
| `<out>/.panel_token` | 面板接口令牌（随机生成，重启后沿用，已打开的页面不用刷新也能继续操作） |
| `logs/_panel/panel.log` | 面板自己的操作与异常日志，`pythonw` 下出问题看这里 |

进程管理没有另起一套：布局解析、校验、生成配置、拉起单个进程、按进程树结束、巡检，全部调用
`quick_start.py` 里已有的函数。面板也不在内存里攒状态——每次轮询按 pid 是否存活
（Windows 用 `OpenProcess` + `GetExitCodeProcess`，Linux 用 `kill(pid, 0)`）和端口是否在监听
现算，所以面板重启后状态不会丢。

端口监听判断是**被动读系统监听表**（Windows `GetExtendedTcpTable`，Linux `/proc/net/tcp{,6}`），
不会去连服务端口。早先每 2 秒做一次 TCP connect 探测，C++ 服务的网络层会把每次探测都记成
`Accept` / `Close` / `connection closed`，db 日志会被刷屏，admin / http 端点也会收到一堆空连接；
现在只有监听表读不到（如 macOS）时才退回 connect 探测。通配地址、`127.0.0.1` 和 `.env` 里的
`GB_ADVERTISE_IP` 上的监听都算就绪——`db_server` 的 http 端口只绑宣告地址，只看回环会一直显示未就绪。

单实例增删、分组编辑写回布局时，`default` 改写 `tools/quick_start.py` 顶部的 `LAYOUT`，命名配置改写
`tools/profiles/<名字>.yml`；重新生成 `config.yml` / `message_ids.yml` 时只在内容变化时原子替换，
避免正在启动的进程读到半截文件。Lua 脚本不会拷进生成目录，生成配置的 `lua.dir` 直接指向仓库里的
`script/`。

面板只监听 `127.0.0.1`。页面加载时带一个随机令牌，所有 POST 请求要求请求头里带
`X-Panel-Token`，浏览器里别的网页没法跨站调面板的启停接口。

## 接口一览

需要自己写脚本调的时候可以直接用这些（POST 都要带 `X-Panel-Token`，令牌在页面源码里）：

| 方法与路径 | 说明 |
|---|---|
| `GET /api/health` | `{"service":"gb-panel"}`，用来判断面板是否在跑 |
| `GET /api/state` | 实例列表、状态、端口监听、错误计数、上次巡检、布局配置 |
| `GET /api/logs?label=game2&lines=300&level=warn&q=etcd` | 某个实例的日志尾部 |
| `GET /api/layout?profile=default` | 当前或指定布局的文本 |
| `POST /api/start` `/api/stop` `/api/restart` | 请求体 `{"label":"game2"}` |
| `POST /api/all/start` `/api/all/stop` `/api/all/restart` | 整批操作 |
| `POST /api/check` | `{"robot": false}`；巡检并记下最近一次结果 |
| `POST /api/layout/validate` `/api/layout/save` `/api/layout/apply` | 校验文本 / 另存配置 / 切换配置 |
| `POST /api/layout/add` | `{"service":"game","instance":3,"group":1}`；`group` 只在 `services.json` 里 `grouped: true` 的服务上需要，单组可省略 |
| `POST /api/layout/remove` | `{"label":"game3"}`，停进程并从当前布局移除，返回自动重启了哪些实例 |
| `POST /api/layout/group/move` | `{"label":"game3","group":2}`，把这个实例换到另一个已有组（目标组需已存在） |
| `POST /api/layout/groups/save` | `{"groups":[{"id":1,"weight":1,"game":[1,2],"gateway":[1,2]}]}`，整表保存分组，返回 `restarted` |
| `POST /api/open_log_dir` | `{"label":"game2"}`，打开该服务的日志目录 |
| `POST /api/panel/quit` | 只退出面板 |

`GET /api/state` 里的 `catalog` 就是面板读到的服务目录（`services`、`group_keys`、`categories`、
端口基准和 stride）；增删服务类型后要重启面板进程才会刷新。

## 常见问题

- **双击没反应或窗口没出来**：先看 `logs/_panel/panel.log`；如果提示端口占用，换
  `server_panel.bat --port 8900`。也可以先命令行跑 `python tools/server_panel.py --no-browser`
  看报错。
- **页面提示「缺少面板令牌，请刷新页面」**：面板进程重启过，刷新一下页面即可。
- **没有 Edge，窗口变成浏览器标签页**：环境里找不到 `msedge.exe` 时的正常回退，功能一样。
- **关掉窗口后服务还在跑**：设计如此。重新双击 `server_panel.bat` 回来点「全部停止」，
  或者命令行 `quick_start.bat stop`。
- **停止时日志少了最后几行**：强制结束来不及刷盘，不算异常；要优雅退出用窗口模式按 Ctrl+C。
- **切布局时提示还有实例在运行**：先「全部停止」再切换；切换只影响下次启动。
- **面板里没有新加的服务类型**：确认 `tools/services.json` 和 `res/config/config.yml` 的 `service_types`
  都加了同一条（`app_type`、`name`、`kinds` 对上），然后重启面板进程；页面提示目录解析失败时，
  错误信息会直接显示在顶部横幅里。
- **删不掉某个组，或者保存分组报「xxx 未归属任何 group」**：每个组至少要有一个 game 和一个 gateway，
  先把要保留的实例勾到别的组，再把空的组删掉。想整体换一套组合可以先全部停止再改。
