#!/bin/sh
# Comprehensive test of svcman: all commands, dependency handling, enable/disable,
# log rotation, reread/update, config errors, permissions, autorestart,
# startretries, abstract sockets and shutdown cleanup.
#
#   tests/integration.sh ./build/svcman ./build/svcmanctl
set -e
# These suites assert English wording, so pin LANG. Language selection is
# configuration first, then LANG; the Chinese path is covered by tests/i18n.sh.
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: integration.sh <svcman> <svcmanctl>}
CTL=${2:?usage: integration.sh <svcman> <svcmanctl>}
root=$(mktemp -d)
dpid=
trap '[ -n "$dpid" ] && kill "$dpid" 2>/dev/null || true; rm -rf "$root"' EXIT INT TERM

fail() { echo "FAIL: $*" >&2; exit 1; }
ctl() { "$CTL" --config "$root/etc/svcman.conf" "$@"; }
conf() { echo "$root/etc/svcman.conf"; }

dirs() {
    mkdir -p "$root/etc/svcman/services" "$root/etc/svcman/enable-services" "$root/var/run" "$root/var/log"
}

write_conf() {
    sock=$1
    cat > "$(conf)" <<EOF
[svcman]
sockfile=$sock
pidfile=$root/var/run/svcman.pid
# daemon fallback log: receives lines only while svcmanlogd is unreachable
logfile=$root/var/log/svcman.log
logdir=$root/var/log
program_dir=$root/etc/svcman/services
enable_dir=$root/etc/svcman/enable-services
minfds=4096
minprocs=512

[program:inline_demo]
command=/bin/sleep 300
stopsignal=TERM
stopwaitsecs=2
EOF
}

write_programs() {
    cat > "$root/etc/svcman/services/db.ini" <<'EOF'
[program:db]
command=/bin/sleep 300
environment=DB_ENV=1
stopsignal=INT
stopwaitsecs=2
EOF

    cat > "$root/etc/svcman/services/cache.ini" <<'EOF'
[program:cache]
command=/bin/sleep 300
environment=CACHE_MODE=redis
stopsignal=TERM
stopwaitsecs=1
EOF

    cat > "$root/etc/svcman/services/web.ini" <<'EOF'
[program:web]
command=/bin/sh -c "echo web-start ENV=$APP_ENV FLAG=$FLAG; sleep 300"
depends_on=db,cache
environment=APP_ENV=prod,FLAG=1
user=nobody
stopsignal=TERM
stopwaitsecs=2
autorestart=no
startsecs=1
startretries=3
# no logfile: program output always goes through the supervisor's pipe
EOF

    cat > "$root/etc/svcman/services/report.ini" <<'EOF'
[program:report]
command=/bin/sleep 300
depends_on=web
stopsignal=TERM
stopwaitsecs=2
EOF

    cat > "$root/etc/svcman/services/flappy.ini" <<'EOF'
[program:flappy]
command=/bin/sh -c "sleep 2; exit 5"
autorestart=yes
startsecs=1
startretries=1
stopsignal=TERM
stopwaitsecs=2
EOF

    cat > "$root/etc/svcman/services/dying.ini" <<'EOF'
[program:dying]
command=/bin/sh -c "exit 7"
startsecs=1
startretries=1
stopsignal=TERM
stopwaitsecs=2
EOF
}

# No log daemon runs in this test, so the supervisor mirrors to the file once
# it notices nobody drains the ring.
settle() { sleep 4; }

wait_state() {
    name=$1
    state=$2
    n=0
    while [ "$n" -lt 80 ]; do
        ctl status 2>/dev/null | grep -qE "^$name +$state" && return 0
        n=$((n + 1))
        sleep 0.25
    done
    ctl status >&2 || true
    return 1
}

wait_pid_change() {
    name=$1
    old=$2
    n=0
    while [ "$n" -lt 60 ]; do
        cur=$(ctl pid "$name" 2>/dev/null || true)
        [ -n "$cur" ] && [ "$cur" != "$old" ] && { echo "$cur"; return 0; }
        n=$((n + 1))
        sleep 0.25
    done
    return 1
}

dirs
write_conf "unix://$root/var/run/svcman.sock"
write_programs

