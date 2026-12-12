# 用户会话（`svcman --user`）设计规划

状态：草案 v2，只做规划，不改代码。
v2 变更：用户会话**不再自带日志子系统**，日志直接汇入系统 logd；用户服务只能以当前用户身份运行。

## 1. 目标与非目标

目标：

1. 同一个二进制既能当系统服务管理器，也能当用户级服务管理器；`--user` 是唯一开关。
2. 用户登录后能起自己的守护进程，用 `svcmanctl --user` 起停、查状态、看日志。
3. 与系统实例**完全隔离**：socket、pidfile、程序目录各自独立，可同时运行互不干扰。
4. 日志**统一汇入系统 logd**，用户侧不跑 logd、不建共享内存环、不占 `/dev/log`。
5. 管理员可通过 `/etc/svcman/svcman-user.conf` 统一设策略。

非目标：

- 不做跨用户共享的用户会话；不做 root 代理提权。
- 用户会话不支持 `user=` 切换身份（见 §4，强制当前用户）。
- 用户会话不采集 syslog（`/dev/log` 只属于系统 logd）。

## 2. 路径解析（单一来源）

新增 `struct sv_paths` 与 `sv_paths_init(&p, mode)`，`mode` 为 `SV_MODE_SYSTEM` / `SV_MODE_USER`。svcman / svcmanctl / svcmanlogd 三端共用，禁止各文件自己拼路径。系统模式的 `SV_DEFAULT_*` 宏保持原样。

| 用途 | 系统模式 | 用户模式 |
| --- | --- | --- |
| 主配置 | `PREFIX/etc/svcman/svcman.conf` | `$HOME/.local/etc/svcman/svcman.conf` |
| 控制 socket | `PREFIX/var/run/svcman.sock` | `$HOME/.local/tmp/svcman.sock` |
| pidfile | `PREFIX/var/run/svcman.pid` | `$HOME/.local/tmp/svcman.pid` |
| 程序目录 | `PREFIX/etc/svcman/services` | `$HOME/.local/etc/svcman/services` |
| 启用目录 | `PREFIX/etc/svcman/enable-services` | `$HOME/.local/etc/svcman/enable-services` |
| **日志出口** | 自己的 logd（环形缓冲） | **系统 logd 的控制 socket** |
| logd socket 来源 | 自己的配置 | ① 用户配置 `log_socket` ② `/etc/svcman/svcmanlogd.conf` 的 `[logd] socket` ③ 构建时默认 `SV_DEFAULT_LOG_SOCK` |
| 兜底日志文件 | `PREFIX/var/log/svcman.log`（降级镜像） | `$HOME/.local/var/log/svcman.log`（**仅** logd 不可达时） |
| 系统策略 | — | `/etc/svcman/svcman-user.conf`（只读） |
| 语言包 | `PREFIX/share/locale` | 同左（系统语言包） |

规则：

- `$HOME` 为空 → 退出 2（`$HOME is not set`），不猜 `/etc/passwd`。
- `~/.local/tmp` 不存在则创建 `0700`；已存在但属主非当前 uid 或权限位含组/其他 → 拒绝启动，退出 3（防符号链接抢占）。
- 控制 socket 默认 `0600`。accept 后立即用 `SO_PEERCRED` 取 `(pid, uid, gid)` 校验：**非 root 实例只认 `uid == getuid()`**，不符立刻 `close()`，连协议头都不发（不给探测机会）。唯一例外是配置里显式写了 `allow_uid` / `allow_group`（见 §5），没有 allow 就没有例外。
- 校验发生在**每个连接**上，不是只在启动时判断一次；同一个守护进程后来的新连接照样过这道检查。
- 校验必须早于读命令：先把不速之客关掉，再谈解析，避免半条命令已经产生副作用。
- 这条规则与 `svcman --non-root` 起的主守护共用同一实现、同一份 allow 配置；socket 权限配得过宽（含 `0666`）时的启动告警也在同一处，统一规格见 `docs/access-control.md`。
- 系统 logd socket 位置按上表三级回退；读到 `/etc/svcman/svcmanlogd.conf` 但解析失败时**不静默容忍**，告警后回退到构建时默认值。
- 用户路径一律取自 `$HOME`，**绝不回落到 `PREFIX`**（安装目录普通用户不可写，会静默丢日志）。

## 3. 启动模式矩阵

三种运行形态，**身份约束按 euid 判定，不看参数**：只要不是 root，就只认"自己"。

