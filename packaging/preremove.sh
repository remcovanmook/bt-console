#!/bin/sh
# Before removing the package (not on an upgrade): stop and disable the console.
#   deb: remove|upgrade|...   rpm: 0 (erase) or 1 (upgrade)   apk: only on removal
case "${1:-remove}" in
remove | purge | 0) ;;
*) exit 0 ;;
esac
if [ -d /run/systemd/system ]; then
	systemctl disable --now btconsole.service btconsole-pairing.service bleconsole.service minigatt.service 2>/dev/null || true
elif [ -x /sbin/openrc-run ]; then
	for s in btconsole btconsole-pairing bleconsole minigatt; do
		rc-service $s stop 2>/dev/null; rc-update del $s default 2>/dev/null
	done
	true
else
	for s in btconsole btconsole-pairing bleconsole minigatt; do
		[ -x /etc/init.d/$s ] && /etc/init.d/$s stop
		command -v update-rc.d >/dev/null && update-rc.d -f $s remove >/dev/null
	done
	true
fi
exit 0
