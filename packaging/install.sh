#!/bin/sh
# btconsole self-installer: this script, with one release's files appended as a tar.gz.
#
#   sh btconsole-linux-ARCH.sh [options]     (as root)
#   sh btconsole-macos.sh [--prefix DIR | --uninstall | --extract DIR]
#                    macOS: the client, into /usr/local/bin (with sudo when that isn't writable)
#
#   --init NAME      systemd, procd, openrc, runit, sysvinit or none (default: the one running)
#   --prefix DIR     where bin/btconsole goes (default /usr/local;
#                    /usr on OpenWrt)
#   --client         only the client (btconsole NAME), for a laptop: no service files
#   --no-start       install, but don't enable or start the console
#   --sdp            also make bluetoothd publish SDP records (bluetoothd --compat; systemd
#                    only), for RFCOMM apps that look the channel up; btconsole's clients don't
#   --uninstall      stop the console and remove what this installed (not its settings)
#
# One service, btconsole serve, with its options in /etc/btconsole/btconsole.conf. Where bluetoothd
# (BlueZ) runs, it works through it; where it doesn't, it owns the controller itself: no BlueZ or
# D-Bus needed.
#   --extract DIR    only unpack the files into DIR
#   --force          install even if the binary is for another architecture than /bin/sh's
#
# It needs nothing beyond a POSIX shell, tail, gzip and tar (busybox has them all). Built by
# tools/release.sh, which fills in the three values below.
set -eu

VERSION=@VERSION@
ARCH=@ARCH@
PAYLOAD_OFFSET=@OFFSET@		# first byte of the tar.gz, counting from 1; fixed width

say() { printf 'btconsole-install: %s\n' "$*" >&2; }
die() { say "$@"; exit 1; }

init= prefix= start=1 sdp=0 uninstall=0 extract= force=0 client=0
while [ $# -gt 0 ]; do
	case $1 in
	--init) init=${2:?--init needs a name}; shift 2 ;;
	--prefix) prefix=${2:?--prefix needs a directory}; shift 2 ;;
	--client) client=1 init=none start=0; shift ;;
	--no-start) start=0; shift ;;
	--sdp) sdp=1; shift ;;
	--uninstall) uninstall=1; shift ;;
	--extract) extract=${2:?--extract needs a directory}; shift 2 ;;
	--force) force=1; shift ;;
	-h | --help) sed -n '2,/^# It needs/p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) die "unknown option $1 (see --help)" ;;
	esac
done

unpack() {	# into $1
	mkdir -p "$1"
	tail -c +"$(expr "$PAYLOAD_OFFSET" + 0)" "$0" | gzip -dc | tar -xf - -C "$1" ||
		die "unpacking failed: is this file complete?"
}

if [ -n "$extract" ]; then
	unpack "$extract"
	say "btconsole $VERSION ($ARCH) unpacked into $extract"
	exit 0
fi

# macOS: only the client, no service
if [ "$(uname -s)" = Darwin ]; then
	[ "$ARCH" = macos ] || die "this is the Linux $ARCH build: on a Mac, use btconsole-macos.sh"
	bin=${prefix:-/usr/local}/bin/btconsole
	dir=$(dirname "$bin")
	as=
	w=$dir	# the first existing directory up from it
	while [ ! -d "$w" ]; do w=$(dirname "$w"); done
	if [ "$(id -u)" != 0 ] && [ ! -w "$w" ]; then
		as=sudo
		say "$dir isn't writable: using sudo"
	fi
	if [ $uninstall = 1 ]; then
		[ -e "$bin" ] || { say "$bin isn't there: nothing to remove"; exit 0; }
		$as rm -f "$bin" "$dir/bleconsole"
		say "removed $bin (~/.btconsole is left in place)"
		exit 0
	fi
	tmp=$(mktemp -d "${TMPDIR:-/tmp}/btconsole.XXXXXX") || die "cannot create a temp directory"
	trap 'rm -rf "$tmp"' EXIT INT TERM
	unpack "$tmp"
	"$tmp/btconsole" --version >/dev/null 2>&1 || die "the client doesn't run on this Mac (macOS 12 or later is needed)"
	$as mkdir -p "$dir"
	$as cp "$tmp/btconsole" "$bin.new" && $as chmod 755 "$bin.new" && $as mv -f "$bin.new" "$bin" ||
		die "cannot install $bin"
	$as rm -f "$dir/bleconsole"	# a release before btconsole did both
	say "installed the btconsole $VERSION client as $bin"
	say "next: open pairing mode on the box (sudo btconsole pairing --now), then run btconsole NAME"
	say "here and accept the pairing dialog (System Settings doesn't list the box: it pairs over LE)"
	say "a BLE serial adapter: btconsole scan, then btconsole NAME"
	say "macOS asks once, per terminal app, to allow Bluetooth access"
	exit 0
