#!/bin/sh
# Build a release on a Linux build host, into release/VERSION/. See docs/BUILDING.md.
#
#   tools/release.sh [--macos FILE] [--draft]
#     --macos FILE   include the macOS client: dist/btconsole-VERSION-macos.tar.gz from
#                    tools/build-macos.sh, run on a Mac at the same commit
#     --draft        upload it as a draft GitHub release (needs a vX.Y.Z tag on HEAD, and gh
#                    with write access to the repository); publishing it is up to you
#
# What a release holds:
#   btconsole-install.ps1          the installer people download: hexec, with this release's
#                                  files below pinned by their sha256. The stable link
#                                  .../releases/latest/download/btconsole-install.ps1 always
#                                  serves the newest release's copy.
#   btconsole-linux-ARCH.sh        Linux self-installers: the static binary, the service files and
#                                  the configuration file, and the man pages
#   btconsole-macos.sh             the macOS client, as a self-installer (with --macos)
#   btconsole-windows-ARCH.exe     the Windows client (x64, arm64), and
#   btconsole-windows-install.ps1  what installs it for the user
#   btconsole_*.deb, *.rpm, *.apk  packages, and for OpenWrt *.ipk (opkg, to 24.10) and *.apk
#                                  (apk-tools 3, 25.12 on), named for its architectures
#   btconsole-VERSION-src.tar.gz, basu-TAG-src.tar.gz, btshare-COMMIT-src.tar.gz (the first
#                                  twelve characters of the commit btclient/btshare.sh names),
#   SHA256SUMS
#   SHA256SUMS.minisig             its signature, when MINISIGN_KEY is given
#
#   ZIG, BASU_SRC, BASU_TAG, BASU_URL   as for tools/cross-build.sh
#   NFPM                      nfpm command (default: nfpm)
#   APK                       apk-tools 3's apk, for OpenWrt's packages (default: apk), run
#                             under fakeroot
#   HEXEC_SRC                 hexec checkout (default: build/hexec-src, fetched at HEXEC_REF)
#   ZIG_VERSION, NFPM_VERSION what the release is built with; another version of either is
#                             refused, unless named here
#   MINISIGN_KEY              the minisign secret key that signs SHA256SUMS (minisign asks its
#                             password); the public key is packaging/minisign.pub
#   BASE_URL                  where the files are downloaded from (default: this repository's
#                             GitHub release for the tag); for testing
#   ALLOW_DIRTY=1             build from a tree with uncommitted changes
set -eu

NFPM=${NFPM:-nfpm}
APK=${APK:-apk}
HEXEC_URL=${HEXEC_URL:-https://github.com/remcovanmook/hexec}
# a commit by its whole hash: what is checked out is checked against it
HEXEC_REF=${HEXEC_REF:-ae37eb3b3a9b4d61ea1db6006b0adc3e449a10fd}
# The compiler and the packager of a release: what CI builds with (.github/workflows/ci.yml,
# docs/BUILDING.md), and the nfpm the packages have been made with so far.
ZIG_VERSION=${ZIG_VERSION:-0.17.1}
NFPM_VERSION=${NFPM_VERSION:-2.49.0}
BASU_TAG=${BASU_TAG:-v0.2.1}
BASU_COMMIT=${BASU_COMMIT-684a41d68cfbb05e38aacb60a8548e21ddfbecdb}	# the commit that tag names, as in tools/basu.sh; empty: any (another BASU_TAG)
BASU_URL=${BASU_URL:-https://git.sr.ht/~emersion/basu}

say() { printf 'release: %s\n' "$*" >&2; }
die() { say "$@"; exit 1; }

draft=0 macos=
while [ $# -gt 0 ]; do
	case $1 in
	--draft) draft=1; shift ;;
	--macos) macos=${2:?--macos needs a file}; shift 2 ;;
	*) die "usage: tools/release.sh [--macos FILE] [--draft]" ;;
	esac
done
[ -z "$macos" ] || macos=$(cd "$(dirname "$macos")" && pwd)/$(basename "$macos")

