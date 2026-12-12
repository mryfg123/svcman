# D-Bus 支持（可选编译 + 配置开关）设计规划

状态：草案，只做规划，不写代码。
定位：D-Bus 是**附加前端**，不是替代品。Unix socket + JSON 协议永远是主通道，D-Bus 不可用时一切功能照常。

## 1. 两道门：编译门 + 配置门

只有两道门都打开，D-Bus 才真正生效；缺任一道就完全退回今天的行为，不引入任何依赖或副作用。

| 门 | 打开方式 | 关闭时的行为 |
| --- | --- | --- |
| 编译门 | autotools：`./configure --enable-dbus`；CMake：`-DSVCMAN_DBUS=ON`（默认 `OFF`/`AUTO`） | `src/dbus.c` 编成空壳，零 `libdbus` 依赖，二进制不链接 libdbus |
| 配置门 | `[svcman] dbus=true`、`[logd] dbus=true`（默认 `false`） | 走 socket，不起连接、不申请名字 |

编译门沿用仓库已有的 `AUTO/ON/OFF` 模式（`SVCMAN_EVENTCORE`、`SVCMAN_INI` 就是这么做的）：

- autotools：`AC_ARG_ENABLE([dbus], ...)` + `PKG_CHECK_MODULES([DBUS], [dbus-1 >= 1.10], ...)`，Summary 里加一行 `dbus : yes (1.12.20)` 或 `dbus : no`。
- CMake：`set(SVCMAN_DBUS "OFF" CACHE STRING ...)`，`pkg_check_modules(DBUS dbus-1)`，找不到且用户明确 `ON` 就 `FATAL_ERROR`，`AUTO` 则自动关。
- 编译产物里加一个宏 `SV_WITH_DBUS=1`，只有它才编入真正的实现。
- 关闭编译门时，配置文件写了 `dbus=true` → 启动时**打一条 WARN 并忽略**，退出码不变。这样同一份配置能跨不同构建的二进制使用，不会因为换包而启动失败。

## 2. 总线与身份：`auto` 先系统总线，再会话总线，都不行就退出

规则按 **euid** 分，不与 `--user` 绑定（本轮不设计用户会话）：

| 运行形态 | `dbus_bus=auto` 的尝试顺序 | 名字 | 谁能调 |
| --- | --- | --- | --- |
| euid == 0（系统实例） | 系统总线 | `org.svcman` | root；策略文件可放宽到组 |
| euid != 0（`--non-root` 主守护） | 系统总线 → 会话总线 | `org.svcman.local.<uid>` | `uid == getuid()`，或配置 allow |
| 任意 euid + 接管总线（§8.2） | 自己拉起的私有总线 | `org.svcman` | 同上；地址必须私有 |

**`auto` 在非 root 实例上的绑定顺序**：

1. 试**系统总线**：能连上，且能用 `DO_NOT_QUEUE` 拿到 `org.svcman.local.<uid>` → 停在这里。
2. 连不上、名字被策略拒绝、或名字已被占用 → 释放资源，改试**会话总线**，同样要求"能连上 + 能拿到名字"。
3. 两条都失败时，若配置里有 `dbus-system` / `dbus` 服务，先走**接管**（自己拉起总线再试，§8.2）；没有可接管的对象才**直接退出，退出码 `8`**。任何情况下都不降级成"没有 D-Bus 也硬跑"。

现实含义：系统总线默认策略基本 `deny` 非 root 申请名字，所以第一试多数会失败、最终落在会话总线；但这次尝试必须真的做——在配了 `<allow user="*" own="org.svcman.local.*"/>` 的机器上，应该让它用上系统总线，否则用户失去可发现性（`busctl list` 里看不到）。

**名字解析**（这里固定，避免一处一个写法）：

- euid == 0：`org.svcman`。
- euid != 0：`org.svcman.local.<uid>`，**两条总线用同一个名字**。非 root 永不占用裸 `org.svcman`——否则同机上另有 root 实例时，调用方会分不清自己在跟谁说话。
- 名字可配 `dbus_name`，配置了就不做 `<uid>` 拼接，由配置负责唯一性。

`dbus_bus=system`：只试系统总线，失败即退出 8；`dbus_bus=session`：只试会话总线，失败即退出 8。三种取值下都不存在"没有 D-Bus 也继续跑"。

