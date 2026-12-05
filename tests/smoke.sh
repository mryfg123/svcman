#!/bin/sh
# Smoke test for svcman.  Usage:
#   tests/smoke.sh ./build/svcman ./build/svcmanctl
set -e
# These suites assert English wording, so pin LANG. Language selection is
# configuration first, then LANG; the Chinese path is covered by tests/i18n.sh.
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: smoke.sh <svcman> <svcmanctl>}
CTL=${2:?usage: smoke.sh <svcman> <svcmanctl>}
root=$(mktemp -d)
trap 'kill "$dpid" 2>/dev/null || true; rm -rf "$root"' EXIT INT TERM

mkdir -p "$root/etc/svcman/services" "$root/etc/svcman/enable-services" "$root/var/run" "$root/var/log"
cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
logdir=$root/var/log
program_dir=$root/etc/svcman/services
enable_dir=$root/etc/svcman/enable-services
EOF
printf '[program:db]\ncommand=/bin/sleep 120\nstopsignal=INT\nstopwaitsecs=3\n' > "$root/etc/svcman/services/db.ini"
printf '[program:web]\ncommand=/bin/sleep 120\ndepends_on=db\nstopsignal=TERM\nstopwaitsecs=3\n' > "$root/etc/svcman/services/web.ini"

C="--config $root/etc/svcman.conf"
fail() { echo "FAIL: $*" >&2; exit 1; }

"$SVCMAN" $C --non-root >"$root/daemon.out" 2>&1 &
dpid=$!
sleep 2.5

"$CTL" $C enable web | grep -q web || fail "enable web"
[ -L "$root/etc/svcman/enable-services/web.ini" ] || fail "web link missing"
[ -L "$root/etc/svcman/enable-services/db.ini" ] || fail "recursive db link missing"

"$CTL" $C start web >/dev/null
sleep 2.5
"$CTL" $C status | grep -q "web .*RUNNING" || fail "web not running"

pid=$("$CTL" $C pid web)
case "$pid" in ''|*[!0-9]*) fail "pid not numeric: $pid";; esac

out=$("$CTL" $C pid nosuch 2>/dev/null || true)
[ -z "$out" ] || fail "stdout must be empty on error"

"$CTL" $C stop web >/dev/null
"$CTL" $C status | grep -q "web .*STOPPED" || fail "web not stopped"

"$CTL" $C start web >/dev/null
sleep 2.5
"$CTL" $C status | grep -q "web .*RUNNING" || fail "web not restarted"

printf '[program:extra]\ncommand=/bin/sleep 60\n' > "$root/etc/svcman/services/extra.ini"
"$CTL" $C enable extra >/dev/null
"$CTL" $C update | grep -q "spawned: 'extra'" || fail "update did not start new program"

printf 'n\n' | "$CTL" $C disable db >/dev/null 2>&1 && fail "disable without y must fail"
printf 'y\n' | "$CTL" $C disable db >/dev/null 2>&1 || fail "disable with y"
[ -L "$root/etc/svcman/enable-services/db.ini" ] && fail "db link still present"

"$CTL" $C shutdown >/dev/null
sleep 1
echo "smoke: OK"
