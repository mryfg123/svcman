#!/bin/sh
# Log subsystem: pipe capture -> shared ring -> svcmanlogd -> disk, plus
# "svcmanctl logcat" filtering. Needs svcmanlogd next to svcman.
#
#   tests/logging.sh ./build/svcman ./build/svcmanctl
set -e
# These suites assert English wording, so pin LANG. Language selection is
# configuration first, then LANG; the Chinese path is covered by tests/i18n.sh.
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: logging.sh <svcman> <svcmanctl>}
CTL=${2:?usage: logging.sh <svcman> <svcmanctl>}
LOGD=$(dirname "$SVCMAN")/svcmanlogd
[ -x "$LOGD" ] || { echo "logging: $LOGD not found" >&2; exit 1; }

root=$(mktemp -d)
dpid=
# The compiled-in default program_dir is always searched too, and since the
# built-in snippets are installed there, a default svcmanlogd.ini would
# collide with the inline [program:svcmanlogd] this test needs for its private
# log socket. Move it aside while the test runs and put it back afterwards.
defsvc=$(cd "$(dirname "$SVCMAN")/../etc/svcman/services" 2>/dev/null && pwd || true)
defen=$(cd "$(dirname "$SVCMAN")/../etc/svcman/enable-services" 2>/dev/null && pwd || true)
setaside=
cleanup() {
    [ -n "$dpid" ] && kill "$dpid" 2>/dev/null || true
    pkill -f "svcmanlogd --config $root" 2>/dev/null || true
    for f in $setaside; do
        mv "$f.off" "${f%.off}" 2>/dev/null || true
    done
    rm -rf "$root"
}
trap cleanup EXIT INT TERM
for f in "$defsvc/svcmanlogd.ini" "$defen/svcmanlogd.ini"; do
    if [ -n "$defsvc" ] && [ -e "$f" ] && [ ! -L "$f" ]; then
        mv "$f" "$f.off" && setaside="$setaside $f"
    elif [ -n "$defsvc" ] && [ -L "$f" ]; then
        mv "$f" "$f.off" && setaside="$setaside $f"
    fi
done

fail() { echo "FAIL: $*" >&2; exit 1; }
ctl() { "$CTL" --config "$root/etc/svcman.conf" "$@"; }
logs() { ctl logcat "$@"; }

mkdir -p "$root/etc/svcman/services" "$root/etc/svcman/enable-services" \
         "$root/var/run" "$root/var/log"

cat > "$root/etc/svcmanlogd.conf" <<EOF
[logd]
socket = unix://$root/var/run/svcmanlogd.sock
listen = $root/devlog
takeover = auto

[disk]
dir = $root/var/log/logs
file = all.log
maxbytes = 2k
backups = 2
max_open_files = 8

[route:web]
file = web.log
maxbytes = 0

[route:*]
file = other.log
EOF

cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile = unix://$root/var/run/svcman.sock
pidfile = $root/var/run/svcman.pid
logfile = $root/var/log/svcman.log
log_socket = unix://$root/var/run/svcmanlogd.sock
program_dir = $root/etc/svcman/services
enable_dir = $root/etc/svcman/enable-services

[program:svcmanlogd]
command = $LOGD --config $root/etc/svcmanlogd.conf --main-config $root/etc/svcman.conf --non-root
autorestart = yes
startsecs = 1

[program:web]
command = /bin/sh -c 'echo web-out-1; echo web-err-1 >&2; sleep 300'
autorestart = yes
startsecs = 1
EOF

# before the daemon: a stale segment must not confuse either side
"$SVCMAN" --config "$root/etc/svcman.conf" --non-root >"$root/daemon.out" 2>&1 &
dpid=$!
sleep 3

# ------------------------------------------------------------- A. capture
logs -d | grep -q "web-out-1" || fail "stdout not captured"
logs -d | grep -q "web-err-1" || fail "stderr not captured"
logs -d | grep -q "^.*web\[" || fail "tag is not the program name"
logs -d | grep -q "svcmanlogd\[" || fail "log daemon messages missing"
logs -d -b web | grep -q "web-out-1" || fail "-b exact"
logs -d -b 'we*' | grep -q "web-out-1" || fail "-b glob"
if logs -d -b web | grep -q "svcman 0"; then fail "-b leaks other tags"; fi
logs -d -n 2 -b web | grep -q "web-err-1" || fail "-n"
[ "$(logs -d -n 1 -b web | wc -l)" -eq 1 ] || fail "-n must limit to N lines"
logs -d -b web --json | grep -q '"tag":"web"' || fail "--json"