**非 root 在系统总线上拿到名字时要告警**：`svcman: 警告：以 uid=%d 在系统总线持有 %s，调用方可能误以为该名字属于特权进程`。这不是禁止（管理员可以在策略里放行），但必须留痕。

**调用者白名单（按 euid 判定，不看参数）**：

- euid != 0：只接受 `GetConnectionUnixUser(sender) == getuid()`，其余回 `org.svcman.Error.NotAuthorized`，不进任何处理逻辑。**"我其实是系统式实例"不构成放宽理由**：没有 root 权限就无权代表系统放行别人。
- 唯一放宽方式：配置里显式写 `allow_uid` / `allow_group`（可重复）。与 socket 侧共用同一份配置，规格见 `docs/access-control.md`。
- euid == 0：不看 allow 列表，按系统总线策略 + root 判定；allow 在 root 下不生效但启动时提示一句，免得运维误以为限住了什么。

## 3. 名字冲突：三种策略，与 logd 的 takeover 同构

| `[svcman] dbus_policy` | 请求名字的 flags | 语义 |
| --- | --- | --- |
| `own`（默认） | `DO_NOT_QUEUE` | 这条总线上名字已被占用 → 换下一条总线；没有下一条 → 退出 8 |
| `replace` | `DO_NOT_QUEUE | REPLACE_EXISTING` | 抢占名字（例如旧实例已被 kill -9 留下僵尸连接） |
| `fail` | `DO_NOT_QUEUE` | 名字被占用立即退出 8，不尝试下一条总线（适合"只允许本实例存在"的场景） |

与 `--non-root` 的"总线回退"配合：`own` 是"这条不行就换下一条"，`replace` 是"这条我直接抢"，`fail` 是"这条不行就整体失败"。三种策略的终点都可能是退出 8，只有 `replace`/`own` 在另一条总线上成功时才会继续运行。占用者信息（pid/uid）用 `GetConnectionUnixProcessID` 取到，写进日志便于排查。

## 4. 接口设计（svcman）

名字 `org.svcman`（可配 `dbus_name`），对象路径 `/org/svcman/Manager`，接口 `org.svcman.Manager`。

方法（与 ctl 现有命令一一对应，返回结构化数据而不是拼好的文本）：

| 方法 | 入参 | 出参 | 对应 ctl |
| --- | --- | --- | --- |
| `List()` | — | `a(sssia)` 名字/状态/启用/pid/uptime | `status` |
| `Start(s name)` | 名字 | `(i pid, s msg)` | `start` |
| `Stop(s name)` | 名字 | `(b ok, s msg)` | `stop` |
| `Restart(s name)` | 名字 | `(i pid, s msg)` | `restart` |
| `Enable/Disable(s name)` | 名字 | `(b ok, s msg)` | `enable`/`disable` |
| `Reread()` | — | `a(ss)` 变更摘要 | `reread` |
| `Update()` | — | `a(ss)` 起停摘要 | `update` |
| `GetPid(s name)` | 名字 | `u` | `pid` |
| `Shutdown()` | — | `b`（先回 `NEED_CONFIRM` 语义的 `org.svcman.Error.Confirm`） | `shutdown` |
| `GetFeatures()` | — | `(s version, b dbus, b logd)` | 新增，便于 `svcmanctl` 显示能力 |

属性（`org.svcman.Manager`）：`Version`（s，只读）、`Pid`（u）、`PidFile`（s）、`Socket`（s）、`DbuscName`（s）。

信号（真正的价值所在，socket 协议只能轮询）：

| 信号 | 载荷 | 触发 |
| --- | --- | --- |
| `ProcessStateChanged` | `(s name, s state, i pid, s reason)` | 状态机每次迁移 |
| `ProcessOutput`？ | **不做** | 日志走 logd，见 §5 |
| `ConfigReread` | `(a(ss) changes)` | reread/update 之后 |
| `ShuttingDown` | `(s reason)` | 收到退出请求 |

状态信号必须发在**唯一的状态迁移点**上。现在 `proc.c` 里 `p->state = ST_RUNNING` 有多处直接赋值，规划阶段就要先收敛成 `proc_set_state(p, new)` 单一入口，否则一定会漏发。这是本方案唯一会动到监管核心的改动，需要放在最先做。

## 5. logd 的 D-Bus：只做状态与低频事件，不做日志流

`org.svcman.Log`，路径 `/org/svcman/Log`：

