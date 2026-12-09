#!/bin/sh
# minigatt without a radio: tests/minigatt-test.c, which builds src/minigatt.c into a test program
# and calls it directly. Linux only (the database hash uses the kernel's AES-CMAC). Run from
# anywhere; it builds its own program.
set -u
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
# the enrolment list and passkey in the test's directory, not the box's
${CC:-cc} -O1 -g -Wall -Wno-unused-function -DVERSION='"test"' -DSTATE_DIR="\"$T\"" -DCONF_DIR="\"$T\"" -o "$T/minigatt-test" tests/minigatt-test.c \
	src/access.c src/console.c src/enrol.c src/link.c src/linkreport.c src/mgclient.c src/session.c src/sha512crypt.c src/term.c src/util.c || exit 1
T=$T "$T/minigatt-test" 2>"$T/log"
rc=$?
[ $rc = 0 ] || sed 's/^/        log: /' "$T/log"
exit $rc
