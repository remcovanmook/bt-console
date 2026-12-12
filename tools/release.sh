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
#   btconsole-linux-ARCH.sh        Linux self-installers: the static binaries (btconsole and
#                                  bleconsole), the service files and the configuration file
#   btconsole-macos.sh             the macOS clients, as a self-installer (with --macos)
#   btconsole-windows-ARCH.exe     the Windows clients (x64, arm64),
#   bleconsole-windows-ARCH.exe    and
#   btconsole-windows-install.ps1  what installs them for the user
#   btconsole_*.deb, *.rpm, *.apk  packages
#   btconsole-VERSION-src.tar.gz, basu-TAG-src.tar.gz, SHA256SUMS
#
#   ZIG, BASU_SRC, BASU_TAG, BASU_URL   as for tools/cross-build.sh
#   NFPM                      nfpm command (default: nfpm)
#   HEXEC_SRC                 hexec checkout (default: build/hexec-src, fetched at HEXEC_REF)
#   BASE_URL                  where the files are downloaded from (default: this repository's
#                             GitHub release for the tag); for testing
#   ALLOW_DIRTY=1             build from a tree with uncommitted changes
set -eu

NFPM=${NFPM:-nfpm}
HEXEC_URL=${HEXEC_URL:-https://github.com/remcovanmook/hexec}
HEXEC_REF=${HEXEC_REF:-7df6d7d}
BASU_TAG=${BASU_TAG:-v0.2.1}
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
export BASU_SRC BASU_TAG BASU_URL

[ -z "$(git status --porcelain)" ] || [ -n "${ALLOW_DIRTY:-}" ] || die "uncommitted changes (ALLOW_DIRTY=1 to build anyway)"
command -v "$NFPM" >/dev/null || die "nfpm not found (NFPM=...)"
VERSION=$(git describe --tags --always --dirty)
tag=$(git describe --tags --exact-match 2>/dev/null || true)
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
VERSION=$VERSION WERROR=1 tools/cross-build.sh >&2

# ---- what every self-installer and package holds -----------------------------------------------
c=$stage/common
mkdir -p "$c/doc/licenses"
cp -R init/* "$c/"
cp README.md LICENSE "$c/doc/"
cp "$BASU_SRC/LICENSE.LGPL2.1" "$c/doc/licenses/basu-LICENSE.LGPL2.1"
# zig env: JSON from older zigs, ZON (.lib_dir = "...", relative to here) from newer ones
zig_lib=$(${ZIG:-zig} env | sed -n -e 's/.*"lib_dir": *"\([^"]*\)".*/\1/p' -e 's/.*\.lib_dir = "\([^"]*\)".*/\1/p')
[ -f "$zig_lib/libc/musl/COPYRIGHT" ] || die "musl's COPYRIGHT not found under zig's lib_dir ($zig_lib)"
cp "$zig_lib/libc/musl/COPYRIGHT" "$c/doc/licenses/musl-COPYRIGHT"
cat > "$c/doc/licenses/README" <<-EOF
	btconsole and bleconsole are GPL-2.0-or-later (../LICENSE). The binaries are statically linked with:
	  basu $BASU_TAG (sd-bus without systemd), LGPL-2.1: basu-LICENSE.LGPL2.1
	  musl libc, MIT: musl-COPYRIGHT
	The source of both btconsole and basu is published with each release.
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

# Go-style architecture for nfpm, and the package formats that have a distribution for it
pkg_arch() {
	case $1 in
	x86_64) echo "amd64 deb rpm apk" ;;
	i386) echo "386 deb rpm apk" ;;
	aarch64) echo "arm64 deb rpm apk" ;;
	armv7) echo "arm7 rpm apk" ;;
	armv6) echo "arm6 deb apk" ;;	# Debian armhf and Raspberry Pi OS (armv6) alike
	riscv64) echo "riscv64 deb rpm apk" ;;
	ppc64le) echo "ppc64le deb rpm apk" ;;
	*) echo "" ;;			# mips, mipsel: OpenWrt, through the self-installer
	esac
}