# ------------------------------------------------------- B. time filtering
now=$(date "+%Y-%m-%dT%H:%M:%S")
logs -d | tail -1 | grep -q . || fail "ring empty before -t"
from=$(date -d "-1 min" "+%Y-%m-%dT%H:%M:%S" 2>/dev/null || date -v-1M "+%Y-%m-%dT%H:%M:%S")
logs -d -t "$from" | grep -q . || fail "-t absolute from"
logs -d -t -1h | grep -q . || fail "-t relative"
logs -d -t "1970-01-01T00:00:00,1970-01-02T00:00:00" | grep -q . && fail "-t excluded range"
logs -d -t "2099-01-01T00:00:00" | grep -q . && fail "-t future range"

# --------------------------------------------------------- C. syslog input
python3 - "$root/devlog" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.sendto(b'<14>apptag: from syslog', sys.argv[1])
s.sendto(b'<11>notag here', sys.argv[1])
s.close()
PY
sleep 0.5
logs -d -b apptag | grep -q "from syslog" || fail "syslog dgram lost"
logs -d -b syslog | grep -q "notag here" || fail "untagged syslog lost"
logs -d -b apptag --json | grep -q '"source":"syslog"' || fail "syslog source tag"

# ----------------------------------------------------------- D. disk output
sleep 0.5
[ -s "$root/var/log/logs/web.log" ] || fail "route web.log missing"
[ -s "$root/var/log/logs/other.log" ] || fail "catch-all log missing"
logs -d -b svcmanlogd | grep -q "listening on" || fail "no listen message"

# rotation of the catch-all file
i=0
while [ $i -lt 40 ]; do
    python3 - "$root/devlog" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.sendto(b'<14>bulk: ' + b'x' * 120, sys.argv[1])
s.close()
PY
    i=$((i + 1))
done
sleep 0.8
[ -f "$root/var/log/logs/other.log.1" ] || fail "no rotation on the catch-all route"
[ -f "$root/var/log/logs/other.log.2" ] || fail "backup .2 missing"

# ------------------------------------------------------- E. survivor of loss
kill -9 "$(ctl pid svcmanlogd)" 2>/dev/null || fail "no logd pid"
sleep 3
ctl status svcmanlogd | grep -q "RUNNING" || fail "logd was not restarted"
sleep 1
logs -d | grep -q "web-out-1" || fail "ring unusable after logd restart"
ctl status web | grep -q RUNNING || fail "supervision disturbed by logd restart"

# --------------------------------------------------- F. burst does not block
cat > "$root/etc/svcman/services/noisy.ini" <<'EOF'
[program:noisy]
command=/bin/sh -c 'echo burst-start; yes "0123456789012345678901234567890123456789" | head -c 400000; echo burst-end; sleep 300'
autorestart=yes
startsecs=1
EOF
ctl enable noisy >/dev/null || fail "enable noisy"
ctl update >/dev/null || fail "update noisy"
ctl start noisy >/dev/null || fail "start noisy"
sleep 3
ctl ping | grep -q pong || fail "daemon unresponsive after burst"
ctl pid noisy | grep -qE '^[0-9]+$' || fail "noisy not running"
logs -d -b noisy | grep -q "burst-start" || fail "burst head lost"
logs -d -b noisy | grep -q "burst-end" || fail "burst tail lost, pipe not drained"

# ------------------------------------------------------ G. legacy logfile key
cat > "$root/etc/svcman/services/legacy.ini" <<EOF
[program:legacy]
command=/bin/sh -c 'echo legacy-out; sleep 300'
logfile=$root/var/log/legacy.log
logfile_maxbytes=1MB
EOF
ctl enable legacy >/dev/null || fail "enable legacy"
ctl update >/dev/null || fail "update legacy"
ctl start legacy >/dev/null || fail "start legacy"
sleep 1.5
[ -f "$root/var/log/legacy.log" ] && fail "legacy logfile was created"
logs -d -b legacy | grep -q "legacy-out" || fail "legacy output not captured"
logs -d | grep -q "legacy: logfile ignored" || fail "no warning about logfile"

# ------------------------------------------------------ H. logd absent cases
ctl shutdown >/dev/null 2>&1 || true
sleep 2

# a stalled consumer must not stall the supervisor either
"$SVCMAN" --config "$root/etc/svcman.conf" --non-root >"$root/daemon2.out" 2>&1 &
dpid=$!
sleep 2
ctl status web | grep -q RUNNING || fail "web not running after restart"
logdpid=$(ctl pid svcmanlogd)
kill -STOP "$logdpid" || fail "cannot stop logd"
ctl stop web >/dev/null || fail "daemon blocked by a stalled consumer"
sleep 4
ctl status web | grep -q "log_state=degraded" || fail "stalled consumer not detected"
ctl start web >/dev/null || fail "start while degraded"
sleep 1
grep -q "spawned: 'web'" "$root/var/log/svcman.log" || fail "fallback file not used while degraded"
kill -CONT "$logdpid" || fail "cannot resume logd"
sleep 2
ctl status web | grep -q "log_state=direct" || fail "state did not recover"
echo "logging: OK"