cd "$(dirname "$0")/.."
TOP=$(pwd)
BASU_SRC=${BASU_SRC:-$TOP/build/basu-src}
HEXEC_SRC=${HEXEC_SRC:-$TOP/build/hexec-src}
export BASU_SRC BASU_TAG BASU_URL BASU_COMMIT

[ -z "$(git status --porcelain)" ] || [ -n "${ALLOW_DIRTY:-}" ] || die "uncommitted changes (ALLOW_DIRTY=1 to build anyway)"
command -v "$NFPM" >/dev/null || die "nfpm not found (NFPM=...)"
# shellcheck disable=SC2086
have=$(${ZIG:-zig} version 2>/dev/null || true)
[ "$have" = "$ZIG_VERSION" ] || die "zig is ${have:-not found}, not $ZIG_VERSION (ZIG=..., or ZIG_VERSION=$have to release with it)"
have=$("$NFPM" --version 2>/dev/null | sed -n 's/^GitVersion: *//p')
[ "$have" = "$NFPM_VERSION" ] || die "nfpm is ${have:-of an unknown version}, not $NFPM_VERSION (NFPM=..., or NFPM_VERSION=$have to release with it)"
if [ -n "${MINISIGN_KEY:-}" ]; then
	command -v minisign >/dev/null || die "minisign not found, to sign with MINISIGN_KEY"
	[ -f "$MINISIGN_KEY" ] || die "no such file: $MINISIGN_KEY (MINISIGN_KEY)"
	[ -f packaging/minisign.pub ] || die "packaging/minisign.pub is missing: the public key of MINISIGN_KEY, for those who check"
