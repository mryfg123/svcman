#!/bin/sh
# autorestart behaviour: a program that reached RUNNING and exits non-zero
# is restarted when autorestart=yes, and is left FATAL when autorestart=no.
#   tests/autorestart.sh ./build/svcman ./build/svcmanctl
set -e
# These suites assert English wording, so pin LANG. Language selection is
# configuration first, then LANG; the Chinese path is covered by tests/i18n.sh.
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: autorestart.sh <svcman> <svcmanctl>}
CTL=${2:?usage: autorestart.sh <svcman> <svcmanctl>}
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

printf '[program:flaky]\ncommand=/bin/sh -c "sleep 2; exit 3"\nautorestart=yes\nstopsignal=TERM\nstopwaitsecs=2\n' \
    > "$root/etc/svcman/services/flaky.ini"
printf '[program:steady]\ncommand=/bin/sh -c "sleep 2; exit 3"\nautorestart=no\nstopsignal=TERM\nstopwaitsecs=2\n' \
    > "$root/etc/svcman/services/steady.ini"

C="--config $root/etc/svcman.conf"
fail() { echo "FAIL: $*" >&2; exit 1; }

"$SVCMAN" $C --non-root >"$root/daemon.out" 2>&1 &
dpid=$!
sleep 1.5
"$CTL" $C enable flaky >/dev/null
"$CTL" $C enable steady >/dev/null
"$CTL" $C start flaky >/dev/null
"$CTL" $C start steady >/dev/null

sleep 1.5
p1=$("$CTL" $C pid flaky)
case "$p1" in ''|*[!0-9]*) fail "flaky pid before exit: $p1";; esac

sleep 2.5
p2=$("$CTL" $C pid flaky 2>/dev/null || true)
[ -n "$p2" ] || fail "flaky was not restarted"
[ "$p1" != "$p2" ] || fail "flaky pid did not change ($p1)"

grep -q "restarted flaky" "$root/var/log/svcman.log" || fail "no restart log"
grep -q "restarting in" "$root/var/log/svcman.log" || fail "no backoff log"

"$CTL" $C status | grep -q "steady .*FATAL" || fail "steady should stay FATAL"
out=$("$CTL" $C pid steady 2>/dev/null || true)
[ -z "$out" ] || fail "steady must not be running"

"$CTL" $C shutdown >/dev/null
sleep 1
echo "autorestart: OK"
