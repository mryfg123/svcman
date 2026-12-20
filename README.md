# svcman

用 C11 + POSIX 写的轻量服务管理器：一个常驻本体（`svcman`）加一个控制客户端（`svcmanctl`），
控制面走 UNIX domain socket，服务定义放在配置目录里，自启动由 wants 目录的符号链接决定。

依赖保持最少：libc + 可选 `libevent`（事件循环）+ 可选 `inih`（INI 解析），两者都在构建时
auto 探测，探测不到就自动换成自带实现，行为一致。

## 特性

- 控制 socket 支持两种形态：`unix:///path`（文件 socket，默认 0600，可配）与 `unix_abstract:name`
  （Linux 抽象命名空间，不落盘）。
- 每个服务一个 `[program:NAME]` 片段文件；`enable/disable` 通过 `<enable_dir>/<name>.ini -> ../<name>.ini`
  符号链接实现，和 systemd 的 wants 思路一致，状态完全在文件系统里，可手工修复。
- 依赖关系 `depends_on=a,b`：加载时检测环与悬空依赖，`start` 按拓扑序递归拉起，
  `stop` 逆序停，仍被其他运行中服务引用的依赖不会停。
- `enable` 递归启用依赖；`disable` 若存在已启用的反向依赖者，先列出清单，必须输入 `y` 才执行。
- `startsecs`（默认 1）决定 fork 后稳定运行多久才算 `RUNNING`；`startretries`（默认 3）
  限制"进入 RUNNING 之前就退出"的重试次数，用完即 `FATAL`，默认 1 次尝试 + 3 次重试。
- `autorestart=yes`：服务进入 `RUNNING` 后非零退出会按 1s、2s、4s… 的指数退避自动重启
  （上限 30s，连续稳定运行 10 秒后重置）；退出码为 0 或还没进入 `RUNNING` 就退出的不重启。
- 日志按大小轮转：`logfile_maxbytes`（支持 KB/MB/GB，无后缀按字节）超限后
  `logfile` → `.1`，旧备份依次后移，最多 `logfile_backups` 个。
- 所有文件系统失败按 errno 说话：`permission denied`(3)、`read-only file system`(4)、
  `filesystem does not support symlinks`(4)，并在 enable 失败时回滚本次已建链接。
- 非 root 运行时不解析 `user=`、不设置 `minfds/minprocs`，启动时打印一次警告；
  命令行带 `--non-root` 则不打印。
- 子进程回收：`SIGCHLD` 只向自管道写一个字节唤醒事件循环，随即 `waitpid(-1, WNOHANG)`
  循环收完所有已退出的子进程，200ms 巡检再做一次兜底，任何原因退出的直接子进程都不会
  留下僵尸。Linux 上可在配置里写 `subreaper=true` 让 svcman 同时成为 child subreaper
  （`PR_SET_CHILD_SUBREAPER`，默认关闭）：服务被杀后遗留的孙进程由 svcman 收养，
  退出时同样在事件循环里回收。
- `svcmanctl pid <name>` 的 stdout 只有一行整数，失败时 stdout 为空、信息只走 stderr，
  可直接用于 `$(...)`。

## 构建

两套构建系统任选其一，共用同一份源文件。

Autotools：

```sh
autoreconf -i
./configure --prefix=/opt/svcman
make
make install
```