| 成员 | 说明 |
| --- | --- |
| 方法 `Status()` → `(b healthy, s state, t records_written, u ring_bytes, u consumers)` | 今天 `logcat --status` 的内容 |
| 方法 `Recent(u count, s pattern)` → `a(usss)` | 少量回看，**上限 200 条**，超过直接拒绝 |
| 信号 `LogDegraded(u dropped, s reason)` | 环无人消费、写盘失败、限流触发时发一次 |
| 信号 `LogRecovered()` | 恢复直传时发一次 |

明确不做的事：**不通过 D-Bus 传日志流**。D-Bus 单消息有上限（默认 128MB 但实践上远小）、每消息有序列化与策略检查开销，用它追日志等于把日志子系统拖垮。`logcat -f` 继续走 socket，这是正确的通道。

同样明确不做：logd 不提供任何"写日志"入口。用户会话的日志注入仍按 `docs/user-session.md` 的 `SUBMIT` 走 socket —— 但如果将来想省掉 logd 侧新协议，可以让用户会话通过 D-Bus 提交日志；**权衡后再定**，我倾向仍用 socket，理由是高吞吐不该经过总线。

## 6. 安全模型（必须做对，否则等于开了个后门）

三层，缺一层都算设计缺陷：

1. **总线策略文件**：随包安装 `etc/dbus-1/system.d/org.svcman.conf`，默认 `deny` 全部，只 `<allow user="root">`（可选 `<allow group="svcman">`）。不装这个文件时 D-Bus 默认策略本身也是拒绝的，即"忘了装 = 不能用"，方向安全。
2. **守护端身份校验**：每次方法调用取 `GetConnectionUnixUser(sender)`，然后按模式判定：
   - **euid == 0（系统模式）**：只认 root；策略文件里的 `<allow>` 可以更窄（例如只给 `svcman` 组），但代码侧不信任它。
   - **euid != 0（非 root 模式）**：只有 `sender uid == getuid()` 通过；额外放行完全取决于配置里的 `allow_uid` / `allow_group`，**没有 allow 就没有例外**，也不存在"系统模式下才有的隐式放行"。
   - `allow_group` 需要二次查证：D-Bus 只给 uid，不给组。所以用 `GetConnectionUnixProcessID` 拿 pid，再读 `/proc/<pid>/status` 的 `Groups:` 行比对。pid 复用会让这个判定存在极小的 TOCTOU 窗口，因此**组放行只用于人机运维场景，脚本/自动化请用 `allow_uid`**。读不到 `/proc`（pid 已退出）按拒绝处理。
   - 不依赖策略文件装好了没有——策略文件是运维可能改的，代码校验才是底线。
3. **按调用者过滤返回值**：`logd.Recent()` 只返回调用者本人 uid 的记录，root 才可 `all=true`。非 root 的 svcman 实例里所有服务本来就属于自己，`List()` 不需要按调用者裁剪——但**前提是第 2 层已经过了**，未授权的调用者连 `List()` 都拿不到。这与 `docs/user-session.md` 里 `LOGCAT` 只回自己行的原则一致。

另外两个细节：

- 错误一律用固定英文错误名（`org.svcman.Error.NotAuthorized` / `.UnknownProgram` / `.Confirm` / `.NoDbus`），**消息体走 `.po` 本地化**。这与现有"协议头英文、内容本地化"的规则一致。
- 信号不携带敏感信息：理由同日志（不泄露别人的服务名给无关进程）。系统总线上信号是广播的，所以 `ProcessStateChanged` 的载荷里只放名字与状态，不放命令行、环境变量、working_dir。

## 7. 事件循环集成（这是本方案最实的成本）

现状：`src/ev_poll.c` 的 `ev_run()` 里是 `poll(&pfd, 1, 200)` **硬编码一个 fd**；`src/ev_libevent.c` 也只挂了 listen fd 与 tick。D-Bus 连接需要自己的 fd 参与 poll。

因此必须新增：

```
int ev_add_watch(int fd, short events, sv_watch_cb cb, void *ud);
```

三个后端都要实现（poll 用动态 `pollfd` 数组；libevent 用 `event_new(base, fd, EV_READ|EV_PERSIST, ...)`）。不动这一步的话只剩两个下策：靠 200ms tick 里 `dbus_connection_read_write_dispatch(conn, 0)` 轮询——延迟可接受但与设计原则相悖（把事件驱动退化成轮询），且信号高峰时会积压。

