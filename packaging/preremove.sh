#!/bin/sh
# Before removing the package (not on an upgrade): stop and disable the console.
#   deb: remove|upgrade|...   rpm: 0 (erase) or 1 (upgrade)   apk: only on removal
case "${1:-remove}" in
remove | purge | 0) ;;
*) exit 0 ;;
esac
if [ -d /run/systemd/system ]; then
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
