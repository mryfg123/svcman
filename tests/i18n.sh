#!/bin/sh
# Internationalisation: catalogue lookup, language selection, and the fact
# that the human-facing output really is Chinese by default.
#
#   tests/i18n.sh ./build/svcman ./build/svcmanctl
set -e
SVCMAN=${1:?usage: i18n.sh <svcman> <svcmanctl>}
CTL=${2:?usage: i18n.sh <svcman> <svcmanctl>}
LOGD=$(dirname "$SVCMAN")/svcmanlogd
[ -x "$LOGD" ] || { echo "i18n: $LOGD not found" >&2; exit 1; }

# The suite speaks Chinese; individual cases override LANG to prove priority.
LANG=zh_CN.UTF-8
export LANG

root=$(mktemp -d)
dpid=
trap '[ -n "$dpid" ] && kill "$dpid" 2>/dev/null; pkill -f "svcmanlogd --config $root" 2>/dev/null || true; rm -rf "$root"' EXIT INT TERM

mkdir -p "$root/etc/svcman/services" "$root/var/log" "$root/var/run"

fail() { echo "FAIL: $*" >&2; exit 1; }

cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile=$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
log_socket=$root/var/run/logd.sock
program_dir=$root/etc/svcman/services
enable_dir=$root/etc/svcman
EOF

cat > "$root/etc/svcmanlogd.conf" <<EOF
[logd]
socket = unix://$root/var/run/logd.sock
listen = none
EOF

cat > "$root/etc/svcman/services/zh.ini" <<'EOF'
[program:zh]
command=/bin/sh -c 'echo 启动完成; sleep 300'
stopsignal=TERM
EOF
cp "$root/etc/svcman/services/zh.ini" "$root/etc/svcman/zh.ini"

ctl() { "$CTL" --config "$root/etc/svcman.conf" "$@"; }

# ------------------------------------------------- A. default is Chinese
rc=0
out=$(LANG=C "$SVCMAN" --config "$root/no-such-dir/svcman.conf" 2>&1) || rc=$?
[ "$rc" -eq 2 ] || fail "missing config should exit 2, got $rc: $out"
echo "$out" | grep -q "错误" || fail "default language is not Chinese: $out"
echo "$out" | grep -q "文件或目录不存在" || fail "errno hint not translated: $out"

out=$(LANG=C "$SVCMAN" --help 2>&1 || true)
echo "$out" | grep -q "用法" || fail "--help not translated: $out"
echo "$out" | grep -q "转入后台运行" || fail "flag description not translated"

out=$(LANG=C "$CTL" --help 2>&1 || true)
echo "$out" | grep -q "可用命令\|命令：" || fail "ctl usage not translated: $out"

# ------------------------------------------------------- B. English switch
out=$(LANG=en_US.UTF-8 "$SVCMAN" --config /nonexistent 2>&1 || true)
echo "$out" | grep -q "no such file or directory" || fail "LANG=en_US.UTF-8 ignored: $out"
out=$(LANG=en_US.UTF-8 "$CTL" --help 2>&1 || true)
echo "$out" | grep -q "^usage: svcmanctl" || fail "ctl usage not English: $out"

# ------------------------------- C. priority: configuration, then LANG
out=$(LANG=zh_CN.UTF-8 ctl ping 2>&1 || true)
echo "$out" | grep -q "守护进程未运行" || fail "LANG=zh_CN not Chinese: $out"

out=$(LANG=C.UTF-8 ctl ping 2>&1 || true)
echo "$out" | grep -q "守护进程未运行" || fail "LANG=C.UTF-8 should fall back to Chinese: $out"

# LANG says English, the file says Chinese: the file wins.
sed -i 's|^\[svcman\]|[svcman]\nlang=zh_CN|' "$root/etc/svcman.conf"
out=$(LANG=en_US.UTF-8 ctl ping 2>&1 || true)
echo "$out" | grep -q "守护进程未运行" || fail "config lang=zh_CN lost to LANG: $out"

# ... and the other way round.
sed -i 's|^lang=zh_CN$|lang=en|' "$root/etc/svcman.conf"
out=$(LANG=zh_CN.UTF-8 ctl ping 2>&1 || true)
echo "$out" | grep -q "daemon not running" || fail "config lang=en did not override LANG: $out"

# auto puts LANG back in charge.
sed -i 's|^lang=en$|lang=auto|' "$root/etc/svcman.conf"
out=$(LANG=zh_CN.UTF-8 ctl ping 2>&1 || true)
echo "$out" | grep -q "守护进程未运行" || fail "lang=auto ignored LANG=zh_CN: $out"
sed -i '/^lang=auto$/d' "$root/etc/svcman.conf"

# ------------------------------- D. daemon messages and status in Chinese
LANG=zh_CN.UTF-8 "$SVCMAN" --config "$root/etc/svcman.conf" --non-root \
    >"$root/daemon.out" 2>&1 &
dpid=$!
for i in 1 2 3 4 5 6 7 8 9 10; do ctl ping >/dev/null 2>&1 && break; sleep 0.5; done
ctl enable zh >/dev/null 2>&1 || fail "enable failed"
ctl start zh >/dev/null 2>&1 || fail "start failed"
for i in 1 2 3 4 5 6 7 8 9 10; do
    ctl status | grep -q "运行中" && break
    sleep 0.5
done

out=$(ctl status)
echo "$out" | grep -q "状态" || fail "status header not translated: $out"
echo "$out" | grep -q "运行中" || fail "state not translated: $out"

out=$(ctl start nosuch 2>&1 || true)
echo "$out" | grep -q "未知服务" || fail "unknown-program message: $out"

out=$(ctl stop zh >/dev/null 2>&1 && ctl stop zh 2>&1 || true)
echo "$out" | grep -q "已经停止\|已停止" || fail "already-stopped message: $out"

# ------------------------------------------------ E. the log daemon too
cat > "$root/etc/svcman/services/logd.ini" <<EOF
[program:logd]
command=$LOGD --config $root/etc/svcmanlogd.conf --main-config $root/etc/svcman.conf --non-root
autostart=false
autorestart=true
stopsignal=TERM
EOF
cp "$root/etc/svcman/services/logd.ini" "$root/etc/svcman/logd.ini"
ctl reread >/dev/null && ctl update >/dev/null
ctl enable logd >/dev/null 2>&1 || true
ctl start logd >/dev/null || fail "start logd"
for i in 1 2 3 4 5 6 7 8 9 10; do
    ctl logcat -d -n 1 >/dev/null 2>&1 && break
    sleep 0.5
done

out=$(ctl logd-status)
echo "$out" | grep -q "监听" || fail "logd status not translated: $out"

# -------------------------------------- F. log lines and logcat in Chinese
ctl start zh >/dev/null 2>&1 || true
sleep 1
out=$(ctl logcat -d -n 30)
echo "$out" | grep -qE "^[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2},[0-9]{3} (INFO|WARN|ERRO|CRIT|DEBG) " ||
    fail "log line is not in supervisord format: $out"
echo "$out" | grep -q "控制接口" || fail "daemon note not translated: $out"
echo "$out" | grep -q "启动完成" || fail "captured line missing from logcat: $out"
echo "$out" | grep -q "已启动" || fail "daemon note not translated in logcat: $out"

kill "$dpid" 2>/dev/null || true
wait "$dpid" 2>/dev/null || true
dpid=

echo "i18n: OK"