logd 侧容易：它已经是动态 `pollfd` 数组，加一个 fd 即可。

主流程要求：

- `dbus_connection_set_exit_on_disconnect(conn, FALSE)`，断线不能让守护进程退出。
- 每 tick 检查连接健康，断了进入重试（§8）。
- 方法处理函数里绝不能阻塞：不做 `sleep`、不等子进程、不做同步磁盘 IO。`start` 只登记并返回，真正的 spawn 留给下一次 tick。

## 8. 绑定：直连 → 接管 → 退出（启动期），降级（运行期）

启动期与运行期分开处理，因为两者对用户的含义完全不同。

**启动期（`dbus=true` 且已编译 D-Bus）**

| 情形 | 行为 |
| --- | --- |
| 系统总线拿到名字 | 用系统总线，继续启动 |
| 系统总线不行、会话总线拿到名字 | 用会话总线，继续启动，WARN 一条说明已回退 |
| 两条都不行且无可接管对象 | 打 ERRO（说明两条总线各自失败的原因），**退出码 8**，不留 socket、不留 pidfile |
| 有可接管对象但接管失败 | 打 ERRO（标明是 spawnerr / 提前退出 / 超时 / 名字被拒哪一步），**退出码 8**，收掉 provider 子进程 |
| 编译时没开 D-Bus，但配置 `dbus=true` | 只 WARN 并忽略，正常启动（§1），与"总线失败"不是一类事 |

退出码 `8` 定义为"控制面身份无法建立"：不是配置写错（那是 2），也不是权限不够（那是 3），而是环境里没有可用的总线或名字批不下来。放在 `SV_EX_NO_DAEMON=6` 之后编号，文档与 `svcmanctl` 的报错文案里都写清楚。

**8.1 什么叫"可绑定"**

不要用"连得上"当成功条件，要三个条件同时成立：

1. `dbus_bus_get(bus)` 返回非 NULL（总线守护在、地址可解析、认证通过）。
2. `dbus_bus_request_name(conn, name, DO_NOT_QUEUE)` 返回 `PRIMARY_OWNER`。
   - 返回 `IN_QUEUE` / `EXISTS` → 名字被别人占着（`dbus_policy=own` 视为失败，`replace` 时改用 `REPLACE_EXISTING` 重试一次）。
   - 返回 `DBUS_ERROR_ACCESS_DENIED` → 策略不让本 uid 拥有该名字，视为失败并记录"策略拒绝"。
3. 连接未在同一秒内被总线踢掉（可选：`dbus_connection_get_is_connected` 复核一次）。

三者任一失败即整条总线算失败，进入下一试。失败原因要分别记下来，退出 8 时一并写进 ERRO，否则"两条都不行"是一句没法排查的话。

**8.2 接管模式：配置里有 `dbus-system` / `dbus` 服务时，先拉起总线再重试**

绑定失败不等于立刻退出。如果配置里存在名为 `dbus-system` 或 `dbus` 的服务，svcman 可以**自己把总线守护拉起来**，然后再绑——也就是"完全接管 D-Bus 启动"。

配置键：

```ini
[svcman]
dbus=true
dbus_provider=auto        ; auto | dbus-system | dbus | none
dbus_address=             ; 接管模式下的连接地址，如 unix:path=/run/user/1000/svcman-bus
dbus_provider_wait=10     ; 等总线就绪的上限秒数，硬上限 60
```

识别规则：

- `auto`：先找程序名精确等于 `dbus-system` 的 `[program:...]`，没有再看 `dbus`。只看**程序名**，不匹配命令行字符串。
- 候选必须处于启用状态（`enable-services` 里有它），否则视为没有：不偷偷启动被管理员禁用的服务，直接按"两条都不行"处理（退出 8）。
- `none`：关闭接管，只做直连尝试。
- 找到候选后打一条 INFO：`系统总线不可用，尝试启动 dbus-system 以接管`。

接管流程（按顺序，全部发生在 socket bind 之前）：