# ---- Linux: a self-installer and packages per architecture ------------------------------------
for bin in dist/btconsole-linux-*; do
	arch=${bin#dist/btconsole-linux-}
	s=$stage/$arch
	cp -R "$c" "$s"
	cp "$bin" "$s/btconsole"
	cp "dist/bleconsole-linux-$arch" "$s/bleconsole"
	chmod 755 "$s/btconsole" "$s/bleconsole"
	tar -C "$s" --owner=0 --group=0 --numeric-owner --sort=name -cf - . | gzip -9n > "$stage/$arch.tar.gz"
	self_installer "$arch" "$stage/$arch.tar.gz" "$out/btconsole-linux-$arch.sh"

	set -- $(pkg_arch "$arch")
	[ $# -gt 0 ] || continue
	goarch=$1
	shift
	p=$stage/pkg-$arch	# package layout: /usr/bin/btconsole, /usr/bin/bleconsole
	cp -R "$s" "$p"
	sed -i 's|@PREFIX@|/usr|g' "$p/systemd/"*.service
	sed -i 's|/usr/local/bin/b\([tl]\)econsole|/usr/bin/b\1econsole|g' "$p/sysvinit/"* "$p/openrc/"*
	mkdir -p "$p/scripts"
	cp packaging/postinstall.sh packaging/preremove.sh "$p/scripts/"
	for fmt; do
		(cd "$p" && ARCH=$goarch VERSION=$pkgver${pkgmeta:++$pkgmeta} \
			"$NFPM" package -f "$TOP/packaging/nfpm.yaml" -p "$fmt" -t "$out/" >/dev/null)
	done
done

# ---- Windows: the clients and the script that installs them ------------------------------------
for b in btconsole bleconsole; do
	cp dist/$b-windows-x86_64.exe "$out/$b-windows-x64.exe"
	cp dist/$b-windows-aarch64.exe "$out/$b-windows-arm64.exe"
done
sum() { sha256sum "$out/$1" | cut -d' ' -f1; }
sed -e "s|@VERSION@|$VERSION|g" \
    -e "s|@URL_X64@|$BASE_URL/btconsole-windows-x64.exe|" -e "s|@SUM_X64@|$(sum btconsole-windows-x64.exe)|" \
    -e "s|@URL_ARM64@|$BASE_URL/btconsole-windows-arm64.exe|" -e "s|@SUM_ARM64@|$(sum btconsole-windows-arm64.exe)|" \
    -e "s|@BLE_URL_X64@|$BASE_URL/bleconsole-windows-x64.exe|" -e "s|@BLE_SUM_X64@|$(sum bleconsole-windows-x64.exe)|" \
    -e "s|@BLE_URL_ARM64@|$BASE_URL/bleconsole-windows-arm64.exe|" -e "s|@BLE_SUM_ARM64@|$(sum bleconsole-windows-arm64.exe)|" \
    packaging/windows-install.ps1 > "$out/btconsole-windows-install.ps1"
! grep -q '@[A-Z0-9_]*@' "$out/btconsole-windows-install.ps1" || die "windows-install.ps1: a value wasn't filled in"

# ---- macOS: the clients, built on a Mac -----------------------------------------------------------
[ -z "$macos" ] || self_installer macos "$macos" "$out/btconsole-macos.sh"

# ---- source ------------------------------------------------------------------------------------
git archive --prefix="btconsole-$VERSION/" HEAD | gzip -9n > "$out/btconsole-$VERSION-src.tar.gz"
git -C "$BASU_SRC" archive --prefix="basu-$BASU_TAG/" "$BASU_TAG" | gzip -9n > "$out/basu-$BASU_TAG-src.tar.gz"

# ---- btconsole-install.ps1: hexec, with this release's installers pinned -----------------------
if [ ! -d "$HEXEC_SRC" ]; then
	git clone -q "$HEXEC_URL" "$HEXEC_SRC"
fi
git -C "$HEXEC_SRC" -c advice.detachedHead=false checkout -q "$HEXEC_REF" 2>/dev/null ||
	{ git -C "$HEXEC_SRC" fetch -q origin && git -C "$HEXEC_SRC" -c advice.detachedHead=false checkout -q "$HEXEC_REF"; }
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
	Linux/riscv64) $(pick btconsole-linux-riscv64.sh) ;;
	Linux/ppc64le) $(pick btconsole-linux-ppc64le.sh) ;;
	Linux/mips)	# uname doesn't tell the byte order: /bin/sh's ELF header does
	    case \$(od -An -tx1 -j5 -N1 /bin/sh) in
	    *01*) $(pick btconsole-linux-mipsel.sh) ;;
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
ls -l "$out" | tail -n +2 >&2

notes=$TOP/release/$VERSION.notes
sed -e "s|@REPO@|$repo|g" -e "s|@VERSION@|$VERSION|g" packaging/release-notes.md > "$notes"
if [ $draft = 1 ]; then
	gh release create "$tag" --draft --verify-tag --title "btconsole $tag" --notes-file "$notes" "$out"/*
	say "draft release $tag created: review and publish it on GitHub"
fi