fi
"$APK" --version 2>/dev/null | grep -q '^apk-tools 3\.' || die "apk-tools 3 not found (APK=...)"
command -v fakeroot >/dev/null || die "fakeroot not found"
umask 022	# the packages and tarballs take their modes from the files staged here
# btconsole's tags only: btclient's (btclient-vX.Y.Z) are another series, released by btclient/release.sh
VERSION=$(git describe --tags --match 'v[0-9]*' --always --dirty)
tag=$(git describe --tags --match 'v[0-9]*' --exact-match 2>/dev/null || true)
case $tag in
v[0-9]*.*) pkgver=${tag#v} pkgmeta= ;;
*) pkgver=0.0.0 pkgmeta=git$(git rev-parse --short HEAD) ;;
esac
[ $draft = 0 ] || [ -n "$tag" ] || die "--draft needs a vX.Y.Z tag on HEAD"
repo=$(git remote get-url origin | sed -e 's#^git@github.com:##' -e 's#^https://github.com/##' -e 's#\.git$##')
BASE_URL=${BASE_URL:-https://github.com/$repo/releases/download/${tag:-$VERSION}}
if [ -n "$macos" ]; then
	[ -f "$macos" ] || die "no such file: $macos"
	[ "$(basename "$macos")" = "btconsole-$VERSION-macos.tar.gz" ] ||
		die "$(basename "$macos") isn't btconsole-$VERSION-macos.tar.gz: build it at this commit"
fi

out=$TOP/release/$VERSION
stage=$TOP/build/release-stage
rm -rf "$out" "$stage"
mkdir -p "$out" "$stage"
say "btconsole $VERSION (packages $pkgver${pkgmeta:++$pkgmeta}), into release/$VERSION"

# ---- binaries ----------------------------------------------------------------------------------
# basu's source: its licence and its tarball go in the release, even where cross-build.sh finds
# every target's libbasu.a built already and doesn't fetch it
if [ ! -d "$BASU_SRC" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$BASU_TAG" "$BASU_URL" "$BASU_SRC"
fi
# a release's basu is the pinned commit, unchanged: checked here, since with the source in place (as
# now) tools/basu.sh has no fresh clone to check, and with libbasu.a built already it isn't run
have=$(git -C "$BASU_SRC" rev-parse HEAD)
[ -z "$BASU_COMMIT" ] || [ "$have" = "$BASU_COMMIT" ] ||
	die "basu: $BASU_SRC is at $have, not $BASU_COMMIT: remove it to fetch $BASU_TAG again, or name the commit you mean (BASU_COMMIT=, empty for any)"
git -C "$BASU_SRC" diff --quiet HEAD || die "basu: $BASU_SRC has changes of its own: remove it to fetch it again"
# btshare's source, compiled into the daemon (the share backend): the commit btclient/btshare.sh
# names, which checks what it fetched against it. Its licence and its tarball go in the release too.
BTSHARE_SRC=$TOP/btclient/btshare-src
btclient/btshare.sh "$BTSHARE_SRC" >&2
BTSHARE_COMMIT=$(sed -n 's/^BTSHARE_COMMIT=\${BTSHARE_COMMIT:-\([0-9a-f]\{40\}\)}$/\1/p' btclient/btshare.sh)
[ -n "$BTSHARE_COMMIT" ] || die "btshare: no commit found in btclient/btshare.sh"
have=$(git -C "$BTSHARE_SRC" rev-parse HEAD)
[ "$have" = "$BTSHARE_COMMIT" ] || die "btshare: $BTSHARE_SRC is at $have, not $BTSHARE_COMMIT: remove it to fetch it again"
git -C "$BTSHARE_SRC" diff --quiet HEAD || die "btshare: $BTSHARE_SRC has changes of its own: remove it to fetch it again"
btshare_id=$(printf %.12s "$BTSHARE_COMMIT")
VERSION=$VERSION WERROR=1 tools/cross-build.sh >&2

# ---- what every self-installer and package holds -----------------------------------------------
c=$stage/common
mkdir -p "$c/doc/licenses"
cp -R init/* "$c/"
cp README.md LICENSE "$c/doc/"
# the man pages, gzipped, laid out as under /usr/share/man (the packages; the self-installer)
tools/check-man.sh >&2 || die "the man pages don't check out (tools/check-man.sh)"
for f in man/*.[158]; do
	n=${f#man/}
	mkdir -p "$c/man/man${n##*.}"
	gzip -9nc "$f" > "$c/man/man${n##*.}/$n.gz"
done
cp "$BASU_SRC/LICENSE.LGPL2.1" "$c/doc/licenses/basu-LICENSE.LGPL2.1"
cp "$BTSHARE_SRC/LICENSE" "$c/doc/licenses/btshare-LICENSE"
# zig env: JSON from older zigs, ZON (.lib_dir = "...", relative to here) from newer ones
zig_lib=$(${ZIG:-zig} env | sed -n -e 's/.*"lib_dir": *"\([^"]*\)".*/\1/p' -e 's/.*\.lib_dir = "\([^"]*\)".*/\1/p')
[ -f "$zig_lib/libc/musl/COPYRIGHT" ] || die "musl's COPYRIGHT not found under zig's lib_dir ($zig_lib)"
cp "$zig_lib/libc/musl/COPYRIGHT" "$c/doc/licenses/musl-COPYRIGHT"
cp src/vendor/monocypher/LICENCE.md "$c/doc/licenses/monocypher-LICENCE.md"
cp src/vendor/uecc/LICENSE.txt "$c/doc/licenses/micro-ecc-LICENSE.txt"
cat > "$c/doc/licenses/README" <<-EOF
	btconsole is GPL-2.0-or-later (../LICENSE). The binaries are statically linked with:
	  basu $BASU_TAG (sd-bus without systemd), LGPL-2.1: basu-LICENSE.LGPL2.1
	  btshare $btshare_id (programs that share a Bluetooth adapter), BSD-2-Clause: btshare-LICENSE
	  musl libc, MIT: musl-COPYRIGHT
	  Monocypher 4.0.3 (Ed25519), BSD-2-Clause or CC0-1.0: monocypher-LICENCE.md
	  micro-ecc 1.1 (P-256), BSD-2-Clause: micro-ecc-LICENSE.txt
	The source of btconsole, basu and btshare is published with each release.
EOF

# A self-installer: packaging/install.sh with its three values filled in, then the files as a
# tar.gz. The offset field has a fixed width, so filling it in doesn't move the payload.
self_installer() {	# self_installer ARCH TARGZ OUT
	sed -e "s|^VERSION=@VERSION@|VERSION=$VERSION|" -e "s|^ARCH=@ARCH@|ARCH=$1|" \
		-e "s|^PAYLOAD_OFFSET=@OFFSET@|PAYLOAD_OFFSET=0000000000|" packaging/install.sh > "$3.head"
	off=$(printf '%010d' $(($(wc -c < "$3.head") + 1)))
	sed -i "s|^PAYLOAD_OFFSET=0000000000|PAYLOAD_OFFSET=$off|" "$3.head"
	cat "$3.head" "$2" > "$3"
	rm -f "$3.head"
	chmod 755 "$3"
}

