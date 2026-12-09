#!/bin/sh
# btconsole self-installer: this script, with one release's files appended as a tar.gz.
#
#   sh btconsole-linux-ARCH.sh [options]     (as root)
#   sh btconsole-macos.sh [--prefix DIR | --uninstall | --extract DIR]
#                    macOS: the clients, into /usr/local/bin (with sudo when that isn't writable)
#
#   --init NAME      systemd, procd, openrc, runit, sysvinit or none (default: the one running)
#   --prefix DIR     where bin/btconsole, bin/bleconsole and bin/minigatt go (default /usr/local;
#                    /usr on OpenWrt)
#   --client         only the clients (btconsole NAME, bleconsole NAME), for a laptop: no service files
#   --no-start       install, but don't enable or start the console
#   --ble            also enable and start the console over Bluetooth Low Energy (bleconsole serve)
#   --sdp            also make bluetoothd publish SDP records (bluetoothd --compat; systemd
#                    only), which macOS clients need
#   --uninstall      stop the console and remove what this installed (not its settings)
#
# Where bluetoothd (BlueZ) is installed, it is the Bluetooth daemon. Where it isn't, minigatt
# stands in for it: no BlueZ or D-Bus needed. Its service starts only where there is no bluetoothd.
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

init= prefix= start=1 sdp=0 uninstall=0 extract= force=0 client=0 ble=0
while [ $# -gt 0 ]; do
	case $1 in
	--init) init=${2:?--init needs a name}; shift 2 ;;
	--prefix) prefix=${2:?--prefix needs a directory}; shift 2 ;;
	--client) client=1 init=none start=0; shift ;;
	--no-start) start=0; shift ;;
	--ble) ble=1; shift ;;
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
		say "removed $bin and bleconsole (~/.btconsole and ~/.bleconsole are left in place)"
		exit 0
	fi
	tmp=$(mktemp -d "${TMPDIR:-/tmp}/btconsole.XXXXXX") || die "cannot create a temp directory"
	trap 'rm -rf "$tmp"' EXIT INT TERM
	unpack "$tmp"
	"$tmp/btconsole" --version >/dev/null 2>&1 || die "the client doesn't run on this Mac (macOS 12 or later is needed)"
	$as mkdir -p "$dir"
	for b in btconsole bleconsole; do
		[ -e "$tmp/$b" ] || continue
		$as cp "$tmp/$b" "$dir/$b.new" && $as chmod 755 "$dir/$b.new" && $as mv -f "$dir/$b.new" "$dir/$b" ||
			die "cannot install $dir/$b"
	done
	say "installed the btconsole $VERSION clients as $bin and $dir/bleconsole"
	say "next: pair the Mac with the server (System Settings > Bluetooth), then: btconsole NAME"
	say "a BLE serial adapter, or a box running bleconsole serve: bleconsole scan, then bleconsole NAME"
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
mgbin=$prefix/bin/minigatt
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

# a "btconsole serve" process: then this is an upgrade, and it isn't restarted
serving() {
	for p in /proc/[0-9]*; do
		case $(tr '\0' ' ' < "$p/cmdline" 2>/dev/null) in
		*btconsole\ serve*) return 0 ;;
		esac
	done
	return 1
}

stop_disable() {
	case $init in
	systemd)
		systemctl disable --now btconsole btconsole-pairing bleconsole minigatt 2>/dev/null || true ;;
	procd)
		[ -x /etc/init.d/btconsole ] && { /etc/init.d/btconsole stop; /etc/init.d/btconsole disable; } || true ;;
	openrc)
		for s in btconsole btconsole-pairing bleconsole minigatt; do
			[ -x /etc/init.d/$s ] && { rc-service $s stop; rc-update del $s default; } >/dev/null 2>&1 || true
		done ;;
	runit)
		d=$(runit_svdir)
		for s in btconsole btconsole-pairing bleconsole minigatt; do
			[ -L "$d/$s" ] && { sv down "$d/$s" 2>/dev/null; rm -f "$d/$s"; } || true
		done ;;
	sysvinit)
		for s in btconsole btconsole-pairing bleconsole minigatt; do
			[ -x /etc/init.d/$s ] || continue
			/etc/init.d/$s stop >/dev/null 2>&1 || true
			if command -v update-rc.d >/dev/null; then update-rc.d -f $s remove >/dev/null 2>&1 || true
			elif command -v chkconfig >/dev/null; then chkconfig --del $s >/dev/null 2>&1 || true
			fi
		done ;;
	esac
}

