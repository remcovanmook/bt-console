#!/bin/sh
# After installing the package: enable and start the console. After an upgrade: nothing, as a
# restart would end open console sessions, possibly the one running this upgrade.
#   deb: configure [old-version]   rpm: 1 (install) or 2+ (upgrade)   apk: only on install
upgrade=0
case "${1:-}" in
configure) [ -n "${2:-}" ] && upgrade=1 ;;
[2-9]*) upgrade=1 ;;
esac

if [ -d /run/systemd/system ]; then
	systemctl daemon-reload || true
	[ $upgrade = 1 ] || systemctl enable --now btconsole.service || true
elif [ -x /sbin/openrc-run ]; then
	[ $upgrade = 1 ] || { rc-update add btconsole default && rc-service btconsole start; } || true
elif [ -x /etc/init.d/btconsole ]; then
	if [ $upgrade = 0 ]; then
		if command -v update-rc.d >/dev/null; then update-rc.d btconsole defaults || true; fi
		/etc/init.d/btconsole start || true
	fi
fi
if [ $upgrade = 1 ]; then
	echo "btconsole: restart it to use the new version (that ends open console sessions)"
else
	echo "btconsole: next, pair a device: btconsole pairing --now opens pairing mode for 2 minutes"
	echo "btconsole: the console over Bluetooth Low Energy too: enable the bleconsole service"
fi
exit 0
