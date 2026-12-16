#!/bin/sh
# btshare's sources, which btclient's build compiles in (own.c says what for).
#
#   btclient/btshare.sh DIR      into DIR, unless it is there
#
# Cloned from BTSHARE_URL at BTSHARE_COMMIT. A commit, and no branch or tag: so the same sources
# every time, whatever happens in that repository. Needs git.
set -eu

BTSHARE_URL=${BTSHARE_URL:-https://github.com/remcovanmook/btshare}
BTSHARE_COMMIT=${BTSHARE_COMMIT:-e7ac9ce74452398ea62ccf3b4ae99648de85b4af}

dir=${1:?usage: btclient/btshare.sh DIR}
[ -f "$dir/include/btshare.h" ] && exit 0
command -v git >/dev/null || { echo "btshare: git is needed to fetch it (or: make BTSHARE=/a/checkout/of/it)" >&2; exit 1; }
rm -rf "$dir"
mkdir -p "$dir"
git -C "$dir" init -q
git -C "$dir" fetch -q --depth 1 "$BTSHARE_URL" "$BTSHARE_COMMIT"
git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
got=$(git -C "$dir" rev-parse HEAD)
if [ "$got" != "$BTSHARE_COMMIT" ]; then
	echo "btshare: got $got, not $BTSHARE_COMMIT: not using it" >&2
	rm -rf "$dir"
	exit 1
fi