fi
[ "$ARCH" != macos ] || die "this is the macOS client: on Linux, use btconsole-linux-$(uname -m).sh"

[ "$(id -u)" = 0 ] || die "run this as root (or use --extract DIR)"

detect_init() {
	if [ -f /etc/rc.common ]; then echo procd
	elif [ -x /sbin/openrc-run ]; then echo openrc
	elif [ -d /run/systemd/system ]; then echo systemd
	elif [ -d /run/runit ] || [ -d /etc/runit ]; then echo runit
	elif [ -d /etc/init.d ]; then echo sysvinit
	else echo none
	fi
}
[ -n "$init" ] || init=$(detect_init)
case $init in systemd | procd | openrc | runit | sysvinit | none) ;; *) die "unknown init system $init" ;; esac
if [ -z "$prefix" ]; then
	if [ "$init" = procd ]; then prefix=/usr; else prefix=/usr/local; fi
fi
bin=$prefix/bin/btconsole
blebin=$prefix/bin/bleconsole
mandir=$prefix/share/man	# the man pages; none on OpenWrt, which has no man
manpages="man1/btconsole.1.gz man5/btconsole.conf.5.gz man5/btconsole-access.5.gz man5/btconsole-hosts.5.gz
	man8/btconsole-serve.8.gz man8/btconsole-devices.8.gz"
SYSTEMD_DIR=/etc/systemd/system

runit_svdir() {	# where enabled runit services are linked
	for d in /var/service /run/runit/service /etc/service; do
		[ -d "$d" ] && { echo "$d"; return; }
	done
	echo /var/service
}
runit_defs() {	# where runit service definitions live
	if [ -d /etc/runit/sv ] && [ ! -d /etc/sv ]; then echo /etc/runit/sv; else echo /etc/sv; fi
}

# a process run as "btconsole serve" (its first two arguments; not one whose command line only
# mentions it): then this is an upgrade, and it isn't restarted
serving() {
	for p in /proc/[0-9]*; do
		case $(tr '\0' '\n' < "$p/cmdline" 2>/dev/null | head -2 | tr '\n' ' ') in
		"btconsole serve " | */btconsole\ serve\ ) return 0 ;;
		esac
	done
	return 1
}

stop_disable() {
	case $init in
	systemd) systemctl disable --now btconsole 2>/dev/null || true ;;
	procd) [ -x /etc/init.d/btconsole ] && { /etc/init.d/btconsole stop; /etc/init.d/btconsole disable; } || true ;;
	openrc) [ -x /etc/init.d/btconsole ] && { rc-service btconsole stop; rc-update del btconsole default; } >/dev/null 2>&1 || true ;;
	runit)
		d=$(runit_svdir)
		[ -L "$d/btconsole" ] && { sv down "$d/btconsole" 2>/dev/null; rm -f "$d/btconsole"; } || true ;;
	sysvinit)
		if [ -x /etc/init.d/btconsole ]; then
			/etc/init.d/btconsole stop >/dev/null 2>&1 || true
			if command -v update-rc.d >/dev/null; then update-rc.d -f btconsole remove >/dev/null 2>&1 || true
			elif command -v chkconfig >/dev/null; then chkconfig --del btconsole >/dev/null 2>&1 || true
			fi
		fi ;;
	esac
}

if [ $uninstall = 1 ]; then
	stop_disable
	rm -f "$bin" "$blebin"
	for m in $manpages; do rm -f "$mandir/$m"; done
	case $init in
	systemd)
		rm -f $SYSTEMD_DIR/btconsole.service $SYSTEMD_DIR/bluetooth.service.d/btconsole-compat.conf
		systemctl daemon-reload ;;
	procd | openrc | sysvinit) rm -f /etc/init.d/btconsole ;;
	runit)
		d=$(runit_defs)
		rm -f "$d/btconsole/run" "$d/btconsole/log/run" ;;
	esac
	say "removed btconsole; settings in /etc are left in place"
	exit 0
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/btconsole.XXXXXX") || die "cannot create a temp directory"
trap 'rm -rf "$tmp"' EXIT INT TERM
unpack "$tmp"
# The binary has to be for this machine. Running it isn't proof enough: with qemu's binfmt
# handlers registered, another architecture's binary runs too, emulated. So compare its ELF
# class, byte order and machine with /bin/sh's; then run it, for what the header doesn't tell
# apart (an armv7 build on an armv6 CPU).
elf() { od -An -tx1 -j4 -N2 "$1"; od -An -tx1 -j18 -N2 "$1"; }
if [ $force = 0 ] && [ "$(elf "$tmp/btconsole")" != "$(elf /bin/sh)" ]; then
	die "this is the $ARCH build, and this machine ($(uname -m)) is another: pick its file (or --force)"
