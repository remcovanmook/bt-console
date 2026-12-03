#!/bin/sh
# Build a release on a Linux build host, into release/VERSION/:
#
#   btconsole-install.ps1                one file for every platform (hexec): picks the right
#                                        installer below, checks its sha256, runs it
#   btconsole-VERSION-linux-ARCH.sh      self-installer: static binary and service files for
#                                        systemd, procd, OpenRC, runit and sysvinit
#   btconsole-VERSION-linux-ARCH.tar.gz  the same files, as a plain archive
#   btconsole_*.deb, *.rpm, *.apk        packages (nfpm)
#   btconsole-VERSION-windows-ARCH.exe   the Windows client (x64, arm64)
#   btconsole-VERSION-windows-install.ps1    installs it for the user, checking its sha256
#   btconsole-VERSION-macos.sh, .tar.gz  the macOS client (with --macos)
#   btconsole-VERSION-src.tar.gz, basu-TAG-src.tar.gz    the corresponding source
#   SHA256SUMS
#
#   tools/release.sh [--macos FILE] [--draft]
#     --macos FILE   include the macOS client: btconsole-VERSION-macos.tar.gz from
#                    tools/build-macos.sh, run on a Mac at the same commit
#     --draft        upload it all as a draft GitHub release (needs a vX.Y.Z tag on HEAD, and
#                    gh logged in); publishing the draft is up to you
#
#   ZIG, BASU_SRC, BASU_TAG     as for tools/cross-build.sh
#   NFPM                        nfpm command (default: nfpm)
#   HEXEC_SRC                   hexec checkout (default: build/hexec-src, fetched at HEXEC_REF)
#   BASE_URL                    where the files will be downloaded from (default: this
#                               repository's GitHub release for the tag); for testing
#   ALLOW_DIRTY=1               build from a tree with uncommitted changes
set -eu

