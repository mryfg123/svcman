#!/bin/sh
# Install the built-in service snippets (etc/templates/*.ini) into
# <prefix>/etc/svcman/services when the corresponding program is present.
#
# The templates carry @...@ placeholders; they are filled in with sed from the
# detected program and configuration paths. A template whose program is not
# found on this machine is skipped, never installed half-filled.
#
#   install-service-configs.sh [--prefix DIR] [--bindir DIR] [--destdir DIR]
#                              [--src DIR] [--sshd PATH] [--nginx PATH]
#
# svcmanlogd is always installed and linked into enable-services, because it
# ships with svcman and the daemon expects it to be there.
#
# --sshd / --nginx (or the SSHD / NGINX environment variables) force a path,
# which is what packaging with a staging DESTDIR usually wants.
set -eu

prefix=/usr/local
bindir=
destdir=
src=
sshd_opt=
nginx_opt=

while [ $# -gt 0 ]; do
    case $1 in
        --prefix)  prefix=$2; shift 2 ;;
        --bindir)  bindir=$2; shift 2 ;;
        --destdir) destdir=$2; shift 2 ;;
        --src)     src=$2; shift 2 ;;
        --sshd)    sshd_opt=$2; shift 2 ;;
        --nginx)   nginx_opt=$2; shift 2 ;;
        -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
        *) echo "install-service-configs: unknown option $1" >&2; exit 2 ;;
    esac
done

here=$(cd "$(dirname "$0")" && pwd)
[ -n "$src" ] || src=$(cd "$here/.." && pwd)/etc/templates

destdir=${destdir%/}
prefix=${prefix%/}
[ -n "$bindir" ] || bindir=$prefix/bin
bindir=${bindir%/}
svc_dir="$destdir$prefix/etc/svcman/services"
enable_dir="$destdir$prefix/etc/svcman/enable-services"

# sed replacement text: escape the characters sed treats specially
esc() { printf '%s' "$1" | sed -e 's/[\\&|]/\\&/g'; }

# find_prog <name> <override> <env value>
find_prog() {
    if [ -n "$2" ]; then
        printf '%s\n' "$2"
        return 0
    fi
    if [ -n "$3" ]; then
        printf '%s\n' "$3"
        return 0
    fi
    command -v "$1" 2>/dev/null || return 1
}

# install_one <name> <UPPER> <prog> <conf> <template>
install_one() {
    name=$1 up=$2 prog=$3 conf=$4 template=$5
    out="$svc_dir/$name.ini"
    if [ ! -f "$template" ]; then
        echo "install-service-configs: missing template $template" >&2
        return 0
    fi
    if [ -z "$prog" ]; then
        echo "install-service-configs: $name not found, skipping its snippet"
        return 0
    fi
    mkdir -p "$svc_dir"
    render "$template" "$out"
    echo "install-service-configs: installed $name.ini (program: $prog)"
}

# render <template> <out>: fill the common placeholders plus the caller's
# @UPPER@ / @UPPER_CONF@ pair (empty for templates that do not use them)
render() {
    tpl=$1 dst=$2
    sed -e "s|@PREFIX@|$(esc "$prefix")|g" \
        -e "s|@ETCDIR@|$(esc "$prefix/etc/svcman")|g" \
        -e "s|@BINDIR@|$(esc "$bindir")|g" \
        -e "s|@$up@|$(esc "$prog")|g" \
        -e "s|@${up}_CONF@|$(esc "$conf")|g" \
        "$tpl" > "$dst.tmp"
    install -m 0644 "$dst.tmp" "$dst"
    rm -f "$dst.tmp"
}

# install_logd: always present, and enabled by default so the daemon's log
# ring is up as soon as svcman starts
install_logd() {
    template="$src/svcmanlogd.ini"
    out="$svc_dir/svcmanlogd.ini"
    if [ ! -f "$template" ]; then
        echo "install-service-configs: missing template $template" >&2
        return 0
    fi
    up=LOGD prog= conf=
    mkdir -p "$svc_dir"
    render "$template" "$out"
    mkdir -p "$enable_dir"
    ln -sfn ../services/svcmanlogd.ini "$enable_dir/svcmanlogd.ini"
    echo "install-service-configs: installed svcmanlogd.ini and enabled it"
}

# sshd: the configuration lives in the system /etc usually, not in the prefix
sshd=$(find_prog sshd "$sshd_opt" "${SSHD:-}" || true)
sshd_conf=$prefix/etc/ssh/sshd_config
[ -f /etc/ssh/sshd_config ] && sshd_conf=/etc/ssh/sshd_config
install_one sshd SSHD "$sshd" "$sshd_conf" "$src/sshd.ini"

# nginx: trust the path compiled into the binary when it reports one
nginx=$(find_prog nginx "$nginx_opt" "${NGINX:-}" || true)
nginx_conf=$prefix/etc/nginx/nginx.conf
if [ -f /etc/nginx/nginx.conf ]; then
    nginx_conf=/etc/nginx/nginx.conf
fi
if [ -n "$nginx" ]; then
    reported=$("$nginx" -V 2>&1 | sed -n 's/.*--conf-path=\([^ ]*\).*/\1/p' | head -1 || true)
    [ -n "$reported" ] && [ -f "$reported" ] && nginx_conf=$reported
fi
install_one nginx NGINX "$nginx" "$nginx_conf" "$src/nginx.ini"

install_logd

exit 0