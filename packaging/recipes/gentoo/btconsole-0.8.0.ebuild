# btconsole for Gentoo, from the release's source tarballs (packaging/recipes/README.md):
# net-misc/btconsole in an overlay.
# Distributed under the terms of the GNU General Public License v2

EAPI=8

inherit systemd toolchain-funcs

BASU=v0.2.1
BTSHARE=ef18a64c8645
DESCRIPTION="Login console over Bluetooth RFCOMM and Bluetooth Low Energy"
HOMEPAGE="https://github.com/remcovanmook/bt-console"
SRC_URI="
	https://github.com/remcovanmook/bt-console/releases/download/v${PV}/btconsole-v${PV}-src.tar.gz
	https://github.com/remcovanmook/bt-console/releases/download/v${PV}/basu-${BASU}-src.tar.gz
	https://github.com/remcovanmook/bt-console/releases/download/v${PV}/btshare-${BTSHARE}-src.tar.gz
"
S="${WORKDIR}/btconsole-v${PV}"

LICENSE="GPL-2+ LGPL-2.1+ MIT BSD-2 || ( BSD-2 CC0-1.0 )"
SLOT="0"
KEYWORDS="~amd64 ~arm ~arm64 ~riscv ~x86"

BDEPEND="
	dev-build/meson
	dev-build/ninja
	dev-util/gperf
"

src_compile() {
	# static, as the releases: the console keeps working when the box's libraries don't
	emake CC="$(tc-getCC)" AR="$(tc-getAR)" VERSION="v${PV}" BASU_SRC="${WORKDIR}/basu-${BASU}" \
		BTSHARE="${WORKDIR}/btshare-${BTSHARE}" \
		CFLAGS="${CFLAGS}" LDFLAGS="${LDFLAGS} -static" btconsole
}

src_test() {
	emake CC="$(tc-getCC)" BTSHARE="${WORKDIR}/btshare-${BTSHARE}" CFLAGS="${CFLAGS}" LDFLAGS="${LDFLAGS}" check
}

src_install() {
	dobin btconsole
	insinto /etc/btconsole
	doins init/conf/btconsole.conf
	sed 's|@PREFIX@|/usr|' init/systemd/btconsole.service > "${T}"/btconsole.service || die
	systemd_dounit "${T}"/btconsole.service
	sed 's|/usr/local/bin/btconsole|/usr/bin/btconsole|' init/openrc/btconsole > "${T}"/btconsole.initd || die
	newinitd "${T}"/btconsole.initd btconsole
	doman man/*.[158]
	dodoc README.md docs/*.md
}