CMake：

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/opt/svcman
cmake --build build
cmake --install build
```

构建选项（默认均为 auto）：

| Autotools | CMake | 取值 |
|---|---|---|
| `--with-eventcore=` | `-DSVCMAN_EVENTCORE=` | `auto` / `libevent` / `poll` |
| `--with-ini=` | `-DSVCMAN_INI=` | `auto` / `inih` / `builtin` |

`auto` 的探测顺序：事件循环先看 `libevent >= 2.0.21`，INI 先看仓库内的
`third_party/inih`（版本固定），再退回系统 `ini.h`；都没有就用自写实现。
显式指定却找不到依赖时直接报错，不会静默降级。配置结束会打印一行摘要：

```
svcman: eventcore=libevent, ini=inih (bundled), prefix=/opt/svcman
```

安装后的布局：

```
$PREFIX/bin/svcman
$PREFIX/bin/svcmanctl
$PREFIX/etc/svcman/svcman.conf
$PREFIX/etc/svcman/services/<name>.ini        # 服务片段（默认目录）
$PREFIX/etc/svcman/enable-services/<name>.ini # 自启动链接（-> ../services/<name>.ini）
$PREFIX/var/run/svcman.sock
$PREFIX/var/run/svcman.pid
$PREFIX/var/log/svcman.log
$PREFIX/var/log/<name>.log
```

`make install` / `cmake --install` 会创建 `etc/svcman/{services,enable-services}`；
`var/run` 与 `var/log` 仍需事先创建（或运行 `scripts/install-demo.sh <prefix>` 生成演示环境）。

所有默认路径都由构建期的 `PREFIX` 派生（`-DCMAKE_INSTALL_PREFIX=...` 或
`./configure --prefix=...`），源码里没有写死的安装路径，只有 `/dev/null` 这类系统设备除外。

## 配置

主配置只放本体参数，`[program:...]` 可以内联（视为始终启用、不可 disable），但推荐放进片段目录：

```ini
[svcman]
sockfile=unix:///opt/svcman/var/run/svcman.sock   ; 或 unix_abstract:svcman
sockperm=0600            ; 文件 socket 权限位，八进制，默认 0600
sockgroup=svcman         ; 可选，文件 socket 属组
pidfile=/opt/svcman/var/run/svcman.pid
logfile=/opt/svcman/var/log/svcman.log
logdir=/opt/svcman/var/log
logfile_maxbytes=10MB
logfile_backups=5
program_dir=/opt/svcman/etc/svcman/services
enable_dir=/opt/svcman/etc/svcman/enable-services
minfds=1024
minprocs=200
#subreaper=true         ; Linux：收养孤儿孙进程并回收，默认关闭
```

`program_dir` 与 `enable_dir` 都接受逗号分隔的多个目录，编译期默认的目录永远排在
第一位，写的值只是往后追加，例如：

```ini
program_dir=/usr/local/etc/svcman/services,/opt/acme/etc/svcman/services
enable_dir=/usr/local/etc/svcman/enable-services,/opt/acme/etc/svcman/enable-services
```

这样系统级与业务级的服务可以分开存放，`enable` 会在第一个实际存在的目录里建链接，
`is-enabled` 只要任一目录有链接就算启用。默认目录不存在时不会被当成错误，直接跳过。

服务片段：

```ini
[program:web]
command=/usr/bin/nginx -g "daemon off;"   ; 按空白切分，支持单双引号
environment=A=1,MODE=prod                 ; fork 后 setenv，再 execve
user=www-data                             ; 仅 root 生效
depends_on=db,cache
autorestart=yes
startsecs=1
startretries=3
stopsignal=TERM
stopwaitsecs=10
listen=tcp:8080                           ; 可重复，见下
listen_timeout=10                         ; 秒，默认 10，0 表示不限时
logfile=/opt/svcman/var/log/web.log       ; 省略则用 PREFIX/var/log/<name>.log
logfile_maxbytes=10MB
logfile_backups=5
```

`logfile_maxbytes` 支持 `512`、`512B`、`4096KB`、`10MB`、`1G`。
`autorestart` 接受 `yes/no`、`true/false`、`on/off`、`1/0`，默认 `no`。
`startsecs` 取 0–3600，`startretries` 取 0–100。

### 监听就绪探测（`listen`、`listen_timeout`）

`listen` 单键可重复（最多 8 条），声明服务启动后应当进入监听状态的地址：

- `tcp:PORT`：本机任意地址上的 TCP 监听端口（1–65535）
- `udp:PORT`：本机任意地址上已绑定的 UDP 端口
- `unix:/PATH`：UNIX 流式 socket 文件（绝对路径，≤107 字节）

```ini
[program:web]
command=/usr/bin/nginx -g "daemon off;"
listen=tcp:8080
listen=tcp:8443
listen=unix:/run/web.sock
listen_timeout=10
```

- **启动前占用检查**：只要声明地址中有一个已被占用，就不拉起进程，直接把服务置入
  特殊状态 `BLOCKED`，不自动重试（`status` 的 `error=` 为
  `listen address already in use`，日志 `blocked: <name> listen address is already in use`）。
  依赖它的服务同样不会启动（`dependency <name> is blocked: ...`）。
  `BLOCKED` 之后手动 `start`（含 D-Bus `Start`）会重新探测；占用解除即可正常启动，
  仍被占用则保持 `BLOCKED`。`stop` 可把 `BLOCKED` 清回 `STOPPED`。
- **启动后就绪判定**：配置了 `listen` 的服务不再看 `startsecs`，要求所有声明地址都
  进入监听才转为 `RUNNING`（日志 `success: <name> entered RUNNING state, all
  listen addresses are ready`）。只监听了一部分不算就绪。
- **超时**：从启动起 `listen_timeout` 秒（默认 10，`0` 表示不限时）内未全部就绪，就
  对进程（及进程组）发 `SIGKILL`，按一次启动失败处理，走原有的
  `startretries` / `BACKOFF` / `FATAL` 机制重试与放弃；日志
  `timeout: <name> did not listen within N seconds, killing it (attempt a/b)`。
  重试间隔仍是 1、2、4… 封顶 30 秒的退避，次数耗尽后进入 `FATAL`。
- **探测方式**：Linux 上读 `/proc/net/tcp`、`/proc/net/tcp6`、`/proc/net/udp`、
  `/proc/net/udp6` 判断端口是否在监听/已绑定；UNIX socket 用非阻塞 `connect`
  判断（`ENOENT`、`ECONNREFUSED` 视为未监听）。残留的陈旧 socket 文件不算占用，
  也不会被删除。探测不依赖 D-Bus，任何构建都可用，也没有新增第三方依赖。

## D-Bus 控制面（可选）

D-Bus 支持默认关闭，两处开关都要打开：编译时 `--enable-dbus`（CMake 用
`-DSVCMAN_DBUS=ON`），配置里写 `dbus=true`。只开配置不开编译会在启动时报
`dbus=true but this build has no D-Bus support` 并退出 8，不会静默降级。

```ini
[svcman]
dbus=true
dbus_bus=auto            # auto|system|session；auto 先试系统总线，再试会话总线
dbus_name=               # 缺省 root 用 org.svcman，非 root 用 org.svcman.local.u<uid>
dbus_policy=own          # own|replace|fail，名字被占时怎么办
dbus_provider=auto       # auto|none|<程序名>，绑定失败时可拉起该服务接管总线
dbus_provider_wait=10
allow_uid=1000,1001      # 非 root 实例只认自己 uid，这里是额外放行
allow_group=svcman
```

接口是 `org.svcman.Manager`，对象路径 `/org/svcman/Manager`：`List`（`a(ssius)`：
名字、状态、pid、运行秒数、是否启用）、`GetPid`、`Status`、`GetFeatures`、
`Start`/`Stop`/`Restart`/`Enable`/`Disable`/`Reread`/`Update`、`Shutdown`。

`auto` 两条总线都绑不上、配置里也没有可接管的 `dbus-system`/`dbus` 服务时，进程
以退出码 8 结束。接管模式下即使是非 root 也用裸名 `org.svcman`，地址必须私有。

非 root 实例的访问控制与 socket 一致：只接受 `uid == getuid()` 的连接和调用，唯一
例外是 `allow_uid`/`allow_group` 显式放行。`sockperm=0666` 这类含组写位或其他写位
的权限会告警（root 实例直接拒绝）。

测试用例见 `tests/dbus.sh`：自写总线配置、socket 放非标准位置，用
`DBUS_SYSTEM_BUS_ADDRESS` 把 svcman 指过去，配置里显式 `allow_uid` 运行用户。

## 内置服务配置（svcmanlogd、sshd、nginx）

源码 `etc/templates/` 带三份模板，安装时由 `scripts/install-service-configs.sh` 用 sed
把占位符替换成实际路径后拷贝到 `<prefix>/etc/svcman/services/<name>.ini`。

| 模板 | 安装条件 | 默认启用 |
|---|---|---|
| `svcmanlogd.ini` | 始终安装（随 svcman 一起发行） | 是：自动建 `enable-services/svcmanlogd.ini -> ../services/svcmanlogd.ini` |
| `sshd.ini` | 检测到 `sshd` 才安装 | 否，`svcmanctl enable sshd` |
| `nginx.ini` | 检测到 `nginx` 才安装 | 否，`svcmanctl enable nginx` |

程序不存在时跳过并打印一行提示，不会装一份半截配置。占位符：

| 占位符 | 替换为 |
|---|---|
| `@BINDIR@` | 二进制目录，默认 `<prefix>/bin`，`--bindir` 可改 |
| `@SSHD@`、`@NGINX@` | 程序路径，`command -v` 检测，也可用 `--sshd`/`--nginx` 或环境变量 `SSHD`/`NGINX` 指定 |
| `@SSHD_CONF@` | `/etc/ssh/sshd_config` 存在则用它，否则 `<prefix>/etc/ssh/sshd_config` |
| `@NGINX_CONF@` | 优先取 `nginx -V` 里的 `--conf-path=`，其次 `/etc/nginx/nginx.conf`，再退到 `<prefix>/etc/nginx/nginx.conf` |
| `@PREFIX@`、`@ETCDIR@` | 安装前缀与 svcman 配置目录 `<prefix>/etc/svcman` |

三份片段都开启 `autorestart=yes`：`svcmanlogd` 的 `--main-config` 指向主配置，两个
进程据此共享同一个日志环；sshd 以前台方式运行并带 `-D -e -f`；nginx 带
`-g "daemon off;"` 且 `stopsignal=QUIT`。`svcman.conf` 里不再放内联的
`[program:svcmanlogd]` 示例——片段已由安装生成并默认启用，若你另有内联的同名程序，
需先 `svcmanctl disable svcmanlogd` 并移除默认片段，避免重名。
`DESTDIR` 打包或交叉安装时请显式传 `--sshd`/`--nginx`（或环境变量），避免按构建机来猜。

## 快捷命令

```sh
svcmanctl status                 # 全量表格
svcmanctl status web             # 单服务详情
svcmanctl start web              # 递归拉起依赖
svcmanctl stop web               # 先停自身，再停没人用的依赖
svcmanctl restart web
svcmanctl pid                    # 本体 pid
svcmanctl pid web                # 服务主进程 pid（stdout 只有整数）
svcmanctl reread                 # 只算 diff：+ / ~ / -，不动作
svcmanctl update                 # 应用 diff，新增的按 enabled 自动启动
svcmanctl reload                 # 仅刷新 enabled 状态
svcmanctl enable web             # 递归启用依赖，建 wants 链接
svcmanctl disable db             # 有反向依赖时要求输入 y
svcmanctl is-enabled db          # enabled / disabled
svcmanctl ping | shutdown
svcmanctl --json status          # 结构化输出，见下节
```

脚本里取 pid：

```sh
pid=$(svcmanctl pid web) || exit 1
kill -HUP "$pid"
```

## JSON 输出

任一命令加 `--json`，全部输出都变成 JSON，包括错误。成功写 stdout，失败写
stderr，两边的文档结构一致，退出码语义不变。

```sh
svcmanctl --json status          # 全量
svcmanctl --json status web      # 单服务
svcmanctl --json pid             # {"ok":true,"command":"pid","pid":1234}
svcmanctl --json status | jq '.programs[] | select(.state!="RUNNING") | .name'
```

`status` 的载荷：

```json
{
  "ok": true,
  "daemon": {"version":"0.1.0","pid":1234,"socket":"unix:///...","programs":4},
  "programs": [
    {
      "name": "web", "state": "RUNNING", "enabled": true,
      "pid": 4321, "uptime_seconds": 63,
      "depends_on": ["db", "cache"],
      "startsecs": 1, "startretries": 3, "start_failures": 0,
      "stopsignal": "TERM", "stopwaitsecs": 10, "autorestart": true,
      "command": "/usr/bin/web", "logfile": "/var/log/web.log",
      "error": null
    }
  ]
}
```

`status <name>` 时顶层是 `{"ok":true,"program":{...}}`，没有 `daemon` 与数组。

其他命令统一是 `{"ok":true,"command":"start","program":"web","messages":["started db (pid 1)",...]}`。
`is-enabled` 返回 `{"ok":true,"program":"db","enabled":true}`，disabled 时仍是
`"ok":true` 但退出码为 1，便于脚本同时读状态和退出码。

错误统一为：

```json
{"ok": false, "command": "pid",
 "error": {"code": 2, "message": "unknown program: nosuch"}}
