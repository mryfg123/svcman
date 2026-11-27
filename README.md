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
$PREFIX/etc/svcman.conf
$PREFIX/etc/svcman.d/<name>.ini          # 服务片段
$PREFIX/etc/svcman.d/wants/<name>.ini    # 自启动链接（-> ../<name>.ini）
$PREFIX/var/run/svcman.sock
$PREFIX/var/run/svcman.pid
$PREFIX/var/log/svcman.log
$PREFIX/var/log/<name>.log
```

`var/run`、`var/log`、`svcman.d/wants` 需要事先创建（或运行 `scripts/install-demo.sh <prefix>` 生成演示环境）。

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
program_dir=/opt/svcman/etc/svcman.d
enable_dir=/opt/svcman/etc/svcman.d/wants
minfds=1024
minprocs=200
```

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
logfile=/opt/svcman/var/log/web.log       ; 省略则用 PREFIX/var/log/<name>.log
logfile_maxbytes=10MB
logfile_backups=5
```

`logfile_maxbytes` 支持 `512`、`512B`、`4096KB`、`10MB`、`1G`。
`autorestart` 接受 `yes/no`、`true/false`、`on/off`、`1/0`，默认 `no`。
`startsecs` 取 0–3600，`startretries` 取 0–100。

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
```

脚本里取 pid：

```sh
pid=$(svcmanctl pid web) || exit 1
kill -HUP "$pid"
```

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
- `status` 中新起进程会先显示 `STARTING`，满 `startsecs` 后才转为 `RUNNING`。
- 抽象命名空间 socket 仅 Linux 支持；其他平台用文件 socket。
- 本体与 `svcmanctl` 不同进程，`enable/disable` 之后通过一次 `reload` 同步运行中的本体。

## 测试

四个脚本，参数都是 `svcman` 和 `svcmanctl` 可执行文件的绝对路径，失败即非零退出：

```sh
tests/smoke.sh        /path/svcman /path/svcmanctl   # 基本启停、递归 enable、pid 纯净
tests/autorestart.sh  /path/svcman /path/svcmanctl   # 非零退出自动重启
tests/startretries.sh /path/svcman /path/svcmanctl   # 启动失败重试与 startsecs
tests/integration.sh  /path/svcman /path/svcmanctl   # 综合，覆盖全部功能
```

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
