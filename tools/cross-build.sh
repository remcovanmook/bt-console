#!/bin/sh
# Static musl builds of btconsole (DBUS=0: server and client, nothing but the kernel needed at
# runtime) for many architectures, cross-compiled with zig. Binaries land in dist/.
#
#   tools/cross-build.sh [NAME ...]     default: all of them
#   ZIG="python3 -m ziglang" tools/cross-build.sh aarch64
#
# ZIG is the zig command (default: zig). "pip install ziglang" provides one as "python3 -m ziglang".
set -eu

ZIG=${ZIG:-zig}
VERSION=${VERSION:-$(git describe --tags --always --dirty 2>/dev/null || echo 0.1)}

# name  zig target  extra flags
TARGETS='
x86_64   x86_64-linux-musl
i386     x86-linux-musl
aarch64  aarch64-linux-musl
armv7    arm-linux-musleabihf   -mcpu=generic+v7a
armv6    arm-linux-musleabihf   -mcpu=arm1176jzf_s
riscv64  riscv64-linux-musl
mips     mips-linux-musl        -mcpu=mips32r2 -msoft-float
mipsel   mipsel-linux-musl      -mcpu=mips32r2 -msoft-float
ppc64le  powerpc64le-linux-musl
'

cd "$(dirname "$0")/.."
mkdir -p dist
want=" ${*:-all} "
failed=
echo "$TARGETS" | while read -r name target flags; do
	[ -n "$name" ] || continue
	case "$want" in *" all "* | *" $name "*) ;; *) continue ;; esac
	out=dist/btconsole-linux-$name
	make -s clean
	if make -s DBUS=0 VERSION="$VERSION" CC="$ZIG cc -target $target $flags" \
		CFLAGS="-Os ${WERROR:+-Werror}" LDFLAGS="-static -s" >/dev/null; then
		mv btconsole "$out"
		printf '%-9s %8s bytes  %s\n' "$name" "$(wc -c < "$out")" "$target $flags"
	else
		echo "$name: FAILED ($target $flags)" >&2
		echo "$name" >> dist/.failed
	fi
done
make -s clean
if [ -s dist/.failed ]; then
	rm -f dist/.failed
	exit 1
fi