| 行为 | 系统模式（euid=0） | `--non-root`（euid≠0） | `--user`（euid≠0） |
| --- | --- | --- | --- |
| 定位 | 系统服务管理器 | 无 root 权限的系统式实例（脚本、容器、CI、`systemd --user` 之外的自定义 unit） | 用户会话 |
| 前置检查 | 需 root | 允许；不加 `--non-root` 时空会告警 | 强制非 root；euid=0 直接拒绝（退出 1） |
| `[program:x] user=` | 生效 | 忽略并告警一次，进程 uid = 当前用户 | 同左 |
| `minfds` / `minprocs` | 尝试提升 | 忽略，沿用现有告警 | 同左 |
| `/dev/log` | 按 `takeover` 尝试绑定 | 可尝试（同系统模式） | 不参与，写了也忽略并告警 |
| 日志通道 | 环形缓冲 + 自己的 logd | 同系统模式 | 直连系统 logd（§6） |
| **控制面调用者** | root（策略文件可放宽到组） | **uid == getuid() 或配置 allow** | **uid == getuid() 或配置 allow** |
| **D-Bus 调用者** | root（策略文件可放宽） | **uid == getuid() 或配置 allow** | **uid == getuid() 或配置 allow** |
| 默认路径 | `PREFIX/...` | `PREFIX/...`（需自行保证可写） | `$HOME/.local/...` |
| 单实例 | pidfile `flock` | 同规则 | 同规则 |
| 陈旧 socket / pidfile | 无主则回收 | 同规则 | 同规则 |

`--user` 隐式等于 `--non-root`，不再输出非 root 警告。`--socket` 可覆盖控制 socket（测试用），`--logd-socket` 可覆盖日志出口。

`--non-root` 与 `--user` 的差别只在**路径与日志通道**，不在身份校验：两者都是"非 root 实例"，因此都只接受同 uid 的客户端（或 allow 里的条目）。这条不能因为"它其实是系统式实例"而放宽——只要进程没有 root 权限，它就无权代表系统放行别的用户。

### 3.1 socket 权限过宽告警

`[svcman] sockperm`（八进制，默认 `0600`）决定控制 socket 的文件权限。

规则：**非 root 实例（`--non-root` 或 `--user`）下，只要 `sockperm` 带组或其他的读写位（`perm & 0077 != 0`），启动就打一条 WARN**，并写明实际值与建议值：

```
WARN sockperm 0666 过宽：非 root 实例建议 0600
```

细节：

- 只告警，**不强制改写**。因为 accept 层已经会拒绝非本人 uid，0666 并不会真的把控制权交给别人；但它会让别的用户能建立连接再被踢掉，留下连接噪声与探测面（对方能确认"这里有个 svcman 在跑"）。
- 告警在启动时打一次，并同时进日志；运行期不重复刷屏。
- 若同时配了 `sockgroup` 而组位又是开的，措辞升级为"同组用户可连接，但会被 uid 校验拒绝；要真放行请把该组写进 `allow_group`"。这条一致性检查能省掉"我明明把组配好了为什么队友还是连不上"的排查。
- 系统模式（euid=0）也走同一条告警。root 实例没有 uid 校验兜底，`0666` 意味着本机任何用户都能尝试发命令，风险比非 root 实例更高，更该提示。

## 4. 身份约束（用户会话只能跑当前用户的服务）

- 所有服务进程 `setuid` 动作在用户模式下整体禁用，`argv[0]` 直接以当前 uid/gid 启动。配置写 `user=alice` 时：忽略该键 + 一条 WARN `user= 在用户会话中被忽略，服务始终以当前用户运行`。
- 补充组（`initgroups`）同样不做，环境变量保持继承当前会话。
- 因为不需要切 uid，`--user` 模式下 **privilege drop 相关代码路径（setuid/setgid/setgroups）整段跳过**，也避免出现"以 root 启动用户会话"这类越权组合。
- `working_dir` 指向用户不可读的目录时，属正常的 spawn 失败，报 `spawnerr:`，不做特殊处理。

## 5. 配置分层与合并语义

三层，优先级从高到低：

1. `--config` 显式指定的文件（测试用）。
2. `$HOME/.local/etc/svcman/svcman.conf`（用户自己的配置，缺失则全用默认值仍可启动）。
3. `/etc/svcman/svcman-user.conf`（管理员策略，只读，缺失等价"全部允许"）。

只有第 3 层是策略，用户层不能越过。建议键集（键少才好审计）：

