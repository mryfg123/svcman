#!/bin/sh
# Populate a prefix with the demo configuration.
#   ./install-demo.sh /tmp/svcman-root
set -e
root="${1:-/usr/local}"
conf_dir="$root/etc/svcman"
svc_dir="$conf_dir/services"
en_dir="$conf_dir/enable-services"

mkdir -p "$svc_dir" "$en_dir" "$root/var/run" "$root/var/log"

cp "$(dirname "$0")/../examples/db.ini"    "$svc_dir/db.ini"
cp "$(dirname "$0")/../examples/cache.ini" "$svc_dir/cache.ini"
cp "$(dirname "$0")/../examples/web.ini"   "$svc_dir/web.ini"

# all three start with the daemon
for svc in db cache web; do
    ln -sfn "../services/$svc.ini" "$en_dir/$svc.ini"
done

cat > "$conf_dir/svcman.conf" <<EOF
[svcman]
sockfile=unix://$root/var/run/svcman.sock
pidfile=$root/var/run/svcman.pid
logfile=$root/var/log/svcman.log
logdir=$root/var/log
logfile_maxbytes=10MB
logfile_backups=5
program_dir=$svc_dir
enable_dir=$en_dir
minfds=1024
minprocs=200
EOF

echo "demo installed under $root"
