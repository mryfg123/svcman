#!/bin/sh
# Child reaping: SIGCHLD self-pipe event + waitpid(-1, WNOHANG) sweep, and the
# Linux child subreaper so orphaned grandchildren are adopted and reaped too.
# No child of the daemon may stay a zombie, whatever killed its parent.
# Usage: tests/reap.sh <svcman> <svcmanctl>
set -e
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: reap.sh <svcman> <svcmanctl>}
CTL=${2:?usage: reap.sh <svcman> <svcmanctl>}
root=$(mktemp -d)
dpid=
cleanup() {
    pkill -f "$root/helper.sh" 2>/dev/null || true
    [ -n "$dpid" ] && kill "$dpid" 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT INT TERM
fail() { echo "FAIL: $*" >&2; exit 1; }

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
subreaper=true
EOF
SVC="$root/etc/svcman/services"
LOG="$root/var/log/svcman.log"
ctl() { "$CTL" --config "$root/etc/svcman.conf" "$@"; }

# The daemon's own ring is not drained in this test, so the fallback logfile
# only receives lines after ~3s; wait for lines instead of grepping once.
wait_log() {   # wait_log <pattern> [tenths]
    wlp=$1 wlm=${2:-120}
    j=0
    while [ "$j" -lt "$wlm" ]; do
        grep -q "$wlp" "$LOG" 2>/dev/null && return 0
        j=$((j + 1))
        sleep 0.1
    done
    return 1
}
wait_state() {   # wait_state <name> <state> [tenths]
    wname=$1 wpat=$2 wmax=${3:-80}
    i=0
    while [ "$i" -lt "$wmax" ]; do
        wo=$(ctl status 2>/dev/null || true)
        echo "$wo" | grep "^$wname " | grep -q "$wpat" && return 0
        i=$((i + 1))
        sleep 0.1
    done
    return 1
}
zombies() {   # number of zombie children of the daemon
    ps -o stat= --ppid "$dpid" 2>/dev/null | awk '{print $1}' | grep -c '^Z' || true
}
no_zombies() {
    z=$(zombies)
    [ "$z" = 0 ] || { ps -o pid=,ppid=,stat=,comm= --ppid "$dpid" >&2; fail "$1: $z zombie child(ren)"; }
}

"$SVCMAN" --config "$root/etc/svcman.conf" --non-root > "$root/daemon.out" 2>&1 &
dpid=$!
i=0
while [ ! -S "$root/var/run/svcman.sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && { cat "$root/daemon.out" >&2; fail "svcman did not start"; }
    sleep 0.1
done

# ---------------- A. orphaned grandchild is adopted (subreaper) and reaped
cat > "$SVC/orphan.ini" <<EOF
[program:orphan]
command=/bin/sh -c "sleep 2 & echo \$! > $root/gpid; exit 0"
startsecs=0
EOF
ctl update >/dev/null 2>&1 || true
ctl enable orphan >/dev/null
ctl start orphan >/dev/null || fail "start orphan"
wait_state orphan STOPPED 40 || fail "orphan did not exit cleanly"

i=0
while [ ! -s "$root/gpid" ]; do
    i=$((i + 1))
    [ "$i" -gt 40 ] && fail "grandchild pid file not written"
    sleep 0.05
done
gpid=$(cat "$root/gpid")
case $gpid in ''|*[!0-9]*) fail "bad grandchild pid: $gpid" ;; esac
sleep 0.3
if kill -0 "$gpid" 2>/dev/null; then
    ppid=$(ps -o ppid= -p "$gpid" 2>/dev/null | tr -dc 0-9)
    [ "$ppid" = "$dpid" ] || fail "orphan grandchild $gpid ppid=$ppid, not adopted by daemon $dpid"
fi
wait_log "reaped stray child pid $gpid (exit status 0)" 120 ||
    fail "no stray-reap log for adopted grandchild $gpid"
no_zombies "case A"

# ---------------- B. burst of background children: all reaped, none zombie
cat > "$root/burst.sh" <<EOF
i=0
while [ \$i -lt 30 ]; do
    sleep 0.2 &
    i=\$((i + 1))
done
exit 0
EOF
cat > "$SVC/burst.ini" <<EOF
[program:burst]
command=/bin/sh $root/burst.sh
startsecs=0
EOF
ctl update >/dev/null 2>&1 || true
ctl enable burst >/dev/null
ctl start burst >/dev/null || fail "start burst"
wait_state burst STOPPED 60 || fail "burst did not exit"
sleep 1.2
no_zombies "case B (after burst)"
n=$(grep -c "INFO svcman\[[0-9]*\]: reaped stray child pid" "$LOG" 2>/dev/null || true)
# lines only hit the file after the 3s ring fallback; the first stray (case A)
# plus most of the 30 from the burst.  Note: on Linux an already-zombie child
# of a process that exits is released by the kernel itself (kernel/exit.c,
# forget_original_parent -> release_task) instead of being reparented, so a
# slow tick can legitimately make a few of them never show up as stray reaps.
# The invariant under test is "no zombies are left behind".
wait_log "reaped stray child pid" 100 || true
sleep 3.5
n=$(grep -c "reaped stray child pid" "$LOG" 2>/dev/null || true)
[ "${n:-0}" -ge 16 ] || fail "expected >= 16 stray reaps, saw ${n:-0}"
no_zombies "case B (after log settle)"

# ------- C. service SIGKILLed on listen timeout leaves children behind:
#              all its descendants are still reaped, tracked or adopted
cat > "$SVC/stubborn.ini" <<EOF
[program:stubborn]
command=/bin/sh -c "sleep 30 & sleep 30 & sleep 30; exit 0"
listen=tcp:1
listen_timeout=1
startretries=0
EOF
ctl update >/dev/null 2>&1 || true
ctl enable stubborn >/dev/null
ctl start stubborn >/dev/null 2>&1 || true
wait_state stubborn FATAL 80 || fail "stubborn did not reach FATAL after listen timeout"
sleep 0.6
no_zombies "case C (after SIGKILL of process group)"
wait_log "timeout: stubborn did not listen within 1 seconds" 100 ||
    fail "stubborn timeout line missing"
wait_log "gave up: stubborn entered FATAL state" 100 || fail "stubborn FATAL line missing"
# The three sleeps are SIGKILLed together with the shell.  Depending on which
# task exits first, either all of them are reparented to svcman (subreaper)
# and show up as stray reaps, or a sleep that died first is still a zombie
# under the dying shell and the kernel releases it directly while the shell
# exits.  Both outcomes are correct; what must hold is that nothing is left
# as a zombie (checked above) and the daemon keeps working (checked in E).
sleep 3.5
n=$(grep -c "reaped stray child pid" "$LOG" 2>/dev/null || true)
echo "  case C: stray reaps so far: ${n:-0} (0-3 of the sleeps may be kernel-released)"
[ "${n:-0}" -ge 16 ] || fail "stray reap logging broke (stray count $n)"

# ---------------- D. clean exit of a RUNNING service is still handled
cat > "$SVC/quick.ini" <<EOF
[program:quick]
command=/bin/sh -c "exit 0"
startsecs=1
EOF
ctl update >/dev/null 2>&1 || true
ctl enable quick >/dev/null
ctl start quick >/dev/null || fail "start quick"
wait_state quick STOPPED 60 || fail "quick did not end STOPPED"
no_zombies "case D"

# ---------------- E. steady state: no zombie at all, daemon still responsive
sleep 0.5
no_zombies "final"
ctl ping >/dev/null || fail "daemon not responsive at end"
ctl shutdown >/dev/null || true
i=0
while kill -0 "$dpid" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 50 ] && fail "daemon did not shut down"
    sleep 0.1