```

`disable` 缺 `-y` 且存在反向依赖时，返回 `code=5` 并附带 `required_by` 数组，
不再读取 stdin，方便非交互调用。JSON 模式下 `pid <name>` 仍只输出一段 JSON，
不会破坏 `$(...)` 之外的用法；需要纯整数请不加 `--json`。

## 退出码

| 码 | 含义 |
|---|---|
| 0 | 成功 |
| 1 | 用法错误 / `is-enabled` 为 disabled |
| 2 | 配置错误、依赖环、未知服务 |
| 3 | 权限不足 |
| 4 | 文件系统不支持符号链接（含只读分区） |
| 5 | 用户未确认（未输入 y） |
| 6 | 本体未运行 |
| 7 | 服务未运行（`pid` 查询） |
| 8 | `dbus=true` 但连不上总线、也接管不了（含编译未启用 D-Bus） |

失败时 stdout 一定为空，信息全部写 stderr。

## 权限与 Android

不预判权限：enable/disable 真的去建/删链接，失败后按 errno 给提示。
Android 的 `/system`、`/vendor`、`/data/adb` 需要 root，普通应用应把 `PREFIX`
指向应用私有目录（如 `/data/data/<pkg>/files/svcman`）；只读分区会报
`read-only file system`，不支持符号链接的存储（FAT/exFAT）会报
`filesystem does not support symlinks`。抽象 socket 若被 SELinux 拦在 `bind`，
同样报 `permission denied`。

`libevent` 在 Android 上通常需要额外交叉编译，直接用
`-DSVCMAN_EVENTCORE=POLL`（或 `--with-eventcore=poll`）走自带 poll 循环即可。

## 已知边界

- 默认 `autorestart=no` 时，意外退出只标记 `FATAL` 并记日志，需要手工 `start`；
  开启后仅对"已进入 RUNNING 且非零退出"生效，`stop` 命令触发的退出不会重启。
- 重启采用指数退避（1s 起、最长 30s），连续运行满 10 秒后重置退避计数；
  启动阶段的重试同样受 `startretries` 限制，记录在 `start_failures`。
- 日志轮转后子进程仍持有旧 inode，正在写的日志会继续落在旧文件，重启该服务后归位。
- 文件 socket 权限由 `sockperm` 指定（默认 `0600`），`sockgroup` 为空时不改属组；
  设置失败（权限不足、组不存在）只向 stderr 打警告，不阻止本体启动。
- `status` 中新起进程会先显示 `STARTING`，满 `startsecs` 后才转为 `RUNNING`；
  配置了 `listen` 的服务以全部监听地址就绪为进入 `RUNNING` 的条件，超时被杀则算
  启动失败（见"监听就绪探测"）。
- 抽象命名空间 socket 仅 Linux 支持；其他平台用文件 socket。
- 本体与 `svcmanctl` 不同进程，`enable/disable` 之后通过一次 `reload` 同步运行中的本体。

## 测试

十一个脚本，参数都是 `svcman` 和 `svcmanctl` 可执行文件的绝对路径，失败即非零退出；
`logd.sh` 的参数是 `svcmanlogd` 和 `svcman`。

```sh
tests/smoke.sh        /path/svcman /path/svcmanctl   # 基本启停、递归 enable、pid 纯净
tests/autorestart.sh  /path/svcman /path/svcmanctl   # 非零退出自动重启
tests/startretries.sh /path/svcman /path/svcmanctl   # 启动失败重试与 startsecs
tests/integration.sh  /path/svcman /path/svcmanctl   # 综合，覆盖全部功能
tests/logging.sh      /path/svcman /path/svcmanctl   # 日志文件、轮转
tests/i18n.sh         /path/svcman /path/svcmanctl   # 配置文件与 LANG 的语言选择
tests/logd.sh         /path/svcmanlogd /path/svcman  # 共享日志环
tests/dbus.sh         /path/svcman /path/svcmanctl   # 可选 D-Bus 控制面
tests/builtin-services.sh /path/svcman /path/svcmanctl # 内置 sshd/nginx 片段安装
tests/listen.sh       /path/svcman /path/svcmanctl   # 监听就绪探测、BLOCKED、超时重试
tests/reap.sh         /path/svcman /path/svcmanctl   # 子进程回收、收养孤儿、无僵尸
```

`listen.sh` 用 `python3` 起被监管的监听进程，缺 `python3` 时打印 `SKIP` 并成功退出。

`dbus.sh` 自带一条私有总线（自写 `bus.conf`、socket 放非标准位置、策略里显式
`allow_uid` 运行用户），用 `DBUS_SYSTEM_BUS_ADDRESS` 指过去；没装 `dbus-daemon` 或
构建未启用 D-Bus 时打印 `SKIP` 并成功退出。

`integration.sh` 在临时目录里造一套多服务配置（inline 程序 + `web`/`db`/`cache`/`report`
片段 + 环依赖、悬空依赖、坏命令三类错误配置），逐项验证：

非 root 警告与 `--non-root` 静默、inline 程序自启、递归 `enable`（report→web→db/cache）、
`environment` 透传、socket 权限默认 0600、`sockperm`/`sockgroup` 生效、`pid`（本体/服务/未运行/未知）、`status` 字段、
`stop` 连带停机、`restart` 触发日志轮转（`.1`/`.2`）、`reread`+`update` 生效新命令、
新增/删除片段文件、环依赖与悬空依赖报错、`disable` 的 n/y 确认、inline 拒绝 disable、
只读 wants 目录下 enable 退出 3 且无残留链接、`autorestart` 重启、`startretries` 后 FATAL、
抽象命名空间 socket 切换、`--socket`/`SVCMAN_SOCK` 覆盖、`ping`/`reload`/`shutdown`
及 `/proc/net/unix` 无残留。

最近一次五种构建全部通过：

| 构建 | 后端 | ini 实现 |
|---|---|---|
| CMake | poll | inih |
| CMake | poll | builtin |
| CMake | libevent | inih |
| Autotools | poll | inih |
| Autotools | libevent | inih |