```ini
[user]
enable = yes                 ; no 时 svcman --user 直接拒绝
shared_program_dir = /etc/svcman/user-services   ; 只读下发，用户目录优先
max_programs = 32            ; 0 不限
logd_socket =                ; 空表示走默认解析链
allow_extra = yes            ; no 时用户配置里的 allow_uid/allow_group 一律不生效
```

用户自己的 `svcman.conf` 里可以放宽控制面（默认不放宽）：

```ini
[svcman]
allow_uid = 1001             ; 可重复，逐个列出额外放行的 uid
allow_group = devops         ; 可重复，放行某个组的成员（需查 /proc 补组信息）
```

放宽规则：

- 不写 allow 时，非 root 实例**只接受 `uid == getuid()`** 的连接，这是硬默认。
- 写了 `allow_uid` 才额外放行指定 uid；`allow_group` 因为 `SO_PEERCRED` 只给主 gid，需要读 `/proc/<peerpid>/status` 的 `Groups:` 行，pid 提前退出的按拒绝处理——组放行只适合人机运维，脚本请用 `allow_uid`。
- 每次放宽都在启动时汇总一条 WARN：`控制面已放行 N 个额外 uid / M 个组`，让"我是不是把门开大了"这件事在日志里留痕。
- `allow_uid = 0`（root）技术上允许但不建议：root 本就能绕过一切，写上去只会让审计误以为存在边界。

语义：

- `enable = no` → 打印"管理员已禁用用户会话"，退出 2。
- `max_programs` 在启动前校验，不是跑到一半才失败。
- `shared_program_dir` 里的服务只读：可 start/stop/status，不可 enable/disable（拒绝并说明原因）。
- 策略文件解析失败（语法错、未知键）→ 拒绝启动并指明行号，不做宽容忽略，避免策略静默失效。
- 运行期修改策略文件不影响已运行的会话，需 restart 生效；文档中写明。

## 6. 日志链路：直连系统 logd

### 6.1 为什么不是"自己的 logd 或自己的环"

用户会话如果自己建环形缓冲，就需要有人在用户侧消费它；那个消费者等于又一个 logd，违背"用户会话没有日志系统"。而让系统 logd 去遍历 `/dev/shm` 找各个用户的段，会引入发现机制、跨 uid 权限、段的生命周期三类麻烦。

因此用户模式的日志走**控制 socket 直传**：`svcman --user` 打开系统 logd 的 socket，把每条日志按帧写进去，logd 落盘。用户侧没有缓冲段、没有第二个守护进程、没有第二个日志目录。

### 6.2 协议增量（logd 控制 socket 上新增一条流式命令）

沿用现有文本协议风格（`OK` / `ERROR <code>`）：

```
→ SUBMIT\n
← OK\n                        ; 之后进入单向推流，不再接受其他命令
→ L <level> <pid> <taglen> <msglen>\n<tag><msg>
→ L ...
```

- 身份不由报文声明，由 `SO_PEERCRED` 取连接 uid，logd 自己盖章。用户无法伪造他人身份。
- 落盘格式与系统模式一致，只在 tag 前加会话归属：`2026-12-06 09:12:03,114 INFO alice:web[1234]: 已启动: 'web' pid 1234`。这样一份 `all.log` 里能分清是谁的服务，且不改列数与级别词。
- 级别词不做信任问题处理（写错了只影响自己那几行）。

### 6.3 logd 侧改动

- 现有 `poll()` + `g_clients[]`（每连接非阻塞、独立读/写缓冲）直接复用，改动是给连接加一个 `SUBMIT` 状态机与 `uid` 字段，而不是重写事件循环。`LD_MAX_CLIENTS` 需要上调（建议 64），并给 SUBMIT 连接单独的占用上限，避免日志推送把 logcat 的连接名额挤光。
- 加固：单行上限沿用 `SV_LINE_MAX`（4096），超长帧丢弃并计数；每 uid 每秒行数限流（如 2000 行/秒），超限丢弃并每 10 秒汇总告警一条，防止某个用户刷爆磁盘。
- 磁盘压力：用户日志与系统日志写同一份文件（或同一目录按 route 分流），保留现有"不限量、不轮转"策略不变，限流是主要防线。
- socket 权限：控制 socket 今天是 `0600`（第 855 行的 `chmod`），要放到 `0666` 才能收用户日志，因此必须**按命令鉴权**补齐——`SUBMIT` 允许任意 uid；`LOGCAT`/`SUBSCRIBE` 只返回调用者自己 uid 的记录（root 可取全部，`--all`）；`STATUS` 只返回非敏感计数。这样既能收日志，又不泄露别人的日志内容。