# ---------------------------------------------------------------- A. startup
"$SVCMAN" --config "$(conf)" >"$root/daemon.out" 2>&1 &
dpid=$!
sleep 2
grep -q "warning: non-root" "$root/daemon.out" ||
    fail "non-root warning missing: $(cat "$root/daemon.out")"
grep -q "ignored" "$root/daemon.out" || fail "rlimit/user warning text missing"
wait_state inline_demo RUNNING || fail "inline program not autostarted"
mode=$(stat -c %a "$root/var/run/svcman.sock" 2>/dev/null || echo "?")
[ "$mode" = "600" ] || fail "default socket mode should be 600, got $mode"
ctl status | grep -qE "^web +STOPPED" || fail "web should not be enabled yet"

# ------------------------------------------------------- B. recursive enable
out=$(ctl enable report) || fail "enable report: $?"
echo "$out" | grep -q "db" || fail "recursive enable missed db: $out"
[ -L "$root/etc/svcman/enable-services/db.ini" ] || fail "db link missing"
[ -L "$root/etc/svcman/enable-services/web.ini" ] || fail "web link missing"
[ -L "$root/etc/svcman/enable-services/report.ini" ] || fail "report link missing"

ctl start report | grep -q "spawned: 'web'" || fail "start report did not start web"
wait_state web RUNNING || fail "web not RUNNING"
wait_state report RUNNING || fail "report not RUNNING"
settle
grep -q "ENV=prod FLAG=1" "$root/var/log/svcman.log" || fail "environment not passed"

# --------------------------------------------------------------- C. pid / misc
pid=$(ctl pid) || fail "daemon pid"
case "$pid" in ''|*[!0-9]*) fail "daemon pid not numeric: $pid";; esac
wpid=$(ctl pid web) || fail "web pid"
case "$wpid" in ''|*[!0-9]*) fail "web pid not numeric: $wpid";; esac
out=$(ctl pid dying 2>/dev/null || true)
[ -z "$out" ] || fail "pid of stopped service must be empty"
if ctl pid dying >/dev/null 2>&1; then
    fail "pid dying should exit non-zero"
fi
ctl ping | grep -q pong || fail "ping"
ctl status web | grep -q "startretries=3" || fail "status detail missing keys"

# ------------------------------------------------------ D. dependency stopping
ctl stop report | grep -q "stopped: report" || fail "stop report"
wait_state web STOPPED || fail "web should stop with report"
wait_state db STOPPED || fail "db should stop (nobody else needs it)"
wait_state cache STOPPED || fail "cache should stop"
ctl start report >/dev/null || fail "start report again"
wait_state report RUNNING || fail "report restart"

# ------------------------------------------------- E. capture through pipes
for i in 1 2 3 4 5 6 7 8; do ctl restart web >/dev/null || fail "restart web #$i"; done
settle
grep -q "web-start" "$root/var/log/svcman.log" || fail "program output not captured"

# ------------------------------------------------------- F. reread / update
sed -i 's/web-start/web-v2/' "$root/etc/svcman/services/web.ini"
ctl reread | grep -qE "~ web" || fail "reread should report ~ web"
ctl update | grep -q "spawned: 'web'" || fail "update did not restart changed web"
sleep 1
settle
grep -q "web-v2" "$root/var/log/svcman.log" || fail "new command not used"

cat > "$root/etc/svcman/services/newprog.ini" <<'EOF'
[program:newprog]
command=/bin/sleep 60
stopsignal=TERM
stopwaitsecs=1
EOF
ctl reread | grep -q "+ newprog (disabled)" || fail "reread new program"
ctl enable newprog | grep -q newprog || fail "enable newprog"
ctl update | grep -q "spawned: 'newprog'" || fail "update did not start newprog"
wait_state newprog RUNNING || fail "newprog not running"
rm -f "$root/etc/svcman/services/newprog.ini"
ctl update | grep -q "applied 1 change" || fail "update did not remove newprog"
if ctl status | grep -qE "^newprog +"; then
    fail "newprog still listed"
fi