if [ $uninstall = 1 ]; then
	stop_disable
	rm -f "$bin" "$blebin" "$mgbin"
	case $init in
	systemd)
		rm -f $SYSTEMD_DIR/btconsole.service $SYSTEMD_DIR/btconsole-pairing.service $SYSTEMD_DIR/bleconsole.service \
			$SYSTEMD_DIR/minigatt.service \
			$SYSTEMD_DIR/bluetooth.service.d/btconsole-compat.conf
		systemctl daemon-reload ;;
	procd) rm -f /etc/init.d/btconsole ;;
	openrc | sysvinit) rm -f /etc/init.d/btconsole /etc/init.d/btconsole-pairing /etc/init.d/bleconsole /etc/init.d/minigatt ;;
	runit)
		d=$(runit_defs)
		for s in btconsole btconsole-pairing bleconsole minigatt; do rm -f "$d/$s/run" "$d/$s/log/run"; done ;;
	esac
	say "removed btconsole, bleconsole and minigatt; settings in /etc are left in place"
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
	sed -e "s|@PREFIX@|$prefix|g" -e "s|/usr/local/bin/btconsole|$bin|g" -e "s|/usr/local/bin/bleconsole|$blebin|g" \
	    -e "s|/usr/local/bin/minigatt|$mgbin|g" \
	    -e "s|PROG=/usr/bin/btconsole|PROG=$bin|" -e "s|^\([[:space:]]*\)/usr/bin/btconsole |\1$bin |" "$1" > "$tmp/.f"
	put "$tmp/.f" "$2" "$3"
}
put_conf() {	# settings: only if not there yet
	[ -e "$2" ] || put "$1" "$2" 644
}

put "$tmp/btconsole" "$bin" 755
put "$tmp/bleconsole" "$blebin" 755
[ $client = 1 ] || put "$tmp/minigatt" "$mgbin" 755
case $init in
systemd)
	put_path "$tmp/systemd/btconsole.service" $SYSTEMD_DIR/btconsole.service 644
	put_path "$tmp/systemd/minigatt.service" $SYSTEMD_DIR/minigatt.service 644
	put_path "$tmp/systemd/bleconsole.service" $SYSTEMD_DIR/bleconsole.service 644
	put_path "$tmp/systemd/btconsole-pairing.service" $SYSTEMD_DIR/btconsole-pairing.service 644
	put_conf "$tmp/default/btconsole" /etc/default/btconsole
	[ $sdp = 1 ] && put "$tmp/systemd/bluetooth-compat.conf" $SYSTEMD_DIR/bluetooth.service.d/btconsole-compat.conf 644
	systemctl daemon-reload ;;
procd)
	put_path "$tmp/openwrt/btconsole.init" /etc/init.d/btconsole 755
	put_conf "$tmp/openwrt/btconsole.config" /etc/config/btconsole
	put_path "$tmp/openwrt/btconsole.button" /usr/share/btconsole/btconsole.button 755 ;;
openrc)
	put_path "$tmp/openrc/btconsole" /etc/init.d/btconsole 755
	put_path "$tmp/openrc/btconsole-pairing" /etc/init.d/btconsole-pairing 755
	put_path "$tmp/openrc/bleconsole" /etc/init.d/bleconsole 755
	put_path "$tmp/openrc/minigatt" /etc/init.d/minigatt 755
	put_conf "$tmp/openrc/minigatt.confd" /etc/conf.d/minigatt
	put_conf "$tmp/openrc/btconsole.confd" /etc/conf.d/btconsole
	put_conf "$tmp/openrc/bleconsole.confd" /etc/conf.d/bleconsole ;;