### 6.4 不可达时怎么办

- 启动时连不上 logd：内存里攒一段（上限 64KB），每 2 秒重试；期间不阻塞进程监管。
- 攒满或持续 30 秒仍失败：切到兜底文件 `$HOME/.local/var/log/svcman.log`（与现有 degraded 镜像同一套写法），打一条 WARN 说明已降级；logd 恢复后继续直传，兜底文件不再续写。
- 连接中途断开：同上，重连成功后不补发已丢弃的行，只在日志里留一条 `日志通道中断，已重连`。
- 用户会话不因日志不可用而拒绝启动——日志是旁路，监管是主业。

## 7. `svcmanctl --user`

- 路径解析与守护端共用 `sv_paths_init(SV_MODE_USER)`，两边算出的 socket 必然一致。
- `SVCMAN_USER=1` 等价于 `--user`，方便写进 shell rc；显式 `--user` 优先。
- 子命令全保留：`status / start / stop / restart / update / reread / enable / disable / shutdown / pid / logcat`。
- `logcat --user` 连的是**系统 logd**（不是用户 socket），服务端按 uid 过滤，只回自己的行；`logcat --all` 仅 root 可用。`-f` 跟随、`--json`、`-n` 等参数行为不变。
- 会话未启动时退出 6 并提示 `用户会话未启动：先运行 svcman --user`；不做隐式 fork 后台。
- 不带 `--user` 的 ctl 若发现 euid 非 root 且系统 socket 不可读，提示"也许你想要 svcmanctl --user"，但不自动切换。

## 8. 会话生命周期

- 手动：`svcman --user`（前台）/ `svcman --user -d`（后台）。
- 登录自启（推荐）：`scripts/svcman-user.service`（systemd user unit，`ExecStart=.../svcman --user --non-root`），`systemctl --user enable --now svcman-user`。注销即停，socket 自动释放。
- 关闭路径复用现有逻辑（`waiting for x to stop` → 超时 `killing ... with SIGKILL` → `stopped`），进程全部停妥后再断开 logd 连接。

## 9. 国际化增量

新增 po 条目约 20 条：`$HOME is not set`、`用户会话已被管理员禁用`、`目录 %s 权限过宽（需要 0700）`、`user= 在用户会话中被忽略，服务始终以当前用户运行`、`共享服务目录中的服务不可启用/禁用`、`超出 max_programs 上限（%d > %d）`、`用户会话未启动：先运行 svcman --user`、`日志通道不可达，已降级为本地文件`、`日志通道中断，已重连`。

语言优先级不变：配置 > `LANG` > 中文；用户模式读用户自己的配置。级别词仍是 `INFO/WARN/ERRO/CRIT/DEBG`，不翻译。

## 10. 退出码

| 码 | 含义 | 用户模式新增情形 |
| --- | --- | --- |
| 1 | 用法错误 | `--user` 却以 root 运行 |
| 2 | 配置错误 | `$HOME` 未设置；策略 `enable=no`；策略解析失败；超 `max_programs` |
| 3 | 权限错误 | `~/.local/tmp` 属主不符或权限过宽 |
| 6 | 守护未运行 | `svcmanctl --user` 连不上用户会话 |

## 11. 测试计划

新增 `tests/user.sh`（临时 `HOME`，不污染真实家目录）：

