#!/bin/sh
# After installing the package: enable and start the console. After an upgrade: nothing, as a
# restart would end open console sessions, possibly the one running this upgrade.
#   deb: configure [old-version]   rpm: 1 (install) or 2+ (upgrade)   apk: only on install, with the
#   version (2.0.0-r1 is not an upgrade)   ipk (OpenWrt): configure, with PKG_UPGRADE=1 on an upgrade
upgrade=0
# where the pairing keys go (bluetoothd's place): a box that never had bluetoothd has none
[ -n "${IPKG_INSTROOT:-}" ] || [ -d /var/lib/bluetooth ] || mkdir -p -m 700 /var/lib/bluetooth || true
case "${1:-}" in
configure) [ -n "${2:-}" ] && upgrade=1 ;;
[2-9] | [1-9][0-9]) upgrade=1 ;;
esac

if [ -f /etc/rc.common ]; then	# OpenWrt (procd)
	[ -z "${IPKG_INSTROOT:-}" ] || exit 0	# building an image
	[ "${PKG_UPGRADE:-}" != 1 ] || upgrade=1
	[ $upgrade = 1 ] || { /etc/init.d/btconsole enable && /etc/init.d/btconsole start; } || true
elif [ -d /run/systemd/system ]; then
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
	echo "btconsole: options in /etc/btconsole/btconsole.conf (btconsole serve --help)"
	echo "btconsole: next, pair a device: btconsole pairing --now opens pairing mode for 2 minutes"
fi
exit 0
