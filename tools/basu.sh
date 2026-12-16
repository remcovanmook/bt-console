#!/bin/sh
# A static libbasu (sd-bus without systemd), which btconsole links in.
#
#   tools/basu.sh PREFIX [CROSS_FILE]    into PREFIX/lib/libbasu.a and PREFIX/include/basu
#
# The source is BASU_SRC (default build/basu-src), cloned from BASU_URL at BASU_TAG if missing.
# Needs git, meson, ninja and gperf. The log goes to PREFIX/../basu.log.
set -eu

BASU_URL=${BASU_URL:-https://git.sr.ht/~emersion/basu}
BASU_TAG=${BASU_TAG:-v0.2.1}
# the commit that tag names: a tag can be moved, so a fresh clone is checked against this
BASU_COMMIT=${BASU_COMMIT-684a41d68cfbb05e38aacb60a8548e21ddfbecdb}	# BASU_COMMIT= (empty): any commit

prefix=${1:?usage: tools/basu.sh PREFIX [CROSS_FILE]}
cross=${2:-}
TOP=$(cd "$(dirname "$0")/.." && pwd)
BASU_SRC=${BASU_SRC:-$TOP/build/basu-src}
mkdir -p "$prefix"
prefix=$(cd "$prefix" && pwd)
work=$(dirname "$prefix")
log=$work/basu.log

# The source, where it is a git checkout (ours, from a build before this one, or a release's): at
# the commit named above and unchanged, before anything built from it is used. A source tree
# without git (a distribution's tarball, which has its own checksum) is taken as it is.
check_src() {
	[ -d "$BASU_SRC/.git" ] && [ -n "$BASU_COMMIT" ] || return 0
	got=$(git -C "$BASU_SRC" rev-parse HEAD)
	if [ "$got" != "$BASU_COMMIT" ]; then
		echo "basu: $BASU_SRC is at $got, not $BASU_COMMIT: not building it (BASU_COMMIT= to accept another)" >&2
		return 1
	fi
	if ! git -C "$BASU_SRC" diff --quiet HEAD; then	# its own files changed; files beside them don't count
		echo "basu: $BASU_SRC has changes of its own: not building it (remove it to fetch it again)" >&2
		return 1
	fi
}
[ ! -d "$BASU_SRC" ] || check_src
[ -f "$prefix/lib/libbasu.a" ] && exit 0
need="meson ninja gperf"
[ -d "$BASU_SRC" ] || need="git $need"	# git only to fetch it
for t in $need; do
	command -v "$t" >/dev/null || { echo "basu: $t is needed to build it (apt install git meson ninja-build gperf)" >&2; exit 1; }
done
if [ ! -d "$BASU_SRC" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$BASU_TAG" "$BASU_URL" "$BASU_SRC"
	check_src || { rm -rf "$BASU_SRC"; exit 1; }
fi
rm -rf "$work/basu"
if meson setup "$work/basu" "$BASU_SRC" ${cross:+--cross-file "$cross"} \
	--prefix "$prefix" --libdir lib -Ddefault_library=static -Dbuildtype=minsize \
	-Dlibcap=disabled -Daudit=disabled > "$log" 2>&1 &&
   ninja -C "$work/basu" install >> "$log" 2>&1; then
	exit 0
fi
echo "basu: the build failed; see $log" >&2
tail -5 "$log" >&2
exit 1
