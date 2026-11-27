#!/bin/sh
# Populate a prefix with the demo configuration.
#   ./install-demo.sh /tmp/svcman-root
set -e
root="${1:-/usr/local}"
conf_dir="$root/etc/svcman.d"

mkdir -p "$conf_dir/wants"
mkdir -p "$root/var/run" "$root/var/log"

cp "$(dirname "$0")/../examples/db.ini"    "$conf_dir/db.ini"
cp "$(dirname "$0")/../examples/cache.ini" "$conf_dir/cache.ini"
cp "$(dirname "$0")/../examples/web.ini"   "$conf_dir/web.ini"

# all three start with the daemon
for svc in db cache web; do
    ln -sfn "../$svc.ini" "$conf_dir/wants/$svc.ini"
done

cat > "$root/etc/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
logdir=$root/var/log
logfile_maxbytes=10MB
logfile_backups=5
program_dir=$conf_dir
enable_dir=$conf_dir/wants
minfds=1024
minprocs=200
EOF

echo "demo installed under $root"
