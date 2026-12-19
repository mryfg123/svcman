#!/bin/sh
# Build a source release tarball that needs no autotools on the user side.
#
#   ./scripts/make-release.sh [output-dir]
#
# What it does, in order:
#   1. export the committed tree with `git archive` (no build output, no .git)
#   2. run autoreconf -i -f inside that copy, so configure, Makefile.in,
#      aclocal.m4 and build-aux/ are all present and in sync with the sources
#   3. configure + `make dist`, which packs exactly the files listed in
#      EXTRA_DIST plus the generated build system
#   4. unpack the result and prove it builds and passes the suites with
#      autotools masked out of PATH, i.e. nothing tries to regenerate itself
#
# The version comes from configure.ac, the same value CMakeLists.txt uses.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
outdir=${1:-$here/..}
mkdir -p "$outdir"
outdir=$(cd "$outdir" && pwd)

version=$(sed -n 's/^AC_INIT(\[svcman\], \[\([^]]*\)\].*/\1/p' "$here/configure.ac")
[ -n "$version" ] || { echo "make-release: cannot read version" >&2; exit 1; }
name=svcman-$version

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT INT TERM
src=$work/$name

echo "make-release: exporting $name from $here"
mkdir -p "$src"
git -C "$here" archive --format=tar HEAD | tar -x -C "$src"

echo "make-release: autoreconf"
( cd "$src" && autoreconf -i -f >/dev/null 2>&1 ) || {
    echo "make-release: autoreconf failed" >&2
    exit 1
}

echo "make-release: configure + make dist"
( cd "$src" && ./configure >/dev/null 2>&1 && make dist >/dev/null 2>&1 ) || {
    echo "make-release: make dist failed" >&2
    exit 1
}
[ -f "$src/$name.tar.gz" ] || { echo "make-release: no tarball produced" >&2; exit 1; }

cp "$src/$name.tar.gz" "$outdir/$name.tar.gz"
( cd "$outdir" && sha256sum "$name.tar.gz" > "$name.tar.gz.sha256" )

# ---------------------------------------------------------------- verification
echo "make-release: verifying in a clean directory"
verify=$work/verify
mkdir -p "$verify" "$verify/bin"
# mask the autotools: if the package tries to regenerate, it must fail loudly
for t in autoconf automake aclocal autoreconf autoheader libtoolize; do
    printf '#!/bin/sh\necho "make-release: FAILED, %s was invoked" >&2\nexit 127\n' "$t" \
        > "$verify/bin/$t"
    chmod +x "$verify/bin/$t"
done

tar xzf "$outdir/$name.tar.gz" -C "$verify"
(
    cd "$verify/$name"
    for need in configure Makefile.in aclocal.m4 build-aux/install-sh build-aux/missing; do
        [ -e "$need" ] || { echo "make-release: missing $need" >&2; exit 1; }
    done
    mkdir b
    cd b
    PATH="$verify/bin:$PATH" ../configure --prefix="$verify/prefix" >/dev/null
    PATH="$verify/bin:$PATH" make -j4 >/dev/null
    PATH="$verify/bin:$PATH" make install >/dev/null
) || { echo "make-release: tarball does not build without autotools" >&2; exit 1; }

prefix=$verify/prefix
for t in smoke integration logging logd autorestart startretries i18n dbus builtin-services listen reap; do
    printf '  %-12s ' "$t"
    if [ "$t" = logd ]; then
        line=$("$verify/$name/tests/logd.sh" "$prefix/bin/svcmanlogd" "$prefix/bin/svcman" 2>&1 | tail -1) || true
    else
        line=$("$verify/$name/tests/$t.sh" "$prefix/bin/svcman" "$prefix/bin/svcmanctl" 2>&1 | tail -1) || true
    fi
    echo "$line"
    case $line in
        *OK*|PASS*|SKIP*) ;;
        *) echo "make-release: suite $t failed" >&2; exit 1 ;;
    esac
done

# The optional D-Bus path is a separate build: the default one above proves the
# stub stays linkable without libdbus.
if pkg-config --exists dbus-1 2>/dev/null && command -v dbus-daemon >/dev/null 2>&1; then
    (
        cd "$verify/$name"
        mkdir -p bd
        cd bd
        PATH="$verify/bin:$PATH" ../configure --enable-dbus \
            --prefix="$verify/prefix-dbus" >/dev/null
        PATH="$verify/bin:$PATH" make -j4 >/dev/null
        PATH="$verify/bin:$PATH" make install >/dev/null
    ) || { echo "make-release: --enable-dbus build failed" >&2; exit 1; }
    printf '  %-12s ' dbus-build
    "$verify/$name/tests/dbus.sh" "$verify/prefix-dbus/bin/svcman" \
        "$verify/prefix-dbus/bin/svcmanctl" 2>&1 | tail -1
else
    printf '  %-12s ' dbus-build
    echo "skipped (no dbus-1 or dbus-daemon)"
fi

echo "make-release: $outdir/$name.tar.gz"
cat "$outdir/$name.tar.gz.sha256"