# removing an entry compacts the program array by moving the last one into the
# hole; the moved entry's argv[]/deps[] point inside the struct and must stay
# valid after later additions reuse the vacated slot
cat > "$root/etc/svcman/services/aa_xdel.ini" <<'EOF'
[program:aa_xdel]
command=/bin/sleep 60
stopsignal=TERM
stopwaitsecs=1
EOF
cat > "$root/etc/svcman/services/zz_xdep.ini" <<'EOF'
[program:zz_xdep]
command=/bin/sleep 60
depends_on=db
stopsignal=TERM
stopwaitsecs=1
EOF
cat > "$root/etc/svcman/services/zz_xmove.ini" <<'EOF'
[program:zz_xmove]
command=/bin/sleep 60
depends_on=zz_xdep
stopsignal=TERM
stopwaitsecs=1
EOF
ctl update >/dev/null || fail "update zz programs"
ctl enable zz_xdep >/dev/null || fail "enable zz_xdep"
ctl enable zz_xmove >/dev/null || fail "enable zz_xmove"
ctl update >/dev/null || fail "update enable zz"
ctl start zz_xmove >/dev/null || fail "start zz_xmove"
wait_state zz_xmove RUNNING || fail "zz_xmove not running"
rm -f "$root/etc/svcman/services/aa_xdel.ini"
ctl update >/dev/null || fail "update after removing aa_xdel"
cat > "$root/etc/svcman/services/aa_new.ini" <<'EOF'
[program:aa_new]
command=/bin/sleep 60
stopsignal=TERM
stopwaitsecs=1
EOF
ctl update >/dev/null || fail "update after adding aa_new"
ctl stop zz_xmove >/dev/null || fail "stop zz_xmove"
ctl status zz_xmove | grep -q "depends_on=zz_xdep" || fail "zz_xmove lost its deps after array compaction"
ctl start zz_xmove >/dev/null || fail "start zz_xmove after array compaction"
wait_state zz_xmove RUNNING || fail "zz_xmove not running after compaction"
ctl stop zz_xmove >/dev/null || true
ctl stop zz_xdep >/dev/null || true
ctl disable aa_new >/dev/null 2>&1 <<'EOF' || true
y
EOF
rm -f "$root/etc/svcman/services/aa_new.ini" "$root/etc/svcman/services/zz_xdep.ini" \
      "$root/etc/svcman/services/zz_xmove.ini"
ctl update >/dev/null || fail "update cleanup zz"

# --------------------------------------------- F2. program_dir is appended
mkdir -p "$root/etc/extra"
cat > "$root/etc/extra/side.ini" <<'EOF'
[program:side]
command=/bin/sleep 60
EOF
sed -i "s|^program_dir=.*|program_dir=$root/etc/svcman/services,$root/etc/extra|" \
    "$root/etc/svcman.conf"
ctl reread | grep -q "+ side (disabled)" || fail "extra program_dir ignored"
rm -f "$root/etc/extra/side.ini"
sed -i "s|^program_dir=.*|program_dir=$root/etc/svcman/services|" \
    "$root/etc/svcman.conf"
ctl reread >/dev/null || fail "reread after dropping extra dir"

# --------------------------------------------------------- G. broken configs
cat > "$root/etc/svcman/services/cyc_a.ini" <<'EOF'
[program:cyc_a]
command=/bin/sleep 60
depends_on=cyc_b
EOF
cat > "$root/etc/svcman/services/cyc_b.ini" <<'EOF'
[program:cyc_b]
command=/bin/sleep 60
depends_on=cyc_a
EOF
if ctl reread >"$root/err.txt" 2>&1; then
    fail "cycle should fail reread"
fi
grep -q "dependency cycle" "$root/err.txt" || fail "cycle message: $(cat "$root/err.txt")"
rm -f "$root/etc/svcman/services/cyc_a.ini" "$root/etc/svcman/services/cyc_b.ini"

cat > "$root/etc/svcman/services/broken.ini" <<'EOF'
[program:broken]
stopsignal=TERM
EOF
if ctl reread >"$root/err.txt" 2>&1; then
    fail "missing command should fail"
fi
grep -q "missing command" "$root/err.txt" || fail "missing command message"
rm -f "$root/etc/svcman/services/broken.ini"

cat > "$root/etc/svcman/services/dangling.ini" <<'EOF'
[program:dangling]
command=/bin/sleep 60
depends_on=nosuch
EOF
if ctl reread >"$root/err.txt" 2>&1; then
    fail "dangling dependency should fail"
