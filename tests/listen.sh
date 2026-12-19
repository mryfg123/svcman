#!/bin/sh
# listen= readiness probes: TCP, UDP, UNIX socket, the BLOCKED state when an
# address is already taken, and the timeout kill/retry path.
# Usage: tests/listen.sh <svcman> <svcmanctl>
set -e
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: listen.sh <svcman> <svcmanctl>}
CTL=${2:?usage: listen.sh <svcman> <svcmanctl>}
command -v python3 >/dev/null 2>&1 || { echo "SKIP: python3 missing"; exit 0; }
root=$(mktemp -d)
dpid=
owners=
cleanup() {
    for p in $owners; do kill "$p" 2>/dev/null || true; done
    [ -n "$dpid" ] && kill "$dpid" 2>/dev/null || true
    pkill -f "$root/helper.py" 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT INT TERM
fail() { echo "FAIL: $*" >&2; exit 1; }

cat > "$root/helper.py" <<'PY'
import os, socket, sys, time
mode = sys.argv[1]
def tcp(p):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('0.0.0.0', p)); s.listen(16); return s
def udp(p):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('0.0.0.0', p)); return s
def unx(path):
    try: os.unlink(path)
    except OSError: pass
    s = socket.socket(socket.AF_UNIX)
    s.bind(path); s.listen(16); return s
K = []
if mode == 'tcp': K.append(tcp(int(sys.argv[2])))
elif mode == 'udp': K.append(udp(int(sys.argv[2])))
elif mode == 'unix': K.append(unx(sys.argv[2]))
elif mode == 'all':
    K.append(tcp(int(sys.argv[2]))); K.append(udp(int(sys.argv[3]))); K.append(unx(sys.argv[4]))
elif mode == 'stale':
    s = socket.socket(socket.AF_UNIX); s.bind(sys.argv[2]); s.close(); sys.exit(0)
time.sleep(600)
PY
PYBIN=$(command -v python3)

freeport() {
    "$PYBIN" -c 'import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()'
}

mkdir -p "$root/etc/svcman/services" "$root/etc/svcman/enable-services" \
         "$root/var/run" "$root/var/log"
cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
logdir=$root/var/log
program_dir=$root/etc/svcman/services
enable_dir=$root/etc/svcman/enable-services
EOF
SVC="$root/etc/svcman/services"
EN="$root/etc/svcman/enable-services"
LOG="$root/var/log/svcman.log"
ctl() { "$CTL" --config "$root/etc/svcman.conf" "$@"; }

# put an external listener in place to occupy an address
occupy() {   # occupy <helper args...>; sets $owner
    "$PYBIN" "$root/helper.py" "$@" >/dev/null 2>&1 &
    owner=$!
    owners="$owners $owner"
}

# The daemon only copies its ring to the fallback logfile after ~3s without a
# log daemon draining it, so poll the file instead of grepping once.
wait_log() {   # wait_log <pattern> [tenths]
    wlp=$1 wlm=${2:-80}
    j=0
    while [ "$j" -lt "$wlm" ]; do
        grep -q "$wlp" "$LOG" 2>/dev/null && return 0
        j=$((j + 1))
        sleep 0.1
    done
    fail "log line not found: $wlp"
}

wait_state() {   # wait_state <name> <state> [tenths]
    wname=$1 wpat=$2 wmax=${3:-60}
    i=0
    while [ "$i" -lt "$wmax" ]; do
        wout=$(ctl status 2>/dev/null || true)
        echo "$wout" | grep "^$wname " | grep -q "$wpat" && return 0
        i=$((i + 1))
        sleep 0.1
    done
    fail "timed out waiting for $wname to be $wpat; last status: $wout"
}

