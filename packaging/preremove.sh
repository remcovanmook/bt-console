#!/bin/sh
# Before removing the package (not on an upgrade): stop and disable the console.
#   deb: remove|upgrade|...   rpm: 0 (erase) or 1 (upgrade)   apk: only on removal, with the version
#   ipk (OpenWrt): remove, with PKG_UPGRADE=1 on an upgrade
# So: everything but an upgrade stops it.
case "${1:-remove}" in
upgrade | failed-upgrade | 1) exit 0 ;;
esac
if [ -f /etc/rc.common ]; then	# OpenWrt (procd)
	[ -z "${IPKG_INSTROOT:-}" ] && [ "${PKG_UPGRADE:-}" != 1 ] || exit 0
	/etc/init.d/btconsole stop 2>/dev/null; /etc/init.d/btconsole disable 2>/dev/null
	true
elif [ -d /run/systemd/system ]; then
	systemctl disable --now btconsole.service 2>/dev/null || true
elif [ -x /sbin/openrc-run ]; then
	rc-service btconsole stop 2>/dev/null; rc-update del btconsole default 2>/dev/null
	true
else
	[ -x /etc/init.d/btconsole ] && /etc/init.d/btconsole stop
	command -v update-rc.d >/dev/null && update-rc.d -f btconsole remove >/dev/null
	true
fi
exit 0
