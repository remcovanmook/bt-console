#!/bin/sh
# Static musl builds of btconsole for many architectures, cross-compiled with zig.
# Binaries land in dist/. They need nothing at runtime but the kernel's Bluetooth support (and
# bluetoothd, if the daemon is to work through it).
# Each is a static PIE, so that the kernel loads it at an address of its choosing, built with the
# stack protector. (zig hands -static-pie to its compile steps too, which have no use for it: hence
# -Wno-unused-command-line-argument, with WERROR.)
#
#   tools/cross-build.sh [NAME ...]      default: all of them
#   ZIG="python3 -m ziglang" tools/cross-build.sh aarch64
#
# Also the Windows client (windows/), as dist/btconsole-windows-ARCH.exe: the names win-x86_64 and
# win-aarch64.
#
#   ZIG     the zig command (default: zig); "pip install ziglang" provides "python3 -m ziglang"
# basu (sd-bus without systemd) is linked in statically, built for each target by tools/basu.sh
# (BASU_SRC, BASU_TAG as there). That needs git, meson, ninja and gperf.
set -eu

ZIG=${ZIG:-zig}
VERSION=${VERSION:-$(git describe --tags --match 'v[0-9]*' --always --dirty 2>/dev/null || echo 0.1)}

# Each build assumes no more than the distributions it is packaged for do: i686 (Debian i386, no
# SSE2), ARMv7 with VFPv3-D16 and no NEON (Debian armhf's and Alpine's and Fedora's baseline),
# ARMv5 soft-float (Debian armel; OpenWrt's ARM targets without an FPU), 32-bit PowerPC
# soft-float (classic FPU or none, and e500's SPE alike), MIPS64r2 (Octeon, Loongson 3; Debian
# mips64el's baseline). zig passes -fno-PIC for static builds, which the N64 ABI ignores, and
# warns.
# name       zig target               meson cpu_family/endian   extra flags
TARGETS='
x86_64       x86_64-linux-musl        x86_64/little
i386         x86-linux-musl           x86/little       -mcpu=i686
aarch64      aarch64-linux-musl       aarch64/little
armv7        arm-linux-musleabihf     arm/little       -mcpu=generic+v7a+vfp3d16-neon-d32
armv6        arm-linux-musleabihf     arm/little       -mcpu=arm1176jzf_s
armv5        arm-linux-musleabi       arm/little       -mcpu=arm926ej_s
riscv64      riscv64-linux-musl       riscv64/little
mips         mips-linux-musl          mips/big         -mcpu=mips32r2 -msoft-float
mipsel       mipsel-linux-musl        mips/little      -mcpu=mips32r2 -msoft-float
mips64       mips64-linux-muslabi64   mips64/big       -mcpu=mips64r2 -Wno-option-ignored
mips64el     mips64el-linux-muslabi64 mips64/little    -mcpu=mips64r2 -Wno-option-ignored
ppc64le      powerpc64le-linux-musl   ppc64/little
powerpc      powerpc-linux-musleabi   ppc/big          -mcpu=ppc
loongarch64  loongarch64-linux-musl   loongarch64/little
'

cd "$(dirname "$0")/.."
TOP=$(pwd)
mkdir -p dist build

# "a b c" -> ['a', 'b', 'c'] for a meson cross file
meson_list() {
	printf '['
	sep=
	for w in "$@"; do
		printf "%s'%s'" "$sep" "$w"
		sep=', '
	done
	printf ']'
}

# build/NAME/cc: "zig cc" for one target, with fixes for meson (1.3) and zig (0.13 and later):
#  - meson's linker check: answered as LLD, which zig links with ("zig ld" isn't recognised);
#  - preprocessor-only runs (-E, e.g. meson's compiler probe): zig hands those to clang without
#    translating its target and -mcpu names, which clang then rejects. They run for the same
#    architecture without -mcpu (and x86 as x86_64 -m32): preprocessing doesn't depend on the CPU
#    model. Compiling and linking always use the exact target and flags.
#  - preprocessing standard input ("-", basu's errno list): zig 0.17 doesn't find the libc headers
#    for it, so the input goes through a file.
#  - ARMv5: links in tools/armv5-atomics.c, the __sync_* functions zig's compiler_rt needs there.
make_cc() {
	name=$1 target=$2
	shift 2
	case $target in
	x86-*) probe="x86_64-${target#x86-} -m32" ;;
	*) probe=$target ;;
	esac
	extra=
	if [ "$name" = armv5 ]; then
		$ZIG cc -target "$target" "$@" -O2 -Wall -Wextra -Werror -c tools/armv5-atomics.c \
			-o "build/$name/atomics.o" || return 1
		extra="$TOP/build/$name/atomics.o"
	fi
	cat > "build/$name/cc" <<-EOF
	#!/bin/sh
	pp= stdin= link=$extra
	for a; do
		case "\$a" in
		-Wl,--version) echo "LLD 18.1.6 (compatible with GNU linkers)"; exit 0 ;;
		-E) pp=1 ;;
		-) stdin=1 ;;
		-c|-S|-fsyntax-only|-M|-MM|--version|-v|-dumpversion|-dumpmachine|-print-*) link= ;;
		esac
	done
	[ -n "\$pp" ] || exec $ZIG cc -target $target $* "\$@" \$link
	[ -n "\$stdin" ] || exec $ZIG cc -target $probe "\$@"
	tmp=\$(mktemp -d) && cat > "\$tmp/stdin.c" || exit 1
	n=\$#
	for a; do
		[ "\$a" = - ] && a=\$tmp/stdin.c
		set -- "\$@" "\$a"
	done
	shift "\$n"
	$ZIG cc -target $probe "\$@"
	rc=\$?
	rm -rf "\$tmp"
	exit \$rc
	EOF
	chmod +x "build/$name/cc"
}

