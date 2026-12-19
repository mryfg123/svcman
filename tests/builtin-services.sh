#!/bin/sh
# Built-in service snippets (sshd, nginx) installed by install-service-configs.sh.
# Usage: tests/builtin-services.sh <svcman> <svcmanctl>
set -e
: "${LANG:=en_US.UTF-8}"
export LANG
SVCMAN=${1:?usage: builtin-services.sh <svcman> <svcmanctl>}
CTL=${2:?usage: builtin-services.sh <svcman> <svcmanctl>}
here=$(cd "$(dirname "$0")" && pwd)
script="$here/../scripts/install-service-configs.sh"
root=$(mktemp -d)
dpid=
trap 'kill "$dpid" 2>/dev/null || true; rm -rf "$root"' EXIT INT TERM
fail() { echo "FAIL: $*" >&2; exit 1; }

[ -x "$script" ] || fail "missing $script"

mkdir -p "$root/bin" "$root/conf" "$root/stage"
printf '#!/bin/sh\n' > "$root/bin/sshd"
cat > "$root/bin/nginx" <<'EOF'
#!/bin/sh
echo "configure arguments: --prefix=/usr --conf-path=CONF" >&2
EOF
# the fake nginx reports the conf path given by the test
sed -i "s|CONF|$root/conf/nginx.conf|" "$root/bin/nginx"
: > "$root/conf/nginx.conf"
chmod +x "$root/bin/sshd" "$root/bin/nginx"

# both programs present: placeholders must be filled in and the snippet must
# be valid for svcman
"$script" --prefix "$root/pfx" --destdir "$root/stage" \
    --sshd "$root/bin/sshd" --nginx "$root/bin/nginx" > "$root/install.out" 2>&1 ||
    { cat "$root/install.out" >&2; fail "installer failed"; }
svc="$root/stage$root/pfx/etc/svcman/services"
for name in sshd nginx; do
    f="$svc/$name.ini"
    [ -f "$f" ] || { cat "$root/install.out" >&2; fail "$name.ini not installed"; }
    grep -q '@[A-Z_]*@' "$f" && fail "$name.ini still has placeholders"
    [ "$(stat -c %a "$f")" = 644 ] || fail "$name.ini mode is not 0644"
done
grep -q "^command=$root/bin/sshd " "$svc/sshd.ini" || fail "sshd command wrong"
grep -q "$root/pfx/etc/ssh/sshd_config" "$svc/sshd.ini" || fail "sshd_config wrong"
grep -q "^command=$root/bin/nginx " "$svc/nginx.ini" || fail "nginx command wrong"
grep -q -- "-c $root/conf/nginx.conf" "$svc/nginx.ini" || fail "nginx conf wrong"
grep -q 'daemon off;' "$svc/nginx.ini" || fail "nginx must run in the foreground"

# The compiled-in default program_dir is always searched as well; an install
# on this very machine may already have put the same snippet there, and
# duplicate program names are rejected. Drop the test copy of any such name
# so the installed one is the single source.
defsvc=$(cd "$(dirname "$SVCMAN")/../etc/svcman/services" 2>/dev/null && pwd || true)
for name in sshd nginx; do
    if [ -n "$defsvc" ] && [ -e "$defsvc/$name.ini" ]; then
        rm -f "$svc/$name.ini"
    fi
done

# svcman must load the snippets without complaint
mkdir -p "$root/var/run" "$root/var/log" "$root/etc/svcman/enable-services"
cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
logdir=$root/var/log
program_dir=$svc
enable_dir=$root/etc/svcman/enable-services
EOF
"$SVCMAN" --config "$root/etc/svcman.conf" --non-root \
    > "$root/daemon.out" 2>&1 &
dpid=$!
i=0
while [ ! -S "$root/var/run/svcman.sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && { cat "$root/daemon.out" >&2; fail "svcman did not start"; }
    sleep 0.1
done
out=$("$CTL" --config "$root/etc/svcman.conf" status)
case $out in *sshd*) ;; *) fail "status does not list sshd: $out" ;; esac
case $out in *nginx*) ;; *) fail "status does not list nginx: $out" ;; esac

# a program that is not present is skipped, not installed half-filled
mkdir -p "$root/stage2"
if PATH=/usr/bin:/bin command -v sshd >/dev/null 2>&1 ||
   PATH=/usr/bin:/bin command -v nginx >/dev/null 2>&1; then
    echo "note: system sshd/nginx visible in /usr/bin:/bin, skipping the not-found branch"
else
    PATH=/usr/bin:/bin "$script" --prefix "$root/pfx" --destdir "$root/stage2" \
        > "$root/install2.out" 2>&1 || { cat "$root/install2.out" >&2; fail "installer failed (absent)"; }
    [ ! -e "$root/stage2$root/pfx/etc/svcman/services/sshd.ini" ] ||
        fail "sshd.ini installed although sshd is absent"
    [ ! -e "$root/stage2$root/pfx/etc/svcman/services/nginx.ini" ] ||
        fail "nginx.ini installed although nginx is absent"
fi

echo "builtin-services: OK"