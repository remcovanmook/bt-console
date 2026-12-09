#!/bin/sh
# Static musl builds of btconsole, bleconsole and minigatt for many architectures, cross-compiled with zig.
# Binaries land in dist/. They need nothing at runtime but the kernel's Bluetooth support and bluetoothd,
# or minigatt in its place.
#
#   tools/cross-build.sh [NAME ...]      default: all of them
#   ZIG="python3 -m ziglang" tools/cross-build.sh aarch64
#
# Also the Windows clients (windows/), as dist/btconsole-windows-ARCH.exe and
# dist/bleconsole-windows-ARCH.exe: the names win-x86_64 and win-aarch64.
#
#   ZIG     the zig command (default: zig); "pip install ziglang" provides "python3 -m ziglang"
#   DBUS    basu (default): every feature, with basu (sd-bus without systemd) linked in statically,
#           built here from BASU_SRC (fetched at BASU_TAG if missing). Needs meson, ninja and gperf.
#           0: no D-Bus features (no pairing mode, btconsole devices or name lookup), half the size.
set -eu

ZIG=${ZIG:-zig}
DBUS=${DBUS:-basu}
VERSION=${VERSION:-$(git describe --tags --always --dirty 2>/dev/null || echo 0.1)}
BASU_URL=${BASU_URL:-https://git.sr.ht/~emersion/basu}
BASU_TAG=${BASU_TAG:-v0.2.1}

# name     zig target              meson cpu_family/endian   extra flags
TARGETS='
x86_64   x86_64-linux-musl        x86_64/little
i386     x86-linux-musl           x86/little
aarch64  aarch64-linux-musl       aarch64/little
armv7    arm-linux-musleabihf     arm/little       -mcpu=generic+v7a
armv6    arm-linux-musleabihf     arm/little       -mcpu=arm1176jzf_s
riscv64  riscv64-linux-musl       riscv64/little
mips     mips-linux-musl          mips/big         -mcpu=mips32r2 -msoft-float
mipsel   mipsel-linux-musl        mips/little      -mcpu=mips32r2 -msoft-float
ppc64le  powerpc64le-linux-musl   ppc64/little
'

cd "$(dirname "$0")/.."
TOP=$(pwd)
BASU_SRC=${BASU_SRC:-$TOP/build/basu-src}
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
make_cc() {
	name=$1 target=$2
	shift 2
	case $target in
	x86-*) probe="x86_64-${target#x86-} -m32" ;;
	*) probe=$target ;;
	esac
	cat > "build/$name/cc" <<-EOF
	#!/bin/sh
	pp= stdin=
	for a; do
		case "\$a" in
		-Wl,--version) echo "LLD 18.1.6 (compatible with GNU linkers)"; exit 0 ;;
		-E) pp=1 ;;
		-) stdin=1 ;;
		esac
	done
	[ -n "\$pp" ] || exec $ZIG cc -target $target $* "\$@"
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
	name=$1 family=${2%/*} endian=${2#*/}
	prefix=$TOP/build/$name/prefix
	[ -f "$prefix/lib/libbasu.a" ] && return 0
	if [ ! -d "$BASU_SRC" ]; then
		git -c advice.detachedHead=false clone -q --depth 1 --branch "$BASU_TAG" "$BASU_URL" "$BASU_SRC"
	fi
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
	rm -rf "build/$name/basu"
	meson setup "build/$name/basu" "$BASU_SRC" --cross-file "build/$name/cross.ini" \
		--prefix "$prefix" --libdir lib -Ddefault_library=static -Dbuildtype=minsize \
		-Dlibcap=disabled -Daudit=disabled > "build/$name/basu.log" 2>&1 &&
	ninja -C "build/$name/basu" install >> "build/$name/basu.log" 2>&1 ||
		{ echo "$name: basu build failed; see build/$name/basu.log" >&2; tail -5 "build/$name/basu.log" >&2; return 1; }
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
	make_cc "$name" "$target" $flags
	if { [ "$DBUS" != basu ] || build_basu "$name" "$meson"; } &&
	   make -s clean &&
	   PKG_CONFIG_LIBDIR=$TOP/build/$name/prefix/lib/pkgconfig \
	   make -s DBUS="$DBUS" VERSION="$VERSION" CC="$TOP/build/$name/cc" \
		CFLAGS="-Os ${WERROR:+-Werror}" LDFLAGS="-static -s" >/dev/null; then
		mv btconsole "$out"
		mv bleconsole "dist/bleconsole-linux-$name"
		mv minigatt "dist/minigatt-linux-$name"
		printf '%-9s %8s + %8s + %8s bytes  %s\n' "$name" "$(wc -c < "$out")" "$(wc -c < "dist/bleconsole-linux-$name")" \
			"$(wc -c < "dist/minigatt-linux-$name")" "$target $flags"
	else
		echo "$name: FAILED ($target $flags)" >&2
		echo "$name" >> build/failed
	fi
done
make -s clean

# The Windows clients: Winsock (btconsole), the Bluetooth GATT and SetupAPI functions (bleconsole)
# and the Universal C Runtime (Windows 10 and later)
for name in win-x86_64 win-aarch64; do
	case "$want" in *" all "* | *" $name "*) ;; *) continue ;; esac
	target=${name#win-}-windows-gnu
	out=dist/btconsole-windows-${name#win-}.exe
	ble=dist/bleconsole-windows-${name#win-}.exe
	# shellcheck disable=SC2086
	if $ZIG cc -target "$target" -Os -s -Wall -Wextra ${WERROR:+-Werror} -DVERSION="\"$VERSION\"" \
		-o "$out" windows/btconsole.c windows/wincon.c src/term.c src/linkreport.c -lws2_32 &&
	   $ZIG cc -target "$target" -Os -s -Wall -Wextra ${WERROR:+-Werror} -DVERSION="\"$VERSION\"" \
		-o "$ble" windows/bleconsole.c windows/wincon.c src/term.c src/linkreport.c src/telnet.c \
		-lsetupapi -lbluetoothapis -lcfgmgr32; then
		rm -f "${out%.exe}.pdb" "${ble%.exe}.pdb"
		printf '%-11s %6s + %6s bytes  %s\n' "$name" "$(wc -c < "$out")" "$(wc -c < "$ble")" "$target"
	else
		echo "$name: FAILED ($target)" >&2
		echo "$name" >> build/failed
	fi
done
if [ -s build/failed ]; then
	exit 1
fi
