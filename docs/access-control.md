# 控制面访问控制（非 root 实例）

状态：草案，只做规划，不写代码。
适用范围：**所有 euid != 0 的 svcman 实例**，包括 `svcman --non-root` 起的主守护、`svcman --user` 起的用户会话，以及测试用的非 root 实例。root 实例不受本文约束（按系统总线策略 / 文件权限判定）。

一句话规则：**非 root 实例只接受调用者 uid == 服务端 `getuid()` 的连接，唯一例外是配置文件里显式写出的 `allow`。**

## 1. 为什么不是"只有 --user 才校验"

`--non-root` 和 `--user` 是两件不同的事：

- `--user` 是"用户会话"，决定路径（`~/.local/*`）与日志归属。
- `--non-root` 只是"不用 root 跑"，路径仍可能是 `PREFIX/etc/svcman/*`，例如开发机、容器里、CI 里，或者装在自己 prefix 下的个人部署。

两种情况的共同点是**进程不能证明自己是系统管理员**。此时如果 socket 是 `0666` 又没人校验 uid，同机任何用户都能起停你的服务、读你的状态、`shutdown` 掉你的守护。所以校验按 **euid** 判断，与 `--user` 无关——`--non-root` 的主守护同样必须校验。

## 2. Socket 侧

### 2.1 连接校验

`on_conn()`（`src/main.c:45`）现在是直接读命令，没有任何身份判断。改动点在这一处，且必须在读第一行之前：

```
accept() → getsockopt(SOL_SOCKET, SO_PEERCRED) → (pid, uid, gid)
  uid == getuid()            → 继续
  uid ∈ allow_uid            → 继续
  gid ∈ allow_group（含附加组）→ 继续
  否则                        → close(fd)，不写协议头，不回复任何字节
```

`SO_PEERCRED` 的 gid 只是主 gid；`allow_group` 要命中附加组，得用拿到的 pid 读 `/proc/<pid>/status` 的 `Groups:` 行。pid 已退出的按拒绝处理（拿不到组就别放行）。这一步存在极小的 pid 复用窗口，所以**组放行只适合人工运维，脚本请用 `allow_uid`**。

拒绝时不回复任何东西，理由和 `svcmanctl --user` 连不上时的表现一致：不给探测者区分"不存在"与"无权限"的机会。日志按连接记一次 WARN，并做限流（首次立即记，之后每 60 秒汇总一条 `已拒绝 N 个非授权连接`），否则一个扫描脚本能把日志刷满。

### 2.2 配置

```ini
[svcman]
sockperm=0600                ; 默认值；推荐保持
#sockgroup=svcman
allow_uid=1001               ; 可重复；额外放行的 uid
#allow_group=devops          ; 可重复；放行的组（需查 /proc 补附加组）
```

- 不写 `allow_*` 时，非 root 实例**只认自己**，这是硬默认，不提供"留空等于全放行"的语义。
- `allow_uid=0` 技术上允许但不建议：root 本就能绕过一切，写上去只会让审计误以为存在边界。
- 启动时若 allow 非空，打一条 INFO 汇总：`控制面已放行 N 个额外 uid / M 个组`，让"门开多大"在日志里有记录。
- root 实例忽略 `allow_*`（避免一份配置在两种模式下行为不同），但会在启动时提示"allow 条目在 root 模式下不生效"，免得有人以为自己限住了什么。

## 3. Socket 权限位：宽松即警告

权限位在非 root 实例里**不再是安全边界**，只是第一道粗筛；真正的判定是 2.1 的 uid 校验。但如果配置写了 `0666`，说明作者的意图是"谁都连得上"，这与校验模型冲突，必须在启动时明确提示。

| `sockperm` | root 实例 | 非 root 实例 |
| --- | --- | --- |
| `0600`（默认）/ `0400` | 正常 | 正常 |
| `0660`（配 `sockgroup`） | 正常 | **WARN**：组成员会被 uid 校验挡住，除非 `allow_group` 写了同名组 |
| `0662` / `0602` | WARN | WARN（其他用户可写是无意义的，照样被拒） |
| `0666` | **ERRO**：等于把控制面交给所有本地用户 | **WARN**：仍然靠 uid 校验兜住，但配置意图与模型冲突 |
| `0677` / `0777` | ERRO | WARN |

判定条件用位运算，不硬编码等于 0666：**`perm & 0022` 非零（组或其他用户有写位）就警告**，`0666` 是其中最典型的一种。

两条警告文案（走 po）：

- root：`svcman: 警告：socket 权限 0666 允许任何本地用户控制本守护，建议 0600`
- 非 root：`svcman: 警告：socket 权限 0666 过宽，实际访问仍由调用者 uid 校验决定（只放行 uid=%d 与 allow 列表）`

第三条联动检查：配了 `sockgroup=X` 但 `allow_group` 里没有 X，且实例非 root → 警告 `组成员将被拒绝，若需放行请把 X 加入 allow_group`。这是最容易出现的配置矛盾：以为 chgrp 就能共享，结果全被挡。

