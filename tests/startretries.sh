#!/bin/sh
# startsecs / startretries behaviour:
#  - "bad" exits immediately, startretries=2 -> 3 attempts then FATAL
#  - "slow" needs 1.2s to die, startsecs=3 keeps it STARTING -> FATAL after retries
#   tests/startretries.sh ./build/svcman ./build/svcmanctl
set -e
# These suites assert English wording, so pin LANG. Language selection is
# configuration first, then LANG; the Chinese path is covered by tests/i18n.sh.
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: startretries.sh <svcman> <svcmanctl>}
CTL=${2:?usage: startretries.sh <svcman> <svcmanctl>}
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

printf '[program:bad]\ncommand=/bin/sh -c "exit 2"\nstartretries=2\nstartsecs=1\nstopsignal=TERM\nstopwaitsecs=2\n' \
    > "$root/etc/svcman/services/bad.ini"
printf '[program:slow]\ncommand=/bin/sh -c "sleep 1.2; exit 4"\nstartretries=1\nstartsecs=3\nstopsignal=TERM\nstopwaitsecs=2\n' \
    > "$root/etc/svcman/services/slow.ini"

C="--config $root/etc/svcman.conf"
fail() { echo "FAIL: $*" >&2; exit 1; }

"$SVCMAN" $C --non-root >"$root/daemon.out" 2>&1 &
dpid=$!
sleep 1.5
"$CTL" $C enable bad >/dev/null
"$CTL" $C enable slow >/dev/null
"$CTL" $C start bad >/dev/null 2>&1 || true
"$CTL" $C start slow >/dev/null 2>&1 || true

sleep 7
"$CTL" $C status | grep -q "bad .*FATAL" || fail "bad should be FATAL"
"$CTL" $C status | grep -q "slow .*FATAL" || fail "slow should be FATAL"

# No log daemon here, so the supervisor mirrors to the file once it notices
# the ring is not being drained; that takes a few seconds of quiet.
for i in 1 2 3 4 5 6 7 8 9 10 11 12; do
    grep -q "gave up after 3 startup attempt(s)" "$root/var/log/svcman.log" 2>/dev/null && break
    sleep 1
done
grep -q "gave up after 3 startup attempt(s)" "$root/var/log/svcman.log" ||
    fail "bad should use 3 attempts"

"$CTL" $C status bad | grep -q "start_failures=3" ||
    fail "bad start_failures should be 3"
"$CTL" $C status slow | grep -q "startsecs=3" ||
    fail "slow startsecs not applied"

"$CTL" $C shutdown >/dev/null
sleep 1
echo "startretries: OK"
