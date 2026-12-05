#!/bin/sh
# svcmanlogd on its own: /dev/log takeover decisions, route level filters,
# and the off/none switch. Uses a private dgram path, never the real /dev/log.
#
#   tests/logd.sh ./build/svcmanlogd ./build/svcman
set -e
: "${LANG:=en_US.UTF-8}"
export LANG
LOGD=${1:?usage: logd.sh <svcmanlogd> <svcman>}
SVCMAN=${2:?usage: logd.sh <svcmanlogd> <svcman>}

root=$(mktemp -d)
pid=
trap '[ -n "$pid" ] && kill "$pid" 2>/dev/null || true; rm -rf "$root"' EXIT INT TERM
mkdir -p "$root/etc" "$root/var/log/logs" "$root/var/run"

fail() { echo "FAIL: $*" >&2; exit 1; }

cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile=$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
log_socket=$root/var/run/logd.sock
program_dir=$root/etc/serv
enable_dir=$root/etc/serv
EOF

mkconf() {
cat > "$root/etc/logd.conf" <<EOF
[logd]
socket = unix://$root/var/run/logd.sock
listen = $1
takeover = $2
[disk]
dir = $root/var/log/logs
file = all.log
[route:cron]
file = cron.log
level = warning
[route:app.*]
file = app.log
EOF
}

dgram() {
    python3 - "$root/devlog" "$1" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.sendto(sys.argv[2].encode(), sys.argv[1])
s.close()
PY
}

# A stale socket file is not proof of life: connect instead.
wait_sock() {
    i=0
    while [ $i -lt 40 ]; do
        python3 - "$root/var/run/logd.sock" <<'PY' && return 0
import socket, sys
try:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(0.2)
    s.connect(sys.argv[1])
    s.close()
except OSError:
    sys.exit(1)
PY
        sleep 0.1; i=$((i + 1))
    done
    return 1
}

stop() { [ -n "$pid" ] && kill "$pid" 2>/dev/null || true; pid=; sleep 0.3; }

# --------------------------------------------- A. listen=none disables capture
mkconf none auto
"$LOGD" --config "$root/etc/logd.conf" --main-config "$root/etc/svcman.conf" \
    --non-root >"$root/a.out" 2>&1 &
pid=$!
wait_sock || fail "control socket never appeared (A)"
[ -e "$root/devlog" ] && fail "listen=none still created the dgram socket"
stop

# ------------------------------------------------ B. level filter on a route
cat > "$root/etc/logd.conf" <<EOF
[logd]
socket = unix://$root/var/run/logd.sock
listen = $root/devlog
takeover = auto
[disk]
dir = $root/var/log/logs
file = all.log
[route:cron]
file = cron.log
level = warning
EOF
"$LOGD" --config "$root/etc/logd.conf" --main-config "$root/etc/svcman.conf" \
    --non-root >"$root/b.out" 2>&1 &
pid=$!
wait_sock || fail "control socket never appeared (B)"
sleep 0.3
dgram '<14>Dec  5 08:00:00 host sshd[1]: info line'
dgram '<11>Dec  5 08:00:01 host cron[9]: error line'
sleep 0.5
[ -f "$root/var/log/logs/cron.log" ] || fail "cron.log not created"
grep -q "error line" "$root/var/log/logs/cron.log" || fail "route level dropped a warning"
grep -q "info line" "$root/var/log/logs/cron.log" && fail "route level let an info line through"
grep -q "info line" "$root/var/log/logs/all.log" || fail "catch-all missed an unlabelled line"
stop

# ------------------------------------------- C. takeover=off leaves /dev/log alone
python3 - "$root/devlog" <<'PY' &
import socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.bind(sys.argv[1])
time.sleep(6)
s.close()
PY
holder=$!
sleep 0.5
"$LOGD" --config "$root/etc/logd.conf" --main-config "$root/etc/svcman.conf" \
    --non-root >"$root/c.out" 2>&1 &
pid=$!
wait_sock || fail "logd died when the dgram path was taken (C)"
sleep 0.5
grep -q "held by another syslog daemon" "$root/var/log/logs/all.log" ||
    fail "no warning about the busy path"
kill "$pid" 2>/dev/null || true; pid=
kill "$holder" 2>/dev/null || true
wait "$holder" 2>/dev/null || true

# ---------------------------------------- D. a leftover socket of ours is reused
rm -f "$root/devlog"
mkconf "$root/devlog" auto
python3 -c "
import socket,sys
s=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM); s.bind('$root/devlog'); s.close()
"
"$LOGD" --config "$root/etc/logd.conf" --main-config "$root/etc/svcman.conf" \
    --non-root >"$root/d.out" 2>&1 &
pid=$!
wait_sock || fail "logd refused a stale socket it owns (D)"
sleep 0.4
dgram '<13>Dec  5 08:00:02 host app.web[3]: hello'
sleep 0.5
grep -q "hello" "$root/var/log/logs/app.log" || fail "glob route did not match app.web"
stop

# ------------------------------------------ E. no supervisor: still self-contained
[ -f "$root/var/log/logs/all.log" ] || fail "catch-all file missing at the end"
echo "logd: OK"
