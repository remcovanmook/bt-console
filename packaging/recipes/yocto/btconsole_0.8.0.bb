# btconsole for Yocto/OpenEmbedded, from the release's source tarballs
# (packaging/recipes/README.md). Written for Styhead (5.1) and later, which have UNPACKDIR.
SUMMARY = "Login console over Bluetooth RFCOMM and Bluetooth Low Energy"
DESCRIPTION = "Paired devices get a login prompt, the kernel log and port forwarding over \
Bluetooth, for a box without a serial console; through bluetoothd where it runs, or sharing \
the adapter with other programs where it does not. Also the client."
HOMEPAGE = "https://github.com/remcovanmook/bt-console"
LICENSE = "GPL-2.0-or-later & LGPL-2.1-or-later & BSD-2-Clause"
LIC_FILES_CHKSUM = "file://LICENSE;md5=570a9b3749dd0463a1778803b12a6dce \
                    file://src/vendor/monocypher/LICENCE.md;md5=6a251155d943c8531e01a139f3fc531a \
                    file://src/vendor/uecc/LICENSE.txt;md5=5660ea7c0fedb3e43cd1bc79497cb8a7"

BASU = "v0.2.1"
BTSHARE = "ef18a64c8645"
SRC_URI = "https://github.com/remcovanmook/bt-console/releases/download/v${PV}/btconsole-v${PV}-src.tar.gz;name=btconsole \
           https://github.com/remcovanmook/bt-console/releases/download/v${PV}/basu-${BASU}-src.tar.gz;name=basu \
           https://github.com/remcovanmook/bt-console/releases/download/v${PV}/btshare-${BTSHARE}-src.tar.gz;name=btshare"
SRC_URI[btconsole.sha256sum] = "45431bdd6c8865491ebf1da7f8dede115cf84bd2113e8f1b34d8d675616800ba"
SRC_URI[basu.sha256sum] = "b8aa2849d4622acaac812b5b67b8fc27fb70d57402d495cb861a17127475c4a4"
SRC_URI[btshare.sha256sum] = "d81f8f990718fa854a0d43d9a59b00c76fa844ae1924d771d4b05f97850e8d68"
S = "${UNPACKDIR}/btconsole-v${PV}"

# meson, with the cross file the class writes, builds basu (sd-bus without systemd), which
# btconsole links in; btshare's sources are compiled in. Linked dynamically, as the rest of the image is.
inherit meson systemd update-rc.d
DEPENDS += "gperf-native"

do_configure() {
	:
}
# the class's check of meson's setup log: there's none for btconsole itself (basu's is in do_compile)
python meson_do_qa_configure() {
}

do_compile() {
	cd ${S}
	BASU_SRC=${UNPACKDIR}/basu-${BASU} tools/basu.sh ${B}/basu-prefix ${WORKDIR}/meson.cross
	oe_runmake BASU=${B}/basu-prefix BTSHARE=${UNPACKDIR}/btshare-${BTSHARE} VERSION=v${PV} btconsole
}

do_install() {
	install -D -m 0755 ${S}/btconsole ${D}${bindir}/btconsole
	install -D -m 0644 ${S}/init/conf/btconsole.conf ${D}${sysconfdir}/btconsole/btconsole.conf
	if ${@bb.utils.contains('DISTRO_FEATURES', 'systemd', 'true', 'false', d)}; then
		install -d ${D}${systemd_system_unitdir}
		sed 's|@PREFIX@|${prefix}|' ${S}/init/systemd/btconsole.service \
			> ${D}${systemd_system_unitdir}/btconsole.service
	fi
	if ${@bb.utils.contains('DISTRO_FEATURES', 'sysvinit', 'true', 'false', d)}; then
		install -d ${D}${sysconfdir}/init.d
		sed 's|/usr/local/bin/btconsole|${bindir}/btconsole|' ${S}/init/sysvinit/btconsole \
			> ${D}${sysconfdir}/init.d/btconsole
		chmod 0755 ${D}${sysconfdir}/init.d/btconsole
	fi
	for f in ${S}/man/*.[158]; do
		n=$(basename $f)
		install -D -m 0644 $f ${D}${mandir}/man${n##*.}/$n
	done
}

SYSTEMD_SERVICE:${PN} = "btconsole.service"
INITSCRIPT_NAME = "btconsole"
INITSCRIPT_PARAMS = "defaults 90"
CONFFILES:${PN} = "${sysconfdir}/btconsole/btconsole.conf"