# The packages made from each Linux build, a line each: an architecture, and the formats that
# call it that (FMT=NAME where one calls it otherwise). deb, rpm and apk (Alpine) take nfpm's
# Go-style names; ipk (OpenWrt's opkg, to 24.10) and apk3 (OpenWrt's apk-tools 3, 25.12 on)
# OpenWrt's, one package for each OpenWrt architecture the build runs on. A build is made for
# the baseline of what it is packaged for (tools/cross-build.sh).
pkg_arch() {
	case $1 in
	x86_64) echo "amd64 deb rpm apk"; openwrt x86_64 ;;
	i386) echo "386 deb rpm apk"; openwrt i386_pentium4 ;;
	aarch64) echo "arm64 deb rpm apk"
		openwrt aarch64_generic aarch64_cortex-a53 aarch64_cortex-a72 aarch64_cortex-a76 ;;
	armv7) echo "arm7 rpm apk"	# VFPv3-D16, no NEON: every OpenWrt ARMv7 target with an FPU
		openwrt arm_cortex-a5_vfpv4 arm_cortex-a7_neon-vfpv4 arm_cortex-a7_vfpv4 arm_cortex-a8_vfpv3 \
			arm_cortex-a9_neon arm_cortex-a9_vfpv3-d16 arm_cortex-a15_neon-vfpv4 ;;
	armv6) echo "arm6 deb apk"	# Debian armhf and Raspberry Pi OS (armv6) alike
		openwrt arm_arm1176jzf-s_vfp ;;
	armv5) echo "arm5 deb"		# Debian armel; soft-float, so also the ARM targets without an FPU
		openwrt arm_arm926ej-s arm_xscale arm_mpcore arm_cortex-a7 arm_cortex-a9 ;;
	riscv64) echo "riscv64 deb rpm apk"; openwrt riscv64_riscv64 ;;
	ppc64le) echo "ppc64le deb rpm apk" ;;
	# mips32r2 debs: EdgeOS (Debian), on the USG and the EdgeRouters: Octeon is mips, the ER-X mipsel
	mips) echo "mips deb"; openwrt mips_24kc mips_4kec ;;		# ath79, lantiq, realtek
	mipsel) echo "mipsle deb"; openwrt mipsel_24kc mipsel_74kc ;;	# ramips (MT7621, MT76x8)
	mips64) openwrt mips64_octeonplus mips64_mips64r2 ;;	# octeon (EdgeRouter Lite, ER-4/6/12)
	mips64el) echo "mips64le deb"; openwrt mips64el_mips64r2 ;;	# Debian ports; Loongson 3
	powerpc) echo "powerpc deb"			# Debian ports; soft-float, so e500 (SPE) too
		openwrt powerpc_8548 powerpc_464fp ;;
	loongarch64) echo "loong64 deb rpm=loongarch64 apk=loongarch64"; openwrt loongarch64_generic ;;
	esac
}
openwrt() { for a; do echo "$a ipk apk3"; done; }