警告只打一次（启动时），不按连接重复。

## 4. D-Bus 侧（与 socket 同一规则）

`dbus=true` 时这条规则同样成立，判定点换成每次方法调用：

- 非 root 实例：`GetConnectionUnixUser(sender) == getuid()` 才放行，否则回 `org.svcman.Error.NotAuthorized`，不进任何处理逻辑。
- allow 列表与 socket 共用同一份配置（`allow_uid` / `allow_group`），不设两套。
- 总线按"先系统、后会话"的顺序自己试，名字恒为 `org.svcman.local.<uid>`（非 root 不抢裸 `org.svcman`）；两条都绑不上且没有可接管的 `dbus-system`/`dbus` 服务时**退出码 8**，而不是降级继续跑。
- 例外只有一种：**接管模式**（svcman 自己拉起总线守护，§8.2）。此时非 root 也可以用裸 `org.svcman`，前提是地址为本实例独占（`$XDG_RUNTIME_DIR` / `~/.local/tmp` 下、0700、socket 收成 0600）；地址指向共享系统总线 socket 时拒绝接管。详见 `docs/dbus.md` §8.2。
- D-Bus 的 `allow_group` 同样要 `/proc/<pid>/status` 补组：先 `GetConnectionUnixProcessID` 取 pid。

细节见 `docs/dbus.md` §2 与 §6。

## 5. 与用户会话的关系（本轮不改）

`docs/user-session.md` 里对控制 socket 的要求与本文一致（只认 `getuid()`，allow 例外，`allow_extra` 由系统策略层否决）。用户会话的其他部分本轮不动，本文不引入新路径或新文件。

## 6. 实现落点（只列位置，不写代码）

| 位置 | 改动 |
| --- | --- |
| `include/svcman.h` | `cfg` 增加 `allow_uids[]` / `allow_groups[]` 与计数；新增 `sv_peer_allowed(int fd)` 声明 |
| `src/cfg.c` | 解析可重复的 `allow_uid` / `allow_group`（现有 `add_dirs` 那种重复键累积写法可复用） |
| `src/util.c` 或新 `src/peercred.c` | `SO_PEERCRED` 读取 + `/proc/<pid>/status` 组解析 + 判定 |
| `src/main.c` | `on_conn()` 最前面插一次判定；启动时做 sockperm 警告与 allow 汇总 |
| `src/ctl.c` | 无需改（判定在连接入口，命令处理不重复校验） |
| `src/ev_poll.c` / `src/ev_libevent.c` | 无需改（accept 后交回 `on_conn`） |
| `po/*` | 新增约 6 条：非授权拒绝（含汇总）、0666 两条、组不匹配一条、allow 汇总一条 |

## 7. 测试

加入 `tests/access.sh`（可在任意非 root 环境下跑）：

1. 非 root 实例 + `sockperm=0600`：同 uid `status` 正常。
2. `setpriv --reuid=1001` 连 socket → 连接立即关闭，读不到任何字节（用 `read()` 返回 0 断言，不是超时）。
3. 加 `allow_uid=1001` → 该 uid 可 `status`；删掉立刻恢复拒绝。
4. `allow_group` 命中附加组通过、无关组被拒；调用者进程已退出（用一条立刻退出的进程抢先连接）按拒绝。
5. `sockperm=0666` 非 root → 启动有一条 WARN，且行为不变（仍只放行自己）。
6. `sockperm=0666` root（仅在有 root 的环境跑，否则 skip）→ ERRO 一条。
7. `sockperm=0660` + `sockgroup=smgr` 但 allow 为空 → 组用户被拒 + 联动 WARN 一条。
8. 拒绝日志限流：连打 100 次非授权连接，日志里只有 1 条首发 + 1 条汇总，不是 100 条。
9. `dbus=true` 非 root：另一个 uid 调 `List()` → `NotAuthorized`；`allow_uid` 后通过。

回归：七个既有套件全绿，root 实例行为零变化（`allow_*` 在 root 下被忽略，只在日志里提示一句）。

## 8. 风险

1. **`/proc` 依赖**：`allow_group` 读 `/proc/<pid>/status` 在 hidepid 挂载或受限容器里可能失败，失败即拒绝。用 `allow_uid` 可以完全绕开这个问题。
2. **pid 复用**：组判定的 TOCTOU 窗口无法彻底消除，因此不把组放行作为自动化通道。
3. **误配放开**：`allow_uid=0` 或 `0666` 都可能被误当成"图省事"的写法。前者靠文档劝阻，后者靠启动警告拦一道。
4. **拒绝日志刷屏**：必须限流，否则扫描脚本能撑爆日志目录（现有"日志不轮转"策略下尤其危险）。
5. **root 实例语义漂移**：`allow_*` 在 root 下被忽略，要提示，否则运维会以为配置生效了。
