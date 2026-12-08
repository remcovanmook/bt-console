#!/bin/sh
# The macOS clients (btconsole and bleconsole) for a release, on a Mac (Xcode command line tools): a universal binary
# each (Apple silicon and Intel, macOS 12 and later), ad-hoc signed, in
#   dist/btconsole-VERSION-macos.tar.gz
# Copy that to the Linux build host and pass it to tools/release.sh --macos FILE. Both have to
# be built at the same commit (the version is part of the name).
set -eu
cd "$(dirname "$0")/.."
[ "$(uname -s)" = Darwin ] || { echo "build-macos: this runs on a Mac" >&2; exit 1; }
VERSION=$(git describe --tags --always --dirty)
make -s -C macos clean
make -s -C macos universal VERSION="$VERSION" >/dev/null
stage=$(mktemp -d "${TMPDIR:-/tmp}/btconsole-macos.XXXXXX")
trap 'rm -rf "$stage"' EXIT INT TERM
mkdir -p "$stage/doc" dist
cp macos/btconsole macos/bleconsole "$stage/"
cp README.md LICENSE "$stage/doc/"
out=dist/btconsole-$VERSION-macos.tar.gz
COPYFILE_DISABLE=1 tar -C "$stage" --uid 0 --gid 0 --uname root --gname wheel -czf "$out" btconsole bleconsole doc
make -s -C macos clean
echo "$out: $(wc -c < "$out" | tr -d ' ') bytes, $(lipo -archs "$stage/btconsole"), $("$stage/btconsole" --version), $("$stage/bleconsole" --version)"