# OpenWrt 25.12's apk-tools 3 package, laid out as OpenWrt's own: the files, the lists sysupgrade
# keeps the configuration by in lib/apk/packages, and the scripts, post-upgrade with PKG_UPGRADE=1.
openwrt_apk() {	# openwrt_apk STAGE ARCH OUT
	r=$1/apk-root
	l=$r/lib/apk/packages
	mkdir -p "$r/usr/bin" "$r/etc/btconsole" "$r/etc/init.d" "$r/etc/config" "$r/usr/share/btconsole" \
		"$r/usr/share/doc" "$l"
	install -m 755 "$1/btconsole" "$r/usr/bin/btconsole"
	install -m 644 "$1/conf/btconsole.conf" "$r/etc/btconsole/btconsole.conf"
	install -m 755 "$1/openwrt/btconsole.init" "$r/etc/init.d/btconsole"
	install -m 644 "$1/openwrt/btconsole.config" "$r/etc/config/btconsole"
	install -m 755 "$1/openwrt/btconsole.button" "$r/usr/share/btconsole/btconsole.button"
	cp -R "$1/doc" "$r/usr/share/doc/btconsole"
	printf '%s\n' /etc/btconsole/btconsole.conf /etc/config/btconsole > "$l/btconsole.conffiles"
	for f in $(cat "$l/btconsole.conffiles"); do
		echo "$f $(sha256sum "$r$f" | cut -d' ' -f1)"
	done > "$l/btconsole.conffiles_static"
	(cd "$r" && find . ! -type d ! -path './lib/apk/*' | sed 's|^\.||' | sort) > "$l/btconsole.list"
	{ echo '#!/bin/sh'; echo 'export PKG_UPGRADE=1'; sed 1d "$TOP/packaging/postinstall.sh"; } > "$1/post-upgrade"
	case $tag in
	v[0-9]*.*) apkver=$pkgver-r1 ;;
	*) apkver=0.0.0_git$(git log -1 --format=%cd --date=format:%Y%m%d%H%M%S)-r1 ;;
	esac
	fakeroot sh -c 'chown -R 0:0 "$1" && exec "$2" mkpkg --files "$1" --output "$3" \
		--info name:btconsole --info "version:$4" --info "arch:$5" \
		--info "description:Login console over Bluetooth RFCOMM and Bluetooth Low Energy, server and client" \
		--info license:GPL-2.0-or-later --info origin:btconsole \
		--info url:https://github.com/remcovanmook/bt-console \
		--info "maintainer:bt-console <noreply@users.noreply.github.com>" \
		--info depends:kmod-bluetooth \
		--script "post-install:$7" --script "post-upgrade:$6" \
		--script "pre-deinstall:$8"' \
		- "$r" "$APK" "$3" "$apkver" "$2" "$1/post-upgrade" "$TOP/packaging/postinstall.sh" "$TOP/packaging/preremove.sh"
}