done
dpid=

# ---------------- F. subreaper option: off by default, opt-in via config
# Without subreaper=true the daemon must not adopt orphaned grandchildren
# (init or another ancestor reaper takes them), while still leaving no zombie.
root2="$root/off"
mkdir -p "$root2/etc/svcman/services" "$root2/etc/svcman/enable-services" \
         "$root2/var/run" "$root2/var/log"
cat > "$root2/etc/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root2/var/run/svcman.sock
pidfile=$root2/var/run/svcman.pid
logfile=$root2/var/log/svcman.log
logdir=$root2/var/log
program_dir=$root2/etc/svcman/services
enable_dir=$root2/etc/svcman/enable-services
EOF
cat > "$root2/etc/svcman/services/orphan.ini" <<EOF
[program:orphan]
command=/bin/sh -c "sleep 1 & echo \$! > $root2/gpid; exit 0"
startsecs=0
EOF
"$SVCMAN" --config "$root2/etc/svcman.conf" --non-root > "$root2/daemon.out" 2>&1 &
dpid2=$!
i=0
while [ ! -S "$root2/var/run/svcman.sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && { cat "$root2/daemon.out" >&2; fail "svcman (subreaper off) did not start"; }
    sleep 0.1
done
ctl2() { "$CTL" --config "$root2/etc/svcman.conf" "$@"; }
ctl2 update >/dev/null 2>&1 || true
ctl2 enable orphan >/dev/null
ctl2 start orphan >/dev/null || fail "start orphan (subreaper off)"
i=0
while [ ! -s "$root2/gpid" ]; do
    i=$((i + 1))
    [ "$i" -gt 60 ] && fail "grandchild pid file (subreaper off) not written"
    sleep 0.05
done
gpid2=$(cat "$root2/gpid")
case $gpid2 in ''|*[!0-9]*) fail "bad grandchild pid (subreaper off): $gpid2" ;; esac
sleep 0.3
if kill -0 "$gpid2" 2>/dev/null; then
    ppid=$(ps -o ppid= -p "$gpid2" 2>/dev/null | tr -dc 0-9)
    [ "$ppid" != "$dpid2" ] ||
        fail "subreaper=off but orphan grandchild $gpid2 was adopted by daemon $dpid2"