1. **起点不变**：先按 §2 的顺序试直连；直连失败且存在候选，才进入接管。
2. **注入地址**：把 `dbus_address` 写进该程序的进程环境（`DBUS_SYSTEM_BUS_ADDRESS` 或 `DBUS_SESSION_BUS_ADDRESS`，按总线类型），保证"总线听在哪"与"svcman 连哪"是同一个值。这一步是必需的——靠用户在 `environment=` 里手写、再让 svcman 从别处读，几乎必然对不上。
3. **只启动它一个**：`proc_start(dbus-system)`，然后进入等待循环（50ms 一步，最多 `dbus_provider_wait` 秒），每步做三件事：`proc_poll`（推进状态机，抓 `spawnerr`）、尝试 `dbus_bus_get`、检查它是否已进入 FATAL/退出。
4. **成功**：总线可达 → 按 §8.1 申请名字 → 继续启动其余服务。
5. **失败**（spawnerr、提前退出、超时）：打 ERRO 说明失败阶段，退出 8；若还有未试的会话总线，先按 §2 试完再退出。

接管与监管的关系：

- 被接管的 provider 就是普通受监管程序（`autorestart` 由它自己的配置决定）。它退出 → 总线消失 → 按 §8 运行期逻辑降级；它被 autorestart 拉起 → 总线回来 → 重新申请名字，回到 `owned`。不需要额外机制。
- 已经由接管流程启动的 provider，在后续 autostart 阶段必须跳过（标记为已启动），否则会起两个。
- 接管失败退出 8 时，要把它留下的子进程收掉，不留孤儿。

**接管模式下的名字规则（与 §2 的例外）**：

| 运行形态 | 名字 |
| --- | --- |
| euid == 0 + 接管 | `org.svcman` |
| euid != 0 + 接管 | **`org.svcman`**（不再是 `org.svcman.local.<uid>`） |

理由：这条总线是 svcman 自己拉起来的私有总线，机上不存在另一个 root 实例跟它争这个名字，占用裸名不会让调用方误解；反过来，若在这种场景还叫 `local.<uid>`，调用方就得为"谁管着总线"写两套名字。

**但必须加一个前提校验**，否则非 root 占裸名就是真的在冒充：

- `dbus_address` 必须是本实例可独占的地址：`unix:path=` 落在 `$XDG_RUNTIME_DIR`、`~/.local/tmp`（或 root 下的 `/run/dbus`）之内，父目录属主为本进程 uid 且权限 `0700`；或使用 abstract socket（无文件系统暴露）。
- 总线就绪后把该 socket `chmod 0600`，别指望 dbus-daemon 的默认 umask。
- 地址指向共享的系统总线 socket（如非 root 却写 `unix:path=/run/dbus/system_bus_socket`）→ 拒绝接管，报配置错误（退出 2）。共享总线上非 root 占裸名会真的骗到人。
- 满足以上条件仍打一条 WARN：`已接管总线并在 %s 持有 org.svcman（uid=%d）`。

顺序要求：绑定必须发生在 **daemonize 之后、socket bind 之前**。放在 daemonize 之后是因为 D-Bus 连接在 fork 前建会被子进程继承成坏状态；放在 socket bind 之前是为了让"退出 8"不留下半成品 socket 文件，pidfile 也随进程退出自然释放。

**运行期（已经成功绑上之后）**

- 总线守护进程挂了、连接断开：`dbus_connection_set_exit_on_disconnect(FALSE)` 保证进程不退出；进入重试（5 秒间隔、最多约 1 分钟），期间 socket 一切正常，服务监管不受影响。
- 重试用尽仍失败：`dbus` 状态置 `degraded`，只打一次 ERRO，不再重试；后续 `update`/配置变更时再试一次。
- 恢复后重新申请名字，成功则回到 `owned`，并在日志里记一条 `已重新接管 D-Bus 名字`。

两者不冲突：启动期"没有总线就是不启动"，运行期"总线走了不能把服务监管一起带走"。

**状态可观测**：`svcmanctl status` 的 JSON 里加 `dbus` 字段（`off` / `connecting` / `owned` / `conflict` / `degraded`）与 `dbus_bus` 字段（`system` / `session` / 空），这样"为什么我的 `dbus-send` 连不上、它挂在哪条总线上"能一眼看出。

## 9. 测试计划

不能依赖本机有系统总线（CI 容器通常没有）。做法：用 `dbus-run-session` 或 `dbus-daemon --print-address` 起一条**私有会话总线**，把 `DBUS_SESSION_BUS_ADDRESS` 指过去，被测守护默认按 `auto` 走（也能用 `dbus_bus=` 固定一条总线做对照）。