# ---- Linux: a self-installer and packages per architecture ------------------------------------
for bin in dist/btconsole-linux-*; do
	arch=${bin#dist/btconsole-linux-}
	s=$stage/$arch
	cp -R "$c" "$s"
	cp "$bin" "$s/btconsole"
	chmod 755 "$s/btconsole"
	tar -C "$s" --owner=0 --group=0 --numeric-owner --sort=name -cf - . | gzip -9n > "$stage/$arch.tar.gz"
	self_installer "$arch" "$stage/$arch.tar.gz" "$out/btconsole-linux-$arch.sh"

	pkg_arch "$arch" > "$stage/pkgs-$arch"
	[ -s "$stage/pkgs-$arch" ] || continue
	p=$stage/pkg-$arch	# package layout: /usr/bin/btconsole
	cp -R "$s" "$p"
	sed -i 's|@PREFIX@|/usr|g' "$p/systemd/"*.service
	sed -i 's|/usr/local/bin/btconsole|/usr/bin/btconsole|g' "$p/sysvinit/"* "$p/openrc/"*
	mkdir -p "$p/scripts"
	cp packaging/postinstall.sh packaging/preremove.sh "$p/scripts/"
	while read -r line; do
		set -- $line
		name=$1
		shift
		for fmt; do
			a=$name
			case $fmt in *=*) a=${fmt#*=} fmt=${fmt%%=*} ;; esac
			if [ "$fmt" = apk3 ]; then
				rm -rf "$p/apk-root"
				openwrt_apk "$p" "$a" "$out/btconsole_${pkgver}${pkgmeta:++$pkgmeta}_$a.apk"
				continue
			fi
			(cd "$p" && ARCH=$a VERSION=$pkgver${pkgmeta:++$pkgmeta} \
				"$NFPM" package -f "$TOP/packaging/nfpm.yaml" -p "$fmt" -t "$out/" >/dev/null)
		done
	done < "$stage/pkgs-$arch"
done

# ---- Windows: the client and the script that installs it --------------------------------------
cp dist/btconsole-windows-x86_64.exe "$out/btconsole-windows-x64.exe"
cp dist/btconsole-windows-aarch64.exe "$out/btconsole-windows-arm64.exe"
sum() { sha256sum "$out/$1" | cut -d' ' -f1; }
sed -e "s|@VERSION@|$VERSION|g" \
    -e "s|@URL_X64@|$BASE_URL/btconsole-windows-x64.exe|" -e "s|@SUM_X64@|$(sum btconsole-windows-x64.exe)|" \
    -e "s|@URL_ARM64@|$BASE_URL/btconsole-windows-arm64.exe|" -e "s|@SUM_ARM64@|$(sum btconsole-windows-arm64.exe)|" \
    packaging/windows-install.ps1 > "$out/btconsole-windows-install.ps1"
! grep -q '@[A-Z0-9_]*@' "$out/btconsole-windows-install.ps1" || die "windows-install.ps1: a value wasn't filled in"

# ---- macOS: the client, built on a Mac -----------------------------------------------------------
[ -z "$macos" ] || self_installer macos "$macos" "$out/btconsole-macos.sh"

# ---- source ------------------------------------------------------------------------------------
git archive --prefix="btconsole-$VERSION/" HEAD | gzip -9n > "$out/btconsole-$VERSION-src.tar.gz"
git -C "$BASU_SRC" archive --prefix="basu-$BASU_TAG/" "$BASU_TAG" | gzip -9n > "$out/basu-$BASU_TAG-src.tar.gz"
git -C "$BTSHARE_SRC" archive --prefix="btshare-$btshare_id/" HEAD | gzip -9n > "$out/btshare-$btshare_id-src.tar.gz"

# ---- btconsole-install.ps1: hexec, with this release's installers pinned -----------------------
if [ ! -d "$HEXEC_SRC" ]; then
	git clone -q "$HEXEC_URL" "$HEXEC_SRC"
fi
git -C "$HEXEC_SRC" -c advice.detachedHead=false checkout -q "$HEXEC_REF" 2>/dev/null ||
	{ git -C "$HEXEC_SRC" fetch -q origin && git -C "$HEXEC_SRC" -c advice.detachedHead=false checkout -q "$HEXEC_REF"; }
have=$(git -C "$HEXEC_SRC" rev-parse HEAD)
[ "$have" = "$HEXEC_REF" ] || die "hexec: HEXEC_REF ($HEXEC_REF) is commit $have: name the commit by its whole hash"
git -C "$HEXEC_SRC" diff --quiet HEAD || die "hexec: $HEXEC_SRC has changes of its own: remove it to fetch it again"
pick() {	# pick FILE: a case branch body
	printf 'DEFAULT_URL=%s/%s DEFAULT_SUM=%s' "$BASE_URL" "$1" "$(sum "$1")"
}
darwin= elsewhere="the server runs on Linux; the client on Linux and Windows"
if [ -n "$macos" ]; then
	darwin="Darwin/*) $(pick btconsole-macos.sh) ;;"
	elsewhere="the server runs on Linux; the client on Linux, macOS and Windows"
fi
cat > "$stage/hexec-defaults" <<-EOF
	# --- btconsole $VERSION: this machine's installer, pinned by its sha256 -----------------
	# Linux: run as root. Options after --, e.g.: sudo bash btconsole-install.ps1 -- --no-start
	DEFAULT_URL= DEFAULT_SUM=
	case \$(uname -s)/\$(uname -m) in
	Linux/x86_64) $(pick btconsole-linux-x86_64.sh) ;;
	Linux/i[3-6]86) $(pick btconsole-linux-i386.sh) ;;
	Linux/aarch64 | Linux/arm64) $(pick btconsole-linux-aarch64.sh) ;;
	Linux/armv7* | Linux/armv8l) $(pick btconsole-linux-armv7.sh) ;;
	Linux/armv6*) $(pick btconsole-linux-armv6.sh) ;;
	Linux/armv5*) $(pick btconsole-linux-armv5.sh) ;;
	Linux/ppc) $(pick btconsole-linux-powerpc.sh) ;;
	Linux/loongarch64) $(pick btconsole-linux-loongarch64.sh) ;;
	Linux/riscv64) $(pick btconsole-linux-riscv64.sh) ;;
	Linux/ppc64le) $(pick btconsole-linux-ppc64le.sh) ;;
	Linux/mips | Linux/mips64)	# uname tells neither the byte order nor the userland's word size:
	    # /bin/sh's ELF header does (class 1 or 2: 32 or 64 bits; data 1 or 2: little or big-endian)
	    case \$(od -An -tx1 -j4 -N2 /bin/sh | tr -d ' \\n') in
	    0101) $(pick btconsole-linux-mipsel.sh) ;;
	    0201) $(pick btconsole-linux-mips64el.sh) ;;
	    0202) $(pick btconsole-linux-mips64.sh) ;;
	    *) $(pick btconsole-linux-mips.sh) ;;
	    esac ;;
	$darwin
	*) [ \$# -gt 0 ] || printf 'btconsole: no build for %s %s; $elsewhere\\n' "\$(uname -s)" "\$(uname -m)" >&2 ;;
	esac
EOF
awk -v q="'" -v defs="$stage/hexec-defaults" -v wurl="$BASE_URL/btconsole-windows-install.ps1" \
    -v wsum="$(sum btconsole-windows-install.ps1)" '
	/^DEFAULT_URL= / && !done { while ((getline l < defs) > 0) print l; skip = 1; next }
	skip && /^DEFAULT_SUM= / { skip = 0; done = 1; next }
	/^\$DefaultUrl = / { print "$DefaultUrl = " q wurl q "        # btconsole: the Windows client installer"; next }
	/^\$DefaultSum = / { print "$DefaultSum = " q wsum q; next }
	{ print }
' "$HEXEC_SRC/portable/hexec.ps1" > "$out/btconsole-install.ps1"
chmod 755 "$out/btconsole-install.ps1"
grep -q "^Linux/x86_64) DEFAULT_URL=" "$out/btconsole-install.ps1" || die "hexec: the DEFAULT_URL line wasn't found"
grep -q "^\\\$DefaultSum = '[0-9a-f]\{64\}'" "$out/btconsole-install.ps1" || die "hexec: the \$DefaultSum line wasn't found"

# ---- checksums -----------------------------------------------------------------------------------
rm -rf "$stage"
(cd "$out" && sha256sum -- * > SHA256SUMS)
# ---- the signature: over the checksums, and so over every file ---------------------------------
if [ -n "${MINISIGN_KEY:-}" ]; then
	minisign -S -s "$MINISIGN_KEY" -m "$out/SHA256SUMS" -x "$out/SHA256SUMS.minisig" \
		-t "btconsole $VERSION" >&2 || die "minisign: SHA256SUMS wasn't signed"
	minisign -V -q -p packaging/minisign.pub -m "$out/SHA256SUMS" -x "$out/SHA256SUMS.minisig" ||
		die "SHA256SUMS.minisig doesn't check against packaging/minisign.pub: the wrong key?"
else
	say "SHA256SUMS is not signed (MINISIGN_KEY=...)"
fi
ls -l "$out" | tail -n +2 >&2

notes=$TOP/release/$VERSION.notes
sed -e "s|@REPO@|$repo|g" -e "s|@VERSION@|$VERSION|g" packaging/release-notes.md > "$notes"
if [ -f "$out/SHA256SUMS.minisig" ]; then
	cat >> "$notes" <<-EOF

	## Check it

	\`SHA256SUMS\` lists every file here, and \`SHA256SUMS.minisig\` is its [minisign](https://jedisct1.github.io/minisign/) signature. The public key is [\`packaging/minisign.pub\`](https://github.com/$repo/blob/main/packaging/minisign.pub) in the repository:

	\`\`\`bash
	minisign -V -p minisign.pub -m SHA256SUMS && sha256sum -c --ignore-missing SHA256SUMS
	\`\`\`
	EOF
fi
if [ $draft = 1 ]; then
	gh release create "$tag" --draft --verify-tag --title "btconsole $tag" --notes-file "$notes" "$out"/*
	say "draft release $tag created: review and publish it on GitHub"
fi