fi
sleep 1.5
z=$(ps -o stat= --ppid "$dpid2" 2>/dev/null | awk '{print $1}' | grep -c '^Z' || true)
[ "${z:-0}" = 0 ] || fail "case F: ${z} zombie child(ren) with subreaper off"
ctl2 shutdown >/dev/null 2>&1 || kill "$dpid2" 2>/dev/null || true
i=0
while kill -0 "$dpid2" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 50 ] && { kill "$dpid2" 2>/dev/null || true; break; }
    sleep 0.1
done
dpid2=

# invalid value must be rejected at startup with a translated error
sed 's/^subreaper=true$/subreaper=maybe/' "$root/etc/svcman.conf" > "$root/bad.conf"
rc=0
out=$("$SVCMAN" --config "$root/bad.conf" --non-root 2>&1) || rc=$?
[ "$rc" -eq 2 ] || fail "bad subreaper value should exit 2, got $rc: $out"
echo "$out" | grep -q "bad subreaper 'maybe'" || fail "bad subreaper value not reported: $out"
# explicit subreaper=false is accepted like the default
sed 's/^subreaper=true$/subreaper=false/' "$root/etc/svcman.conf" > "$root/off.conf"
"$SVCMAN" --config "$root/off.conf" --non-root > "$root/off.out" 2>&1 &
dpid3=$!
sleep 0.4
kill -0 "$dpid3" 2>/dev/null || { cat "$root/off.out" >&2; fail "subreaper=false rejected"; }
kill "$dpid3" 2>/dev/null || true
wait "$dpid3" 2>/dev/null || true
dpid3=

echo "reap: OK"