fi
"$tmp/btconsole" --version >/dev/null 2>&1 ||
	die "this is the $ARCH build, and it doesn't run here ($(uname -m)): pick the file for this machine"

upgrade=0
serving && upgrade=1

put() {	# put SRC DST MODE: atomically, so a running binary can be replaced
	mkdir -p "$(dirname "$2")"
	cp "$1" "$2.new" && chmod "$3" "$2.new" && mv -f "$2.new" "$2"
}
put_path() {	# put_path SRC DST MODE: with the binary's path filled in
	sed -e "s|@PREFIX@|$prefix|g" -e "s|/usr/local/bin/btconsole|$bin|g" \
	    -e "s|PROG=/usr/bin/btconsole|PROG=$bin|" -e "s|^\([[:space:]]*\)/usr/bin/btconsole |\1$bin |" "$1" > "$tmp/.f"
	put "$tmp/.f" "$2" "$3"
}
put_conf() {	# settings: only if not there yet
	[ -e "$2" ] || put "$1" "$2" 644
}

put "$tmp/btconsole" "$bin" 755
if [ "$init" != procd ]; then
	for m in $manpages; do
		if [ -f "$tmp/man/$m" ]; then put "$tmp/man/$m" "$mandir/$m" 644; fi
	done
fi
# where the pairing keys go (bluetoothd's place): a box that never had bluetoothd has none
[ $client = 1 ] || [ -d /var/lib/bluetooth ] || mkdir -p -m 700 /var/lib/bluetooth
rm -f "$blebin"	# a release before btconsole did both
[ $client = 1 ] || put_conf "$tmp/conf/btconsole.conf" /etc/btconsole/btconsole.conf
case $init in
systemd)
	put_path "$tmp/systemd/btconsole.service" $SYSTEMD_DIR/btconsole.service 644
	if [ $sdp = 1 ]; then	# with bluetoothd's path here (Debian's libexec, Arch's lib, ...)
		btd=$(for p in /usr/libexec/bluetooth/bluetoothd /usr/lib/bluetooth/bluetoothd /usr/sbin/bluetoothd; do
			[ -x "$p" ] && echo "$p" && break; done)
		sed "s|/usr/libexec/bluetooth/bluetoothd|${btd:-/usr/libexec/bluetooth/bluetoothd}|" \
			"$tmp/systemd/bluetooth-compat.conf" > "$tmp/.f"
		put "$tmp/.f" $SYSTEMD_DIR/bluetooth.service.d/btconsole-compat.conf 644
	fi
	systemctl daemon-reload ;;
procd)
	put_path "$tmp/openwrt/btconsole.init" /etc/init.d/btconsole 755
	put_conf "$tmp/openwrt/btconsole.config" /etc/config/btconsole
	put_path "$tmp/openwrt/btconsole.button" /usr/share/btconsole/btconsole.button 755 ;;
openrc) put_path "$tmp/openrc/btconsole" /etc/init.d/btconsole 755 ;;
runit)
	d=$(runit_defs)
	put_path "$tmp/runit/btconsole/run" "$d/btconsole/run" 755
	put "$tmp/runit/btconsole/log/run" "$d/btconsole/log/run" 755 ;;
sysvinit) put_path "$tmp/sysvinit/btconsole" /etc/init.d/btconsole 755 ;;
esac
if [ $client = 1 ]; then say "installed btconsole $VERSION ($ARCH) as $bin"
else say "installed btconsole $VERSION ($ARCH) as $bin, for $init"; fi

if [ $upgrade = 1 ]; then
	say "btconsole is already running: restart it to use the new version (that ends open console sessions)"
	exit 0
fi
if [ $client = 1 ]; then
	say "next: open pairing mode on the box (sudo btconsole pairing --now), then pair it here in"
	say "bluetoothctl (scan on, pair ADDRESS); then: btconsole NAME"
	say "a BLE serial adapter: btconsole scan, then btconsole NAME"
	exit 0
fi
[ $start = 1 ] || { say "not started (--no-start)"; exit 0; }
case $init in
systemd) systemctl enable --now btconsole ;;
procd) /etc/init.d/btconsole enable; /etc/init.d/btconsole start ;;
openrc) rc-update add btconsole default; rc-service btconsole start ;;
runit) ln -sf "$(runit_defs)/btconsole" "$(runit_svdir)/" ;;
sysvinit)
	if command -v update-rc.d >/dev/null; then update-rc.d btconsole defaults
	elif command -v chkconfig >/dev/null; then chkconfig --add btconsole
	fi
	/etc/init.d/btconsole start ;;
none) say "no init system found: start it with $bin serve" ;;
esac
say "options: /etc/btconsole/btconsole.conf (btconsole serve --help); btconsole reload reads it again"
say "next: pair a device (btconsole pairing --now opens pairing mode for 2 minutes)"
exit 0
# The tar.gz follows this line.