NFPM=${NFPM:-nfpm}
HEXEC_URL=${HEXEC_URL:-https://github.com/remcovanmook/hexec}
HEXEC_REF=${HEXEC_REF:-7df6d7d}
BASU_TAG=${BASU_TAG:-v0.2.1}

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
export BASU_SRC BASU_TAG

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

out=$TOP/release/$VERSION
if [ -n "$macos" ]; then
	[ -f "$macos" ] || die "no such file: $macos"
	[ "$(basename "$macos")" = "btconsole-$VERSION-macos.tar.gz" ] ||
		die "$(basename "$macos") isn't btconsole-$VERSION-macos.tar.gz: build it at this commit"
fi
stage=$out/.stage
rm -rf "$out"
mkdir -p "$stage"
say "btconsole $VERSION (packages $pkgver${pkgmeta:++$pkgmeta}), into release/$VERSION"

# ---- binaries --------------------------------------------------------------------------------
VERSION=$VERSION WERROR=1 tools/cross-build.sh >&2

# ---- what goes into every archive, self-installer and package -----------------------------------
c=$stage/common
mkdir -p "$c/default" "$c/doc/licenses"
cp -R systemd sysvinit openrc runit openwrt "$c/"
cp packaging/btconsole.default "$c/default/btconsole"
cp README.md DESIGN.md LICENSE "$c/doc/"
cp "$BASU_SRC/LICENSE.LGPL2.1" "$c/doc/licenses/basu-LICENSE.LGPL2.1"
zig_lib=$(${ZIG:-zig} env | sed -n 's/.*"lib_dir": *"\([^"]*\)".*/\1/p')
cp "$zig_lib/libc/musl/COPYRIGHT" "$c/doc/licenses/musl-COPYRIGHT"
cat > "$c/doc/licenses/README" <<-EOF
	btconsole is GPL-2.0-or-later (../LICENSE). The binary is statically linked with:
	  basu $BASU_TAG (sd-bus without systemd), LGPL-2.1: basu-LICENSE.LGPL2.1
	  musl libc, MIT: musl-COPYRIGHT
	The source of both btconsole and basu is published with each release.
EOF

tarball() {	# tarball DIR FILE: reproducible-ish, owned by root
	tar -C "$1" --owner=0 --group=0 --numeric-owner --sort=name -cf - . | gzip -9n > "$2"
}

# The self-installer: tools/install.sh with its three values filled in, then the tar.gz. The
# offset field has a fixed width, so filling it in doesn't move the payload.
self_installer() {	# self_installer ARCH TARGZ OUT
	sed -e "s|^VERSION=@VERSION@|VERSION=$VERSION|" -e "s|^ARCH=@ARCH@|ARCH=$1|" \
		-e "s|^PAYLOAD_OFFSET=@OFFSET@|PAYLOAD_OFFSET=0000000000|" tools/install.sh > "$3.head"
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

for bin in dist/btconsole-linux-*; do
	arch=${bin#dist/btconsole-linux-}
	s=$stage/$arch
	cp -R "$c" "$s"
	cp "$bin" "$s/btconsole"
	chmod 755 "$s/btconsole"
	tarball "$s" "$out/btconsole-$VERSION-linux-$arch.tar.gz"
	self_installer "$arch" "$out/btconsole-$VERSION-linux-$arch.tar.gz" "$out/btconsole-$VERSION-linux-$arch.sh"

	set -- $(pkg_arch "$arch")
	[ $# -gt 0 ] || continue
	goarch=$1
	shift
	# package layout: /usr/bin/btconsole
	p=$stage/pkg-$arch
	cp -R "$s" "$p"
	sed -i 's|@PREFIX@|/usr|g' "$p/systemd/"*.service
	sed -i 's|/usr/local/bin/btconsole|/usr/bin/btconsole|g' "$p/sysvinit/"* "$p/openrc/btconsole" "$p/openrc/btconsole-pairing"
	mkdir -p "$p/scripts"
	cp packaging/postinstall.sh packaging/preremove.sh "$p/scripts/"
	for fmt; do
		(cd "$p" && ARCH=$goarch VERSION=$pkgver${pkgmeta:++$pkgmeta} \
			"$NFPM" package -f "$TOP/packaging/nfpm.yaml" -p "$fmt" -t "$out/" >/dev/null)
	done
done

# ---- the Windows client --------------------------------------------------------------------
for a in x64:x86_64 arm64:aarch64; do
	cp "dist/btconsole-windows-${a#*:}.exe" "$out/btconsole-$VERSION-windows-${a%:*}.exe"
done
wsum() { sha256sum "$out/btconsole-$VERSION-windows-$1.exe" | cut -d' ' -f1; }
sed -e "s|@VERSION@|$VERSION|g" \
    -e "s|@URL_X64@|$BASE_URL/btconsole-$VERSION-windows-x64.exe|" -e "s|@SUM_X64@|$(wsum x64)|" \
    -e "s|@URL_ARM64@|$BASE_URL/btconsole-$VERSION-windows-arm64.exe|" -e "s|@SUM_ARM64@|$(wsum arm64)|" \
    packaging/windows-install.ps1 > "$out/btconsole-$VERSION-windows-install.ps1"
! grep -q '@[A-Z0-9_]*@' "$out/btconsole-$VERSION-windows-install.ps1" || die "windows-install.ps1: a value wasn't filled in"

# ---- the macOS client (built on a Mac: tools/build-macos.sh) --------------------------------
if [ -n "$macos" ]; then
	cp "$macos" "$out/"
	self_installer macos "$macos" "$out/btconsole-$VERSION-macos.sh"
fi

# ---- source ------------------------------------------------------------------------------------
git archive --prefix="btconsole-$VERSION/" HEAD | gzip -9n > "$out/btconsole-$VERSION-src.tar.gz"
git -C "$BASU_SRC" archive --prefix="basu-$BASU_TAG/" "$BASU_TAG" | gzip -9n > "$out/basu-$BASU_TAG-src.tar.gz"

# ---- btconsole-install.ps1: hexec, with this release's self-installers pinned ----------------
if [ ! -d "$HEXEC_SRC" ]; then
	git clone -q "$HEXEC_URL" "$HEXEC_SRC"
fi
git -C "$HEXEC_SRC" -c advice.detachedHead=false checkout -q "$HEXEC_REF" 2>/dev/null ||
	{ git -C "$HEXEC_SRC" fetch -q origin && git -C "$HEXEC_SRC" -c advice.detachedHead=false checkout -q "$HEXEC_REF"; }
sum() { sha256sum "$out/btconsole-$VERSION-$1" | cut -d' ' -f1; }
pick() {	# pick ARCH: the case branch body
	printf 'DEFAULT_URL=%s/btconsole-%s-linux-%s.sh DEFAULT_SUM=%s' "$BASE_URL" "$VERSION" "$1" "$(sum "linux-$1.sh")"
}
if [ -n "$macos" ]; then
	darwin="Darwin/*) DEFAULT_URL=$BASE_URL/btconsole-$VERSION-macos.sh DEFAULT_SUM=$(sum macos.sh) ;;"
	elsewhere="the server runs on Linux, the client on Linux, macOS and Windows"
else
	darwin=
	elsewhere="the server runs on Linux; for the macOS client, build macos/ from source"
fi
{
	cat <<-EOF
	# --- btconsole $VERSION: this machine's self-installer, pinned by its sha256 -------------
	# Linux: run as root. Options after --, e.g.: sudo bash btconsole-install.ps1 -- --no-start
	DEFAULT_URL= DEFAULT_SUM=
	case \$(uname -s)/\$(uname -m) in
	Linux/x86_64) $(pick x86_64) ;;
	Linux/i[3-6]86) $(pick i386) ;;
	Linux/aarch64 | Linux/arm64) $(pick aarch64) ;;
	Linux/armv7* | Linux/armv8l) $(pick armv7) ;;
	Linux/armv6*) $(pick armv6) ;;
	Linux/riscv64) $(pick riscv64) ;;
	Linux/ppc64le) $(pick ppc64le) ;;
	Linux/mips)	# uname doesn't tell the byte order: /bin/sh's ELF header does
	    case \$(od -An -tx1 -j5 -N1 /bin/sh) in
	    *01*) $(pick mipsel) ;;
	    *) $(pick mips) ;;
	    esac ;;
	$darwin
	*) [ \$# -gt 0 ] || printf 'btconsole: no build for %s %s; $elsewhere\\n' "\$(uname -s)" "\$(uname -m)" >&2 ;;
	esac
	EOF
} > "$stage/hexec-defaults"
awk -v q="'" -v defs="$stage/hexec-defaults" -v wurl="$BASE_URL/btconsole-$VERSION-windows-install.ps1" \
    -v wsum="$(sum windows-install.ps1)" '
	/^DEFAULT_URL= / && !done { while ((getline l < defs) > 0) print l; skip = 1; next }
	skip && /^DEFAULT_SUM= / { skip = 0; done = 1; next }
	/^\$DefaultUrl = / { print "$DefaultUrl = " q wurl q "        # btconsole: the Windows client installer"; next }
	/^\$DefaultSum = / { print "$DefaultSum = " q wsum q; next }
	{ print }