runit)
	d=$(runit_defs)
	for s in btconsole btconsole-pairing bleconsole minigatt; do
		put_path "$tmp/runit/$s/run" "$d/$s/run" 755
		put "$tmp/runit/$s/log/run" "$d/$s/log/run" 755
		put_conf "$tmp/runit/$s/conf" "$d/$s/conf"
	done ;;
sysvinit)
	put_path "$tmp/sysvinit/btconsole" /etc/init.d/btconsole 755
	put_path "$tmp/sysvinit/btconsole-pairing" /etc/init.d/btconsole-pairing 755
	put_path "$tmp/sysvinit/bleconsole" /etc/init.d/bleconsole 755
	put_path "$tmp/sysvinit/minigatt" /etc/init.d/minigatt 755
	put_conf "$tmp/default/btconsole" /etc/default/btconsole ;;
esac
if [ $client = 1 ]; then say "installed btconsole $VERSION ($ARCH) as $bin and $blebin"
else say "installed btconsole $VERSION ($ARCH) as $bin and $blebin, for $init"; fi

# The Bluetooth daemon: bluetoothd where it is installed, otherwise minigatt in its place
minigatt=minigatt
for d in /usr/lib/bluetooth/bluetoothd /usr/libexec/bluetooth/bluetoothd /usr/sbin/bluetoothd /usr/bin/bluetoothd; do
	[ -x "$d" ] && minigatt=
done
[ $client = 1 ] || [ -z "$minigatt" ] || say "no bluetoothd (BlueZ) here: minigatt stands in for it"

if [ $upgrade = 1 ]; then
	say "btconsole is already running: restart it to use the new version (that ends open console sessions)"
	exit 0
fi
if [ $client = 1 ]; then
	say "installed the clients: pair this computer with the box, then: btconsole NAME"
	say "a BLE serial adapter, or a box running bleconsole serve: bleconsole scan, then bleconsole NAME"
	exit 0
fi
[ $start = 1 ] || { say "not started (--no-start)"; exit 0; }
# minigatt first, where it is the daemon (procd starts it itself, with btconsole)
for s in $minigatt btconsole; do
	case $init in
	systemd) systemctl enable --now $s ;;
	procd) [ $s = minigatt ] || { /etc/init.d/btconsole enable; /etc/init.d/btconsole start; } ;;
	openrc) rc-update add $s default; rc-service $s start ;;
	runit) ln -sf "$(runit_defs)/$s" "$(runit_svdir)/" ;;
	sysvinit)
		if command -v update-rc.d >/dev/null; then update-rc.d $s defaults
		elif command -v chkconfig >/dev/null; then chkconfig --add $s
		fi
		/etc/init.d/$s start ;;
	none) say "no init system found: start it with ${minigatt:+$mgbin & }$bin serve"; break ;;
	esac
done
if [ $ble = 1 ]; then
	case $init in
	systemd) systemctl enable --now bleconsole ;;
	procd) uci set btconsole.main.ble=1; uci commit btconsole; /etc/init.d/btconsole restart ;;
	openrc) rc-update add bleconsole default; rc-service bleconsole start ;;
	runit) ln -sf "$(runit_defs)/bleconsole" "$(runit_svdir)/" ;;
	sysvinit)
		if command -v update-rc.d >/dev/null; then update-rc.d bleconsole defaults
		elif command -v chkconfig >/dev/null; then chkconfig --add bleconsole
		fi
		/etc/init.d/bleconsole start ;;
	none) say "the console over Bluetooth Low Energy: $blebin serve" ;;
	esac
else
	say "the console over Bluetooth Low Energy as well: run this again with --ble, or enable the bleconsole service"
fi
say "next: pair a device (btconsole pairing --now opens pairing mode for 2 minutes)"
exit 0
# The tar.gz follows this line.