# Static libbasu for one target, into build/NAME/prefix.
build_basu() {
	name=$1 family=${2%/*} endian=${2#*/} built="$3"
	# built again when the target or the flags change: build/NAME/basu-built says what it was built for
	if [ -f "build/$name/prefix/lib/libbasu.a" ] && [ "$(cat "build/$name/basu-built" 2>/dev/null)" = "$built" ]; then
		return 0
	fi
	rm -rf "build/$name/prefix" "build/$name/basu"
	# shellcheck disable=SC2086
	cat > "build/$name/cross.ini" <<-EOF
	[binaries]
	c = '$TOP/build/$name/cc'
	ar = $(meson_list $ZIG ar)
	[host_machine]
	system = 'linux'
	cpu_family = '$family'
	cpu = '$family'
	endian = '$endian'
	EOF
	tools/basu.sh "build/$name/prefix" "build/$name/cross.ini" || { echo "$name: basu build failed" >&2; return 1; }
	echo "$built" > "build/$name/basu-built"
}

want=" ${*:-all} "
rm -f build/failed
echo "$TARGETS" | while read -r name target meson flags; do
	[ -n "$name" ] || continue
	case "$want" in *" all "* | *" $name "*) ;; *) continue ;; esac
	mkdir -p "build/$name"
	out=dist/btconsole-linux-$name
	# zig 0.14 and later call the soft-float mips targets -musleabi; earlier ones -musl
	case $target in
	mips*-linux-musl)
		# shellcheck disable=SC2086
		printf '#include <stdio.h>\nint main(void) { return 0; }\n' | $ZIG cc -target "$target" $flags -x c -fsyntax-only - 2>/dev/null ||
			target=${target}eabi ;;
	esac
	# shellcheck disable=SC2086
	make_cc "$name" "$target" $flags || { echo "$name: FAILED (compiler wrapper)" >&2; echo "$name" >> build/failed; continue; }
	if build_basu "$name" "$meson" "$target $flags" &&
	   make -s clean &&
	   make -s BASU="$TOP/build/$name/prefix" VERSION="$VERSION" CC="$TOP/build/$name/cc" \
		CFLAGS="-Os -fPIE -fstack-protector-strong -Wno-unused-command-line-argument ${WERROR:+-Werror}" \
		LDFLAGS="-static-pie -s" >/dev/null; then
		mv btconsole "$out"
		printf '%-12s %8s bytes  %s\n' "$name" "$(wc -c < "$out")" "$target $flags"
	else
		echo "$name: FAILED ($target $flags)" >&2
		echo "$name" >> build/failed
	fi
done
make -s clean

# The Windows client: Winsock (RFCOMM), the Bluetooth GATT and SetupAPI functions (LE) and the
# Universal C Runtime (Windows 10 and later); the key login's C (clientauth.c and what it uses), BCrypt for
# its random numbers
for name in win-x86_64 win-aarch64; do
	case "$want" in *" all "* | *" $name "*) ;; *) continue ;; esac
	target=${name#win-}-windows-gnu
	out=dist/btconsole-windows-${name#win-}.exe
	# shellcheck disable=SC2086
	if $ZIG cc -target "$target" -Os -s -Wall -Wextra ${WERROR:+-Werror} -DVERSION="\"$VERSION\"" \
		-o "$out" windows/btconsole.c windows/forward.c windows/gatt.c windows/wincon.c src/term.c \
		src/linkreport.c src/telnet.c src/clientauth.c src/sshagent.c src/sshkey.c src/sha256.c src/uecc.c \
		src/vendor/monocypher/monocypher.c src/vendor/monocypher/monocypher-ed25519.c \
		-lws2_32 -lsetupapi -lbluetoothapis -lcfgmgr32 -lshell32 -lbcrypt; then
		rm -f "${out%.exe}.pdb"
		printf '%-11s %6s bytes  %s\n' "$name" "$(wc -c < "$out")" "$target"
	else
		echo "$name: FAILED ($target)" >&2
		echo "$name" >> build/failed
	fi
done
if [ -s build/failed ]; then
	exit 1
fi