客户端用 `dbus-send`（与 `libdbus-1` 同包，不引入 gdbus/glib 依赖），断言：

1. 未开编译门：`dbus=true` 时分不出 D-Bus，WARN 一条，功能正常。
2. 开了编译门但 `dbus=false`：不申请名字（总线上 `ListNames` 看不到 `org.svcman`）。
3. `dbus=true`：名字被持有，`List()` 返回服务与状态。
4. `Start()` 成功 → `ProcessStateChanged` 信号到达（用 `dbus-monitor` 抓）。
5. `Shutdown()` 返回 `org.svcman.Error.Confirm`，再调一次 `true` 才真退出。
6. 名字冲突：先在两条总线上都占住名字，`dbus_policy=own` 的第二个实例退出 8；只占住系统总线的名字时，它以会话总线继续跑；`replace` 时直接抢到系统总线上的名字。
7. 启动回退：把 `DBUS_SYSTEM_BUS_ADDRESS` 指向一条不存在的地址、只留会话总线 → `dbus=owned` 且 `dbus_bus=session`，日志有一条"已回退到会话总线"。
7e. **接管成功**：私有系统总线地址指向一条不存在的 socket，配置里放一个 `[program:dbus-system]`（命令就是 `dbus-daemon --nofork --address=$addr`）。断言：实例没有退出，日志有"尝试启动 dbus-system 以接管"与 `spawned: 'dbus-system'`，最终 `dbus=owned` 且 `dbus_bus=system`，其它服务在总线就绪之后才起。
7f. **接管 + 非 root 裸名**：以非 root 跑 7e 的配置（地址在 `$XDG_RUNTIME_DIR` 或 `~/.local/tmp`）→ 名字是 `org.svcman`（不是 `local.<uid>`），日志有一条"已接管总线并在 … 持有 org.svcman"，且该 socket 权限为 `0600`（用 `stat -c %a` 断言）。
7g. **接管失败**：provider 命令写成 `/bin/false`（或指向不存在的可执行）→ `spawnerr`/提前退出被识别，最终退出码 8，且没有遗留 provider 子进程（`pgrep` 断言）。
7h. **接管后总线又挂**：在 7e 里 `kill -9` 掉 dbus-daemon → provider 被 autorestart 拉起 → 名字重新申请成功，`dbus` 经历 `degraded → owned`，服务监管全程未受影响。
7i. **禁用的 provider**：把 `dbus-system` 从 enable 目录移除 → 不接管，直接退出 8（不偷偷启动被禁用的服务）。
7d. 非 root 在系统总线成功：起一条私有*系统*总线（`DBUS_SYSTEM_BUS_ADDRESS` 指向私有地址）并写一份允许该 uid own `org.svcman.local.*` 的策略，非 root 实例应以 `dbus_bus=system` 持有 `org.svcman.local.<uid>`，日志出现"调用方可能误以为该名字属于特权进程"的 WARN，且 `ListNames` 里**没有**裸 `org.svcman`。
7b. 启动两种都失败：两条地址都指向不存在的 socket → 退出码 8，**不产生 socket 文件、pidfile 已释放**（用 `ls` 断言目录干净）。
7c. 运行期断线：先正常绑上，再杀掉私有总线 → 守护进程不退出，`status` 里 `dbus=degraded`，服务仍可起停；总线恢复并 `update` 后回到 `owned`。
8. 鉴权：以另一个 uid（`setpriv --reuid` 或 `sudo -u nobody`）调用 `Shutdown()` → `NotAuthorized`。
8b. 非 root 实例只认自己：同一测试总线上，另一个 uid 调用 `List()` 也被 `NotAuthorized`（不是空列表，是不放行）。
8c. allow 例外：配置 `allow_uid = 1001` 后该 uid 可调 `List()`；删掉该行立刻恢复拒绝。`allow_group` 用 `/proc/<pid>/status` 的 `Groups:` 判定，测一个命中组与一个不相干组。
9. logd：`Status()` 正常；`Recent(n=10000)` 被拒；`LogDegraded` 在无人消费 3 秒后到达。
10. 集成回归：七个既有套件全绿；`--enable-dbus` 与 `--disable-dbus` 两种构建都跑一遍。

## 10. 分阶段