fi
grep -q "unknown program" "$root/err.txt" || fail "dangling message"
rm -f "$root/etc/svcman/services/dangling.ini"

# invalid sockperm must be rejected at config load, not silently ignored
sed -i "s|^sockfile=.*|&\nsockperm=0999|" "$root/etc/svcman.conf"
if "$SVCMAN" --config "$(conf)" >"$root/err.txt" 2>&1; then
    fail "bad sockperm accepted by daemon"
fi
grep -q "bad sockperm" "$root/err.txt" || fail "bad sockperm message: $(cat "$root/err.txt")"
sed -i "s|^sockperm=.*|sockperm=0600|" "$root/etc/svcman.conf"

# ------------------------------------------------------ H. disable semantics
if printf 'n\n' | ctl disable db >/dev/null 2>&1; then
    fail "disable db without y must fail"
fi
[ -L "$root/etc/svcman/enable-services/db.ini" ] || fail "db link removed without confirmation"
printf 'y\n' | ctl disable db >/dev/null 2>&1 || fail "disable db with y"
[ -e "$root/etc/svcman/enable-services/db.ini" ] && fail "db link still present"

if ctl is-enabled db >/dev/null 2>&1; then
    fail "db should be disabled"
fi
ctl is-enabled db | grep -q disabled || fail "is-enabled text"
ctl enable db >/dev/null || fail "enable db again"
ctl is-enabled db | grep -q enabled || fail "db should be enabled again"

if ctl disable inline_demo >/dev/null 2>&1; then
    fail "inline program must not be disableable"
fi
ctl status inline_demo | grep -q "enabled=yes" || fail "inline lost enabled state"

# --------------------------------------------------------- I. permissions
chmod 555 "$root/etc/svcman/enable-services"
set +e
out=$(ctl enable flappy 2>"$root/perm.err")
rc=$?
set -e
[ "$rc" -eq 3 ] || fail "enable on read-only wants should exit 3, got $rc"
[ -z "$out" ] || fail "stdout must be empty on permission error"
grep -q "permission denied" "$root/perm.err" || fail "permission message: $(cat "$root/perm.err")"
[ -e "$root/etc/svcman/enable-services/flappy.ini" ] && fail "partial link left behind"
chmod 755 "$root/etc/svcman/enable-services"

# ------------------------------------------------------------- J. restart policy
ctl enable flappy >/dev/null || fail "enable flappy"
ctl enable dying >/dev/null || fail "enable dying"
ctl start flappy >/dev/null || fail "start flappy"
ctl start dying >/dev/null 2>&1 || true
for i in 1 2 3 4 5 6 7 8 9 10; do
    ctl status | grep -qE "^dying +FATAL" && break
    sleep 1
done
ctl status | grep -qE "^dying +FATAL" || fail "dying should be FATAL"
ctl status dying | grep -q "start_failures=2" || fail "dying attempts != 2"

p1=
for i in 1 2 3 4 5; do
    p1=$(ctl pid flappy 2>/dev/null) && [ -n "$p1" ] && break
    sleep 1
done
[ -n "$p1" ] || fail "flappy not started"
p2=$(wait_pid_change flappy "$p1") || fail "flappy was not restarted"
[ "$p1" != "$p2" ] || fail "flappy pid unchanged"
settle
grep -q "spawned: 'flappy'" "$root/var/log/svcman.log" || fail "no flappy restart log"

# ---------------------------------------------------- K. abstract socket switch
ctl shutdown >/dev/null || fail "shutdown"
wait_state_stop=0
while ps -p "$dpid" >/dev/null 2>&1; do
    sleep 0.2
    wait_state_stop=$((wait_state_stop + 1))
    [ "$wait_state_stop" -lt 30 ] || fail "daemon did not exit"
done
dpid=
if [ -e "$root/var/run/svcman.sock" ]; then
    fail "socket file left behind"
fi
if [ -e "$root/var/run/svcman.pid" ]; then
    fail "pidfile left behind"
fi