' "$HEXEC_SRC/portable/hexec.ps1" > "$out/btconsole-install.ps1"
chmod 755 "$out/btconsole-install.ps1"
grep -q "^Linux/x86_64) DEFAULT_URL=" "$out/btconsole-install.ps1" || die "hexec: the DEFAULT_URL line wasn't found"
grep -q "^\\\$DefaultSum = '[0-9a-f]\{64\}'" "$out/btconsole-install.ps1" || die "hexec: the \$DefaultSum line wasn't found"

# ---- checksums ---------------------------------------------------------------------------------
rm -rf "$stage"
(cd "$out" && sha256sum -- * > SHA256SUMS)
ls -l "$out" | tail -n +2 >&2

if [ $draft = 1 ]; then
	cat > "$out.notes" <<-EOF
	## Install

	**Linux, macOS and Windows:** one file, which fetches the installer for this machine and
	checks it against the sha256 it carries before running it:

	    sudo bash btconsole-install.ps1      # Linux: the server and client
	    bash btconsole-install.ps1           # macOS: the client (asks for sudo to write /usr/local/bin)
	    pwsh btconsole-install.ps1           # Windows (PowerShell 7): the client, for this user

	On Windows without PowerShell 7, run btconsole-$VERSION-windows-install.ps1 instead:
	\`powershell -ExecutionPolicy Bypass -File btconsole-$VERSION-windows-install.ps1\`.

	Its own sha256 is in SHA256SUMS. Options for the installer go after \`--\`
	(\`-- --no-start\`, \`-- --sdp\`, \`-- --uninstall\`).

	**Busybox systems (OpenWrt, Alpine):** fetch \`btconsole-$VERSION-linux-ARCH.sh\` and
	SHA256SUMS, then \`sha256sum -c SHA256SUMS --ignore-missing && sh btconsole-$VERSION-linux-ARCH.sh\`.

	**Packages:** \`apt install ./btconsole_*.deb\`, \`dnf install ./btconsole-*.rpm\`,
	\`apk add --allow-untrusted ./btconsole_*.apk\`.

	The binaries are static (musl, with basu linked in); their source is attached.
	EOF
	gh release create "$tag" --draft --verify-tag --title "btconsole $tag" --notes-file "$out.notes" \
		"$out"/*
	rm -f "$out.notes"
	say "draft release $tag created: review and publish it on GitHub"
fi
