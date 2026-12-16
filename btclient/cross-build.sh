#!/bin/sh
# Static musl builds of btclient for many architectures, cross-compiled with zig, into dist/ here
# as btclient-linux-NAME.
#
#   btclient/cross-build.sh [NAME ...]      default: all of them
#   ZIG="python3 -m ziglang" btclient/cross-build.sh riscv32
#   GATT= KEYS= OWN= ...                    without those (the Makefile says what they are)
#   BTSHARE=/path/to/btshare ...            a checkout of btshare to use (default: fetched, btshare.sh)
#
# riscv32 is RV32IMAC with the soft-float ABI, which every 32-bit RISC-V Linux runs, with or
# without an FPU. The rest are the baselines tools/cross-build.sh builds btconsole for.
set -eu

ZIG=${ZIG:-zig}
cd "$(dirname "$0")"
VERSION=${VERSION:-$(git describe --tags --match 'btclient-v[0-9]*' --always --dirty 2>/dev/null | sed 's/^btclient-//')}
VERSION=${VERSION:-0.1}

# name       zig target               extra flags
TARGETS='
x86_64       x86_64-linux-musl
i386         x86-linux-musl           -mcpu=i686
aarch64      aarch64-linux-musl
armv7        arm-linux-musleabihf     -mcpu=generic+v7a+vfp3d16-neon-d32
armv6        arm-linux-musleabihf     -mcpu=arm1176jzf_s
armv5        arm-linux-musleabi       -mcpu=arm926ej_s
riscv64      riscv64-linux-musl
riscv32      riscv32-linux-musl       -mcpu=generic_rv32+m+a+c -mabi=ilp32
mips         mips-linux-musleabi      -mcpu=mips32r2 -msoft-float
mipsel       mipsel-linux-musleabi    -mcpu=mips32r2 -msoft-float
mips64       mips64-linux-muslabi64   -mcpu=mips64r2 -Wno-option-ignored
mips64el     mips64el-linux-muslabi64 -mcpu=mips64r2 -Wno-option-ignored
ppc64le      powerpc64le-linux-musl
powerpc      powerpc-linux-musleabi   -mcpu=ppc
loongarch64  loongarch64-linux-musl
'

want=" ${*:-all} "
mkdir -p dist
failed=
while read -r name target flags; do
	[ -n "$name" ] || continue
	case "$want" in *" all "* | *" $name "*) ;; *) continue ;; esac
	out=dist/btclient-linux-$name
	make -s clean
	extra=
	if [ "$name" = armv5 ]; then	# the __sync_* functions zig's allocator needs there, as btconsole's build
		# shellcheck disable=SC2086
		$ZIG cc -target "$target" $flags -O2 -c ../tools/armv5-atomics.c -o dist/armv5-atomics.o || continue
		extra=$PWD/dist/armv5-atomics.o
	fi
	# shellcheck disable=SC2086
	if make -s VERSION="$VERSION" CC="$ZIG cc -target $target $flags" \
		CFLAGS="-Os -Wno-unused-command-line-argument ${WERROR:+-Werror}" \
		${GATT+GATT=$GATT} ${KEYS+KEYS=$KEYS} ${OWN+OWN=$OWN} ${BTSHARE+BTSHARE=$BTSHARE} ${HELPER+HELPER=$HELPER} ${HARDEN:+HARDEN=$HARDEN} LDEXTRA="$extra" >/dev/null; then
		mv btclient "$out"
		printf '%-12s %7s bytes\n' "$name" "$(wc -c < "$out")"
	else
		echo "$name: FAILED ($target $flags)" >&2
		failed="$failed $name"
	fi
done <<EOF
$TARGETS
EOF
make -s clean
rm -f dist/armv5-atomics.o
[ -z "$failed" ]
