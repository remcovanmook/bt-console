#!/bin/sh
# The man pages: they render without warnings (mandoc -Tlint, else groff -ww, if either is
# here), and every long option the binary takes appears in them: the getopt tables of the
# client, scan, serve and pairing, and the options devices, passkey and the control commands
# compare by hand.
#   tools/check-man.sh [DIR]   (default: man/, next to this script's tools/)
set -u
top=$(cd "$(dirname "$0")/.." && pwd)
man=${1:-$top/man}
src=$top/src
fail=0

if command -v mandoc >/dev/null 2>&1; then
	mandoc -Tlint -Wwarning "$man"/*.[1-8] || fail=1
elif command -v groff >/dev/null 2>&1; then
	for f in "$man"/*.[1-8]; do
		out=$(groff -mdoc -ww -z "$f" 2>&1)
		[ -z "$out" ] || { printf '%s\n' "$out"; fail=1; }
	done
else
	echo "check-man: no mandoc or groff here: not linting the pages" >&2
fi

# { "name", ... } in the option tables; "--name" compared in the hand-parsed commands
opts=$( { sed -n 's/^[[:space:]]*{ "\([a-z0-9-]*\)", .*/\1/p' "$src/btconsole.c" "$src/serve.c" "$src/pairing.c" "$src/ondemand.c"
	  grep -ho '"--[a-z][a-z0-9-]*' "$src/devices.c" "$src/keycmd.c" "$src/enrol.c" "$src/control.c" | sed 's/^"--//'
	} | sort -u)
for o in $opts; do
	# mdoc writes --name as "Fl -name"
	grep -Eq "Fl -$o([^a-z0-9-]|\$)" "$man"/*.[1-8] || { echo "check-man: --$o isn't in the man pages" >&2; fail=1; }
done
[ $fail = 0 ] && echo "check-man: $(echo "$opts" | wc -l | tr -d ' ') options, all in the man pages"
exit $fail