| 阶段 | 内容 | 产出 |
| --- | --- | --- |
| D1 | `ev_add_watch` 三后端实现；`proc_set_state()` 单一迁移点 | 无 D-Bus 也能编译，纯重构 |
| D2 | 编译门（autotools + CMake）、`src/dbus.c` 骨架、配置门、总线回退链与退出 8、运行期降级与状态上报 | 开关接线完整，总线上还没有接口 |
| D3 | `org.svcman.Manager` 方法与信号、身份校验、策略文件、**接管模式（provider 识别 + 早启动 + 等待 + 重绑）** | 方法可用，`dbus-send` 能调通，接管路径可用 |
| D4 | `org.svcman.Log`（Status/Recent/信号）、`tests/dbus.sh`、po 增量、README | 可交付 |

工作量估算：D1 一天（动核心，需全量回归）、D2 半天、D3 一天半（接管模式是最容易出状态漏洞的一段）、D4 半天。

## 11. 为什么不选其他方案

- **sd-bus（libsystemd）**：少一层库，但本机 `pkg-config libsystemd` 就找不到，且它把"有没有 systemd"重新绑进来；容器镜像里常常没有。`libdbus-1` 在本机是 1.12.20，成熟、生态全。
- **自己实现 D-Bus 线协议**：为了"零依赖"手写认证与序列化，工作量与出错风险都不划算。
- **只做 systemd unit 不做 D-Bus**：`systemctl` 能起停，但拿不到"哪个服务在 BACKOFF、为什么"这种细粒度状态，而这正是本项目比 systemd 轻的地方。

## 12. 风险

1. **动核心状态机**：`proc_set_state` 收敛要改 `proc.c` 多处，是本方案唯一可能引入回归的地方，必须放第一步并全量回归。
2. **策略文件形同虚设**：只装 policy 不做代码校验，运维删了文件就全线放行。已要求三层校验。
3. **名字抢占**：`replace` 会踢掉正在运行的实例的 D-Bus 存在感，容易误用，默认必须是 `own`。
4. **信号风暴**：100 个服务同时重启会连发 100 个信号，总线侧可能来不及排空。需要对 `ProcessStateChanged` 做合并（同一 tick 内同一服务的多次迁移只发最终态）。
5. **阻塞风险**：`dbus_bus_get`/`request_name` 默认超时在 25 秒级别，在主线程直接调会让监管停摆。必须放启动早期，并给 `dbus_connection_set_timeout` 设短值（如 2 秒），或异步申请后再收结果。
6. **"两条总线都没有"就是硬失败**：容器与极简环境常常两样都没有，`dbus=true` 就等于起不来（退出 8）。这是刻意取舍——配置声明要 D-Bus，环境给不出就该在启动时报清楚。默认值必须是 `false`，示例配置要写明"没总线就别开"。
7. **接管模式的鸡生蛋**：早期启动 provider 时事件循环还没跑、socket 还没绑，只能靠有界等待循环推进 `proc_poll`。写成"等到成功为止"就会在 provider 卡住时把整个启动挂死；必须严格按 `dbus_provider_wait` 到期退出 8。
8. **接管期的孤儿与残留**：退出 8 前必须收掉 provider 子进程，否则下次启动会撞上"名字已被占用 / 地址已存在"。地址是文件系统 socket 时还要清掉旧文件。
9. **非 root 占裸名的诱惑**：非 root 实例在系统总线上只许用 `org.svcman.local.<uid>`；唯一例外是接管模式（总线由本实例自己拉起、地址独占），那时才用裸 `org.svcman`（§8.2）。除这两种情形外代码强制拒绝裸名，不看 `dbus_bus` 配置。

## 13. 需要你确认的五点

1. 库：**`libdbus-1`**（推荐，本机 1.12.20 就位）还是 `sd-bus`（需要 libsystemd，本机缺）？
2. 名字与授权范围：`org.svcman` 只允许 `root`，还是也给一个 `svcman` 用户组（便于运维脚本以组身份调用）？
3. logd 的 `Recent()` 上限：200 条够不够，还是要可配（`[logd] dbus_recent_max`）？
4. 接管模式的默认值：`dbus_provider=auto`（默认自动找 `dbus-system`/`dbus`）可以，还是希望默认 `none`、只在显式配置时才接管？我倾向 `auto`，但要确认你希望"默认就可能自己去拉起总线守护"这件事。
5. 接管时是否允许"只接管会话总线"（非 root 又没有私有地址的场景），还是接管只针对系统总线？
