#!/bin/sh
# Build a btclient release on a Linux build host, into release/btclient-VERSION/.
#
# btclient has its own releases, separate from btconsole's. Its tags are btclient-vX.Y.Z, and
# its GitHub releases are never marked "latest": that mark belongs to btconsole, whose installer
# is downloaded from .../releases/latest/download/.
#
#   btclient/release.sh [--draft]
#     --draft   upload it as a draft GitHub release (needs a btclient-vX.Y.Z tag on HEAD, and gh
#               with write access to the repository)
#
# A release holds the static binaries (btclient-linux-ARCH, from cross-build.sh), SHA256SUMS,
# btclient-licenses.txt, and SHA256SUMS.minisig when MINISIGN_KEY is given.
#
#   ZIG            the zig command (default: zig)
#   ZIG_VERSION    the zig the release is built with; another version is refused
#   MINISIGN_KEY   the minisign secret key that signs SHA256SUMS; the public key is
#                  packaging/minisign.pub
#   ALLOW_DIRTY=1  build from a tree with uncommitted changes
set -eu

ZIG=${ZIG:-zig}
ZIG_VERSION=${ZIG_VERSION:-0.17.1}

say() { printf 'release: %s\n' "$*" >&2; }
die() { say "$@"; exit 1; }

draft=0
while [ $# -gt 0 ]; do
	case $1 in
	--draft) draft=1; shift ;;
	*) die "usage: btclient/release.sh [--draft]" ;;
	esac
done

cd "$(dirname "$0")/.."
TOP=$(pwd)

[ -z "$(git status --porcelain)" ] || [ -n "${ALLOW_DIRTY:-}" ] || die "uncommitted changes (ALLOW_DIRTY=1 to build anyway)"
# shellcheck disable=SC2086
have=$($ZIG version 2>/dev/null || true)
[ "$have" = "$ZIG_VERSION" ] || die "zig is ${have:-not found}, not $ZIG_VERSION (ZIG=..., or ZIG_VERSION=$have to release with it)"
if [ -n "${MINISIGN_KEY:-}" ]; then
	command -v minisign >/dev/null || die "minisign not found, to sign with MINISIGN_KEY"
	[ -f "$MINISIGN_KEY" ] || die "no such file: $MINISIGN_KEY (MINISIGN_KEY)"
	[ -f packaging/minisign.pub ] || die "packaging/minisign.pub is missing"
fi
umask 022
tag=$(git describe --tags --match 'btclient-v[0-9]*' --exact-match 2>/dev/null || true)
name=$(git describe --tags --match 'btclient-v[0-9]*' --always --dirty)
case $name in btclient-*) ;; *) name=btclient-$name ;; esac
VERSION=${name#btclient-}
[ $draft = 0 ] || [ -n "$tag" ] || die "--draft needs a btclient-vX.Y.Z tag on HEAD"
repo=$(git remote get-url origin | sed -e 's#^git@github.com:##' -e 's#^https://github.com/##' -e 's#\.git$##')

out=$TOP/release/$name
rm -rf "$out" btclient/dist
mkdir -p "$out"
say "btclient $VERSION, into release/$name"

VERSION=$VERSION WERROR=1 ZIG=$ZIG btclient/cross-build.sh >&2
cp btclient/dist/btclient-linux-* "$out/"
chmod 755 "$out"/btclient-linux-*

# the licences of what the binaries hold
# zig env: JSON from older zigs, ZON (.lib_dir = "...") from newer ones
# shellcheck disable=SC2086
zig_lib=$($ZIG env | sed -n -e 's/.*"lib_dir": *"\([^"]*\)".*/\1/p' -e 's/.*\.lib_dir = "\([^"]*\)".*/\1/p')
[ -f "$zig_lib/libc/musl/COPYRIGHT" ] || die "musl's COPYRIGHT not found under zig's lib_dir ($zig_lib)"
{
	cat <<-EOF
	btclient $VERSION is GPL-2.0-or-later. Its source is the bt-console repository at the tag
	$name: https://github.com/$repo/tree/$name (the licence text is in LICENSE there).

	The binaries are statically linked with:
	  btshare (sharing a Bluetooth adapter), BSD-2-Clause
	  musl libc, MIT
	  Monocypher 4.0.3 (Ed25519), BSD-2-Clause or CC0-1.0
	  micro-ecc 1.1 (P-256), BSD-2-Clause
	Their licences follow.
	EOF
	for f in btclient/btshare-src/LICENSE "$zig_lib/libc/musl/COPYRIGHT" src/vendor/monocypher/LICENCE.md src/vendor/uecc/LICENSE.txt; do
		printf '\n==== %s ====\n\n' "$(basename "$(dirname "$f")")/$(basename "$f")"
		cat "$f"
	done
} > "$out/btclient-licenses.txt"

(cd "$out" && sha256sum -- * > SHA256SUMS)
if [ -n "${MINISIGN_KEY:-}" ]; then
	minisign -S -s "$MINISIGN_KEY" -m "$out/SHA256SUMS" -x "$out/SHA256SUMS.minisig" \
		-t "btclient $VERSION" >&2 || die "minisign: SHA256SUMS wasn't signed"
	minisign -V -q -p packaging/minisign.pub -m "$out/SHA256SUMS" -x "$out/SHA256SUMS.minisig" ||
		die "SHA256SUMS.minisig doesn't check against packaging/minisign.pub: the wrong key?"
else
	say "SHA256SUMS is not signed (MINISIGN_KEY=...)"
fi
ls -l "$out" | tail -n +2 >&2

notes=$TOP/release/$name.notes
sed -e "s|@REPO@|$repo|g" -e "s|@TAG@|$name|g" btclient/release-notes.md > "$notes"
if [ $draft = 1 ]; then
	gh release create "$tag" --draft --verify-tag --latest=false --title "btclient $VERSION" \
		--notes-file "$notes" "$out"/*
	say "draft release $tag created: review it, then publish with: gh release edit $tag --draft=false --latest=false"
fi
