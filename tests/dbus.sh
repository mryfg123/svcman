#!/bin/sh
# Optional D-Bus test.  Usage:
#   tests/dbus.sh ./build/svcman ./build/svcmanctl
#
# A private bus is started from a hand written config file, listening on a
# non-standard socket.  svcman is pointed at it with DBUS_SYSTEM_BUS_ADDRESS and
# the bus policy explicitly allows the user running the test.
set -e
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: dbus.sh <svcman> <svcmanctl>}
CTL=${2:?usage: dbus.sh <svcman> <svcmanctl>}
root=$(mktemp -d)
bpid=
dpid=
cleanup() {
    kill "$dpid" 2>/dev/null || true
    if [ -f "$root/var/run/bus.pid" ]; then
        kill "$(cat "$root/var/run/bus.pid")" 2>/dev/null || true
    fi
    rm -rf "$root"
}
trap cleanup EXIT INT TERM

missing=
for tool in dbus-daemon busctl dbus-send; do
    command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
if [ -n "$missing" ]; then
    echo "SKIP: missing$missing"
    exit 0
fi

mkdir -p "$root/etc/svcman/services" "$root/etc/svcman/enable-services" \
         "$root/var/run" "$root/var/log"
user=$(id -un)
uid=$(id -u)
name="org.svcman.local.u$uid"
buspath="$root/var/run/bus"

cat > "$root/bus.conf" <<EOF
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <!-- session type: the system mode refuses a private config file -->
  <type>session</type>
  <listen>unix:path=$buspath</listen>
  <auth>EXTERNAL</auth>
  <pidfile>$root/var/run/bus.pid</pidfile>
  <policy context="default">
    <deny own="*"/>
    <deny send_destination="*"/>
    <deny receive_sender="*"/>
    <allow send_destination="org.freedesktop.DBus"/>
    <allow receive_sender="org.freedesktop.DBus"/>
  </policy>
  <policy user="$user">
    <allow own="$name"/>
    <allow send_destination="*"/>
    <allow receive_sender="*"/>
  </policy>
</busconfig>
EOF

dbus-daemon --config-file="$root/bus.conf" --nofork --print-address \
    >"$root/bus.log" 2>&1 </dev/null &
bpid=$!
i=0
while [ ! -S "$buspath" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && { echo "FAIL: bus socket never appeared" >&2; exit 1; }
    sleep 0.1
done

cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
logdir=$root/var/log
program_dir=$root/etc/svcman/services
enable_dir=$root/etc/svcman/enable-services
dbus=true
dbus_bus=system
sockperm=0666
allow_uid=$uid
EOF
printf '[program:web]\ncommand=/bin/sleep 120\nstopsignal=TERM\nstopwaitsecs=3\n' \
    > "$root/etc/svcman/services/web.ini"
: > "$root/etc/svcman/enable-services/web"

C="--config $root/etc/svcman.conf"
addr="unix:path=$buspath"
fail() { echo "FAIL: $*" >&2; exit 1; }

env DBUS_SYSTEM_BUS_ADDRESS=$addr "$SVCMAN" $C --non-root \
    >"$root/daemon.out" 2>&1 &
dpid=$!
i=0
while [ ! -S "$root/var/run/svcman.sock" ]; do
    # a build without libdbus refuses dbus=true and exits 8 before listening:
    # that is a skip, not a failure, and the socket will never appear
    if ! kill -0 "$dpid" 2>/dev/null; then
        if grep -q "no D-Bus support" "$root/daemon.out"; then
            echo "SKIP: this build has no D-Bus support"
            exit 0
        fi
        cat "$root/daemon.out" >&2
        fail "svcman exited before listening"
    fi
    i=$((i + 1))
    [ "$i" -gt 100 ] && { cat "$root/daemon.out" >&2; fail "svcman did not start"; }
    sleep 0.1
done

# wide socket permissions must be reported: 0666 either trips the root-only
# escalation error or the non-root warning, never passes silently
grep -q "lets any local user" "$root/daemon.out" ||
grep -q "wider than needed" "$root/daemon.out" ||
    fail "no warning for sockperm=0666"

# the well known name must be owned by svcman
busctl --address=$addr list 2>/dev/null | grep -E "$name *[0-9]+ svcman" >/dev/null ||
    { busctl --address=$addr list >&2; fail "name $name not owned by svcman"; }

call() {
    busctl --address=$addr call "$name" /org/svcman/Manager \
        org.svcman.Manager "$@" 2>&1
}

out=$(call List) || fail "List call failed: $out"
case $out in
    *'"web"'*) ;;
    *) fail "List did not report web: $out" ;;
esac

out=$(call GetFeatures) || fail "GetFeatures call failed: $out"
case $out in
    *'"owned"'*) ;;
    *) fail "GetFeatures did not report owned state: $out" ;;
esac

out=$(call Status) || fail "Status call failed: $out"
case $out in
    *web*) ;;
    *) fail "Status did not mention web: $out" ;;
esac

call Stop s web >/dev/null 2>&1 || fail "Stop web failed"
out=$(call Status)
case $out in
    *STOPPED*) ;;
    *) fail "web still running after Stop: $out" ;;
esac
call Start s web >/dev/null 2>&1 || fail "Start web failed"

# a bogus address with no provider must exit 8, not hang or ignore dbus
sed -e "s#^sockfile=.*#sockfile=unix://$root/var/run/nobus.sock#" \
    -e "s#^pidfile=.*#pidfile=$root/var/run/nobus.pid#" \
    "$root/etc/svcman.conf" > "$root/etc/svcman-nobus.conf"
set +e
env DBUS_SYSTEM_BUS_ADDRESS=unix:path=$root/var/run/does-not-exist \
    "$SVCMAN" --config "$root/etc/svcman-nobus.conf" --non-root \
    >"$root/nobus.out" 2>&1
rc=$?
set -e
[ "$rc" -eq 8 ] || { cat "$root/nobus.out" >&2; fail "expected exit 8, got $rc"; }

echo PASS