# --------------------------------------- K2. custom socket perm and group
sed -i "s|^sockfile=.*|&\nsockperm=0660\nsockgroup=$(id -gn)|" "$root/etc/svcman.conf"
"$SVCMAN" --config "$(conf)" --non-root >"$root/daemon3.out" 2>&1 &
dpid=$!
sleep 2
grep -q "warning" "$root/daemon3.out" &&
    fail "socket perm/group raised a warning: $(cat "$root/daemon3.out")"
mode=$(stat -c %a "$root/var/run/svcman.sock" 2>/dev/null || echo "?")
[ "$mode" = "660" ] || fail "sockperm=0660 not applied, got $mode"
gid=$(stat -c %g "$root/var/run/svcman.sock")
[ "$gid" = "$(id -g)" ] || fail "sockgroup not applied (gid $gid)"
ctl pid | grep -qE '^[0-9]+$' || fail "socket unusable after chmod/chgrp"

# ------------------------------------------------------------ K3. json mode
pip() { python3 -c "$1"; }
ctl status --json |
    pip 'import json,sys; d=json.load(sys.stdin); assert d["ok"] is True; assert any(p["name"]=="web" for p in d["programs"]); assert d["daemon"]["pid"]>0' ||
    fail "status --json invalid"
ctl status web --json |
    pip 'import json,sys; d=json.load(sys.stdin); p=d["program"]; assert p["state"]=="RUNNING"; assert set(p["depends_on"])=={"db","cache"}; assert isinstance(p["pid"],int)' ||
    fail "status web --json invalid"
ctl pid web --json |
    pip 'import json,sys; d=json.load(sys.stdin); assert d["ok"] and d["program"]=="web" and d["pid"]>1' ||
    fail "pid --json invalid"
ctl start web --json |
    pip 'import json,sys; d=json.load(sys.stdin); assert d["ok"] and d["command"]=="start"; assert isinstance(d["messages"],list)' ||
    fail "start --json invalid"
ctl pid nosuch --json 2>&1 |
    pip 'import json,sys; d=json.load(sys.stdin); assert d["ok"] is False; assert d["error"]["code"]==2; assert "nosuch" in d["error"]["message"]' ||
    fail "pid error --json invalid"
"$CTL" --socket unix:///nonexistent-sock status --json 2>&1 |
    pip 'import json,sys; d=json.load(sys.stdin); assert d["ok"] is False and d["error"]["code"]==6' ||
    fail "connect error --json invalid"
ctl is-enabled db --json |
    pip 'import json,sys; d=json.load(sys.stdin); assert d["enabled"] is True' ||
    fail "is-enabled --json invalid"

ctl shutdown >/dev/null || fail "shutdown after perm test"
n=0
while ps -p "$dpid" >/dev/null 2>&1; do
    sleep 0.2
    n=$((n + 1))
    [ "$n" -lt 30 ] || fail "daemon did not exit after perm test"
done
dpid=

write_conf "unix_abstract:svcman-int-$$"
"$SVCMAN" --config "$(conf)" --non-root >"$root/daemon2.out" 2>&1 &
dpid=$!
sleep 2
if grep -q "warning" "$root/daemon2.out"; then
    fail "--non-root still printed a warning"
fi
wait_state web RUNNING || fail "autostart of enabled web failed on abstract socket"
ctl pid | grep -qE '^[0-9]+$' || fail "pid over abstract socket"
"$CTL" --socket "unix_abstract:svcman-int-$$" status | grep -qE "^web +RUNNING" ||
    fail "--socket override broken"
SVCMAN_SOCK="unix_abstract:svcman-int-$$" "$CTL" status | grep -qE "^web +" ||
    fail "SVCMAN_SOCK override broken"
ctl status report | grep -q "depends_on=web" || fail "status over abstract socket"

# ---------------------------------------------------------------- L. shutdown
ctl ping >/dev/null || fail "ping abstract"
ctl reload >/dev/null || fail "reload"
ctl shutdown >/dev/null || fail "shutdown abstract"
n=0
while ps -p "$dpid" >/dev/null 2>&1; do
    sleep 0.2
    n=$((n + 1))
    [ "$n" -lt 30 ] || fail "daemon did not exit (abstract)"
done
dpid=
if grep -q "svcman-int-$$" /proc/net/unix 2>/dev/null; then
    fail "abstract socket still bound after shutdown"
fi
echo "integration: OK"