1. `HOME` 为空 → 退出 2，中文报错。
2. 首次启动建出 `~/.local/tmp`（0700）与 socket（0600）。
3. `start/status/stop` 正常，`status` 为中文。
4. 程序目录 `services/` 被发现；权限 `0777` 时报错。
5. `user=root` 被忽略 → 进程实际 uid 仍是当前用户，日志有一条 WARN。
6. 用户会话不绑 `/dev/log`（系统 `/dev/log` inode 不变）。
7. **并存**：系统实例（临时 PREFIX 模拟）与用户实例同时运行，各自 `status` 只见自己的服务。
8. **日志汇入**：用户服务 stdout 出现在系统 logd 落盘文件里，行内带 `alice:` 归属；`logcat --user` 只看到自己的行，看不到系统服务与别的 uid 的行。
9. logd 未启动时起用户会话：能启动，报告已降级，兜底文件有内容；logd 起来后新日志改走直传。
10. 断连重连：kill -9 logd 再重启，用户会话不断、日志通道恢复并有"已重连"提示。
11. 限流：短时间打 10 万行，磁盘增长被限流挡住，日志里有汇总告警。
12. 策略 `enable=no` → 退出 2；`max_programs=1` 配 2 个服务 → 退出 2。
13. 陈留恢复：kill -9 用户守护后残留 socket + pidfile，再次启动能自愈。
14. 国际化：`LANG=en_US.UTF-8` / `zh_CN.UTF-8` 两种文案，ctl 与守护语言一致。
15. **身份拒绝**：以另一个 uid（`setpriv --reuid=1001`）连用户 socket → 连接立即被关，拿不到协议头，也拿不到任何 `status` 内容；同 uid 正常。
16. **allow 放行**：用户配置加 `allow_uid = 1001` 后该 uid 可 `status`；系统策略写 `allow_extra = no` 则这条 allow 失效、连接重新被拒。
17. **组放行**：`allow_group` 指向调用者的附加组时通过，指向无关组时被拒；调用者进程已退出时按拒绝处理。

回归：smoke / integration / logging / logd / autorestart / startretries / i18n 七个套件全绿，系统模式行为零变化（尤其 logd 的 socket 权限与鉴权改动要重点回归 `logcat`）。

## 12. 分阶段

| 阶段 | 内容 | 产出 |
| --- | --- | --- |
| M1 | `sv_paths` 抽象、`--user` 解析与前置校验、socket/pidfile 权限与自愈、pidfile 单实例 | 空会话能起，`status` 可用 |
| M2 | 程序目录/启用目录、`user=` 与 rlimits 忽略、`svcmanctl --user` 全套子命令 | 用户服务能起停 |
| M3 | logd 的 `SUBMIT` 流式命令 + `poll()` 多路 + uid 盖章 + 限流；用户侧直连与降级兜底；`logcat --user` 过滤 | 日志链路完整 |
| M4 | 策略层、systemd user unit、po 增量、`tests/user.sh`、README | 可交付 |

工作量：M1 半天、M2 半天、M3 一天（协议与并发是主要成本）、M4 一天。改动集中在 `main.c` / `ctl.c` / `cfg.c` / `log.c`（用户模式分支）/ `logd.c`（新增 ingest），Ring 结构本身不动。

## 13. 风险

1. **logd 成为单点**：系统 logd 挂了所有用户日志都没了。已用"内存攒一段 + 兜底文件 + 自动重连"兜住可诊断性，但不追求零丢失。
2. **socket 权限放开带来的攻击面**：从 `0600` 放到 `0666` 后，任何本地用户都能连。必须做命令级鉴权（只允许 `SUBMIT`）与每 uid 限流，且 `SUBMIT` 连接不允许发 `LOGCAT`。上线前要专门跑一遍越权尝试。
3. **日志投毒**：用户在消息里塞换行或伪造 `alice:` 前后缀，可能污染他人可读的行。落盘时对消息里的 `\n`/`\r` 转义或替换为可见字符，tag 由服务端从连接 uid + 客户端自报名字拼装，名字做字符白名单（`[A-Za-z0-9._-]`）。
4. **目录被抢占**：`~/.local/tmp` 常被别的程序共用，必须校验属主与权限，不能只看路径存在。
5. **控制面被"自己的进程"滥用**：只认 uid 能挡住别的用户，挡不住同一用户下的任意进程（你的浏览器插件也能连）。这是用户会话接受的代价，范围仅限自己的服务；若要把门开给可信脚本，用 `allow_uid` 显式列出，不要改默认。
6. **root 误用**：`sudo svcman --user` 必须在最前面拒绝，否则会在 `/root` 下建一套会话。
7. **两实例写同一文件**：用户模式所有落盘路径都在 `$HOME`，唯一的共享写目标是系统 logd 的文件，而写入者是 logd 自己，不存在双写者。
8. **降级期重复行**：logd 恢复后如果既补发缓冲又续写兜底文件，会出现重复。明确规定"兜底文件只写降级期间的行，恢复后不补发"。

## 14. 需要你确认的三点

1. socket 目录：用 `$XDG_RUNTIME_DIR`（登录自动建、注销自动清、天生 0700）优先，还是严格只用 `~/.local/tmp`？
2. 程序目录：用复数 `services/`（与系统一致），还是按你写的单数 `service/`？
3. 自启：systemd user unit（推荐），还是 `.profile` 里手动一行？
