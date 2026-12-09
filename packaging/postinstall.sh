#!/bin/sh
# After installing the package: enable and start the console. After an upgrade: nothing, as a
# restart would end open console sessions, possibly the one running this upgrade.
#   deb: configure [old-version]   rpm: 1 (install) or 2+ (upgrade)   apk: only on install
upgrade=0
# bluetoothd where it is installed; minigatt in its place where it isn't
minigatt=minigatt
for d in /usr/lib/bluetooth/bluetoothd /usr/libexec/bluetooth/bluetoothd /usr/sbin/bluetoothd /usr/bin/bluetoothd; do
	[ -x "$d" ] && minigatt=
done
case "${1:-}" in
configure) [ -n "${2:-}" ] && upgrade=1 ;;
[2-9]*) upgrade=1 ;;
esac

if [ -d /run/systemd/system ]; then
	systemctl daemon-reload || true
	[ $upgrade = 1 ] || systemctl enable --now ${minigatt:+minigatt.service} btconsole.service || true
elif [ -x /sbin/openrc-run ]; then
	if [ $upgrade = 0 ]; then
		for s in $minigatt btconsole; do
			rc-update add $s default && rc-service $s start || true
		done
	fi
elif [ -x /etc/init.d/btconsole ]; then
	if [ $upgrade = 0 ]; then
		for s in $minigatt btconsole; do
			if command -v update-rc.d >/dev/null; then update-rc.d $s defaults || true; fi
			/etc/init.d/$s start || true
		done
	fi
fi
if [ $upgrade = 1 ]; then
	echo "btconsole: restart it to use the new version (that ends open console sessions)"
else
	[ -z "$minigatt" ] || echo "btconsole: no bluetoothd here: minigatt stands in for it (the minigatt service)"
	echo "btconsole: next, pair a device: btconsole pairing --now opens pairing mode for 2 minutes"
	echo "btconsole: the console over Bluetooth Low Energy too: enable the bleconsole service"
fi
exit 0