"$SVCMAN" --config "$root/etc/svcman.conf" --non-root > "$root/daemon.out" 2>&1 &
dpid=$!
i=0
while [ ! -S "$root/var/run/svcman.sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && { cat "$root/daemon.out" >&2; fail "svcman did not start"; }
    sleep 0.1
done

# ---------------------------------------------------------------- A. TCP ready
P1=$(freeport)
cat > "$SVC/t_ok.ini" <<EOF
[program:t_ok]
command=$PYBIN $root/helper.py tcp $P1
listen=tcp:$P1
listen_timeout=5
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_ok >/dev/null
ctl start t_ok >/dev/null || fail "start t_ok"
wait_state t_ok RUNNING 40
wait_log "success: t_ok entered RUNNING state, all listen addresses are ready"

# ------------------------------------------------------- B. TCP taken -> BLOCKED
P2=$(freeport)
occupy tcp "$P2"
sleep 0.4
cat > "$SVC/t_busy.ini" <<EOF
[program:t_busy]
command=$PYBIN $root/helper.py tcp $P2
listen=tcp:$P2
listen_timeout=5
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_busy >/dev/null
out=$(ctl start t_busy 2>&1 || true)
case $out in *"listen address already in use"*) ;; *) fail "start t_busy should report the busy address: $out" ;; esac
wait_state t_busy BLOCKED 20
wait_log "blocked: t_busy listen address is already in use"
ctl status --json 2>/dev/null | grep -q '"state":"BLOCKED"' || fail "json lacks BLOCKED"
# nothing was spawned for it
grep -q "spawned: 't_busy'" "$LOG" && fail "t_busy was spawned despite BLOCKED"
# free the address, a manual start must succeed
kill "$owner" 2>/dev/null || true
sleep 0.4
ctl start t_busy >/dev/null || fail "start t_busy after freeing the port"
wait_state t_busy RUNNING 40

# ----------------------------------------------- C. never listens -> kill/retry
P3=$(freeport)
cat > "$SVC/t_timeout.ini" <<EOF
[program:t_timeout]
command=/bin/sleep 60
listen=tcp:$P3
listen_timeout=1
startretries=1
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_timeout >/dev/null
ctl start t_timeout >/dev/null || fail "start t_timeout"
wait_state t_timeout FATAL 80
wait_log "timeout: t_timeout did not listen within 1 seconds, killing it (attempt 1/2)"
wait_log "gave up: t_timeout entered FATAL state"
out=$(ctl status t_timeout)
case $out in *"start_failures=2"*) ;; *) fail "start_failures should be 2: $out" ;; esac
case $out in *"did not listen within 1 seconds (attempt 2/2)"*) ;; *) fail "error text wrong: $out" ;; esac
[ -z "$(ctl pid t_timeout 2>/dev/null || true)" ] || fail "t_timeout still has a pid"

# -------------------------- C2. a second start while STARTING must not force RUNNING
P3B=$(freeport)
cat > "$SVC/t_dup.ini" <<EOF
[program:t_dup]
command=/bin/sleep 60
listen=tcp:$P3B
listen_timeout=3
startretries=0
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_dup >/dev/null
ctl start t_dup >/dev/null || fail "start t_dup"
sleep 1.2
ctl start t_dup >/dev/null 2>&1 || true
wait_state t_dup STARTING 10 || fail "repeat start forced t_dup out of STARTING"
wait_state t_dup FATAL 80 || fail "t_dup should be killed by listen_timeout"
grep -q "success: t_dup" "$LOG" && fail "t_dup must not log success without listening"

# ------------------------------------------------------------ D. UNIX socket ready
US=$root/var/run/t.sock
cat > "$SVC/t_unix.ini" <<EOF
[program:t_unix]
command=$PYBIN $root/helper.py unix $US
listen=unix:$US
listen_timeout=5
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_unix >/dev/null
ctl start t_unix >/dev/null || fail "start t_unix"
wait_state t_unix RUNNING 40

# ------------------------------------------- E. stale unix socket is not "taken"
ST=$root/var/run/stale.sock
"$PYBIN" "$root/helper.py" stale "$ST"
[ -S "$ST" ] || fail "stale socket file was not created"
cat > "$SVC/t_stale.ini" <<EOF
[program:t_stale]
command=$PYBIN $root/helper.py unix $ST
listen=unix:$ST
listen_timeout=5
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_stale >/dev/null
ctl start t_stale >/dev/null || fail "start t_stale on a stale socket"
wait_state t_stale RUNNING 40

# ------------------------------------------------------------------ F. UDP ready
P4=$(freeport)
cat > "$SVC/t_udp.ini" <<EOF
[program:t_udp]
command=$PYBIN $root/helper.py udp $P4
listen=udp:$P4
listen_timeout=5
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_udp >/dev/null
ctl start t_udp >/dev/null || fail "start t_udp"
wait_state t_udp RUNNING 40

# ------------------------------------------------------------- G. UDP taken
P5=$(freeport)
occupy udp "$P5"
sleep 0.4
cat > "$SVC/t_udpbusy.ini" <<EOF
[program:t_udpbusy]
command=$PYBIN $root/helper.py udp $P5
listen=udp:$P5
listen_timeout=5
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_udpbusy >/dev/null
ctl start t_udpbusy >/dev/null 2>&1 || true
wait_state t_udpbusy BLOCKED 20

# ------------------------------------------------- H. several addresses: all must be up
P6=$(freeport)
P7=$(freeport)
MS=$root/var/run/multi.sock
cat > "$SVC/t_multi.ini" <<EOF
[program:t_multi]
command=$PYBIN $root/helper.py all $P6 $P7 $MS
listen=tcp:$P6
listen=udp:$P7
listen=unix:$MS
listen_timeout=5
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_multi >/dev/null
ctl start t_multi >/dev/null || fail "start t_multi"
wait_state t_multi RUNNING 40

# only one of two declared addresses is served: must time out, not count as ready
P8=$(freeport)
P9=$(freeport)
cat > "$SVC/t_partial.ini" <<EOF
[program:t_partial]
command=$PYBIN $root/helper.py tcp $P8
listen=tcp:$P8
listen=udp:$P9
listen_timeout=1
startretries=0
EOF
ctl update >/dev/null 2>&1 || true
ctl enable t_partial >/dev/null
ctl start t_partial >/dev/null || fail "start t_partial"
wait_state t_partial FATAL 60
wait_log "timeout: t_partial did not listen within 1 seconds"

# ------------------------------------------------------------ I. bad config
mkdir -p "$root/badcfg"
cat > "$root/badcfg/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root/var/run/bad.sock
pidfile=$root/var/run/bad.pid
logfile=$root/var/log/bad.log
logdir=$root/var/log
program_dir=$root/badcfg/services
enable_dir=$root/badcfg/enable-services
EOF
mkdir -p "$root/badcfg/services" "$root/badcfg/enable-services"
cat > "$root/badcfg/services/bad.ini" <<EOF
[program:bad]
command=/bin/sleep 5
listen=tcp:abc
EOF
set +e
out=$("$SVCMAN" --config "$root/badcfg/svcman.conf" --non-root 2>&1); rc=$?
set -e
[ "$rc" -eq 2 ] || fail "bad listen should exit 2, got $rc: $out"
case $out in *"bad listen"*) ;; *) fail "wrong bad-listen message: $out" ;; esac

# overlong / too many entries are rejected as well
{ printf '[program:bad2]\ncommand=/bin/sleep 5\n'
  for i in 1 2 3 4 5 6 7 8 9; do printf 'listen=tcp:%d\n' "$((30000 + i))"; done; } > "$root/badcfg/services/bad2.ini"
rm "$root/badcfg/services/bad.ini"
set +e
out=$("$SVCMAN" --config "$root/badcfg/svcman.conf" --non-root 2>&1); rc=$?
set -e
[ "$rc" -eq 2 ] || fail "too many listen entries should be rc 2, got $rc: $out"
case $out in *"too many listen entries"*) ;; *) fail "wrong too-many message: $out" ;; esac

echo "listen: OK"