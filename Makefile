# btconsole: build on the target (needs only a C compiler; libsystemd for the D-Bus features).
PREFIX    ?= /usr/local
SYSCONFDIR ?= /etc
UNITDIR   ?= $(SYSCONFDIR)/systemd/system
VERSION   ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo 0.1)
CFLAGS    ?= -O2 -g
# "override": these stay when CFLAGS is given on the command line (make CFLAGS=-Os).
override CFLAGS += -Wall -Wextra -Wno-unused-parameter -DVERSION='"$(VERSION)"'
# bluetoothd's D-Bus (pairing mode, btconsole devices, connecting by name, bleconsole serve and scan)
# uses sd-bus; without it these work only under minigatt, from its files and control socket:
#   DBUS=1     from libsystemd (libsystemd-dev / systemd-devel), the default
#   DBUS=basu  from basu, sd-bus without systemd (OpenWrt, Alpine, static builds; found by pkg-config)
#   DBUS=0     without them
DBUS      ?= 1
# What btconsole and bleconsole share: sessions, the terminal loop, the enrolment passkey.
COMMON    := src/access.c src/console.c src/enrol.c src/kmsg.c src/link.c src/linkreport.c src/mgclient.c src/session.c src/sha512crypt.c src/term.c src/util.c
# pairing and devices: over D-Bus with bluetoothd, or without it through minigatt (DBUS=0: only that)
SRCS      := src/btconsole.c src/serve.c src/rfcomm.c src/control.c src/ev.c src/adapter.c src/peers.c src/links.c src/own.c src/gattd.c src/sdp.c src/ble.c src/bluez.c src/pairing.c src/devices.c $(COMMON)
BLE_SRCS  := src/bleconsole.c src/gatt.c src/telnet.c src/devices.c $(COMMON)
ifeq ($(DBUS),1)
BLE_SRCS  += src/blescan.c src/bleserve.c src/blebridge.c
override CFLAGS += -DHAVE_SDBUS $(shell pkg-config --cflags libsystemd 2>/dev/null)
override LDLIBS += $(shell pkg-config --libs libsystemd 2>/dev/null || echo -lsystemd)
endif
ifeq ($(DBUS),basu)
BLE_SRCS  += src/blescan.c src/bleserve.c src/blebridge.c
override CFLAGS += -DHAVE_SDBUS -DHAVE_BASU $(shell pkg-config --cflags basu 2>/dev/null)
override LDLIBS += $(shell pkg-config --libs --static basu 2>/dev/null || echo -lbasu)
endif

all: btconsole bleconsole minigatt

HDRS      := $(wildcard src/*.h)

btconsole: $(SRCS) $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS) $(LDLIBS)

# bleconsole: the same over Bluetooth Low Energy (docs/BLE.md)
bleconsole: $(BLE_SRCS) $(HDRS) src/ble-profiles.inc
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(BLE_SRCS) $(LDLIBS)

# minigatt: a stand-in for bluetoothd on a box that is only a console. No D-Bus.
minigatt: src/minigatt.c $(COMMON) $(HDRS)
	$(CC) $(CPPFLAGS) $(filter-out -DHAVE_SDBUS -DHAVE_BASU,$(CFLAGS)) $(LDFLAGS) -o $@ src/minigatt.c $(COMMON)

# The init system's service files: systemd, procd (OpenWrt), openrc (Alpine, Gentoo, ...),
# runit (Void, Artix) or sysvinit (Devuan, ...); found by looking at the running system.
INIT      ?= $(shell if [ -f /etc/rc.common ]; then echo procd; \
		elif [ -x /sbin/openrc-run ]; then echo openrc; \
		elif [ -d /run/systemd/system ]; then echo systemd; \
		elif [ -d /run/runit ] || [ -d /etc/runit ]; then echo runit; \
		elif [ -d /etc/init.d ]; then echo sysvinit; \
		else echo systemd; fi)
# runit service definitions; enable one by linking it into the service directory
RUNIT_SVDIR ?= $(SYSCONFDIR)/sv

install: btconsole bleconsole minigatt install-$(INIT)

install-bin: btconsole bleconsole minigatt
	install -D -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole
	install -D -m 755 bleconsole $(DESTDIR)$(PREFIX)/bin/bleconsole
	install -D -m 755 minigatt $(DESTDIR)$(PREFIX)/bin/minigatt

install-systemd: install-bin
	sed 's|@PREFIX@|$(PREFIX)|g' init/systemd/btconsole.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/btconsole.service
	sed 's|@PREFIX@|$(PREFIX)|g' init/systemd/btconsole-pairing.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/btconsole-pairing.service
	sed 's|@PREFIX@|$(PREFIX)|g' init/systemd/bleconsole.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/bleconsole.service
	sed 's|@PREFIX@|$(PREFIX)|g' init/systemd/minigatt.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/minigatt.service
	rm -f btconsole.service.tmp
	@echo "Next: systemctl daemon-reload && systemctl enable --now btconsole"
	@echo "Without bluetoothd: systemctl enable --now minigatt as well (it doesn't start where bluetoothd is installed)"
	@echo "The console over Bluetooth Low Energy as well: systemctl enable --now bleconsole"
	@echo "Pairing by button: set BTCONSOLE_PAIRING_OPTS in /etc/default/btconsole, then enable btconsole-pairing"
	@echo "For the SDP record (macOS clients): make install-sdp"

# OpenWrt keeps its programs in /usr/bin.
install-procd: PREFIX = /usr
install-procd: install-bin
	install -D -m 755 init/openwrt/btconsole.init $(DESTDIR)/etc/init.d/btconsole
	[ -e $(DESTDIR)/etc/config/btconsole ] || install -D -m 644 init/openwrt/btconsole.config $(DESTDIR)/etc/config/btconsole
	@echo "Next: /etc/init.d/btconsole enable && /etc/init.d/btconsole start"
	@echo "Pairing by button: init/openwrt/btconsole.button (gpio-button-hotplug) or pairing_opts in /etc/config/btconsole"

install-openrc: install-bin
	sed 's|/usr/local/bin/btconsole|$(PREFIX)/bin/btconsole|' init/openrc/btconsole > btconsole.service.tmp
	install -D -m 755 btconsole.service.tmp $(DESTDIR)$(SYSCONFDIR)/init.d/btconsole
	sed 's|/usr/local/bin/btconsole|$(PREFIX)/bin/btconsole|' init/openrc/btconsole-pairing > btconsole.service.tmp
	install -D -m 755 btconsole.service.tmp $(DESTDIR)$(SYSCONFDIR)/init.d/btconsole-pairing
	sed 's|/usr/local/bin/bleconsole|$(PREFIX)/bin/bleconsole|' init/openrc/bleconsole > btconsole.service.tmp
	install -D -m 755 btconsole.service.tmp $(DESTDIR)$(SYSCONFDIR)/init.d/bleconsole
	sed 's|/usr/local/bin/minigatt|$(PREFIX)/bin/minigatt|' init/openrc/minigatt > btconsole.service.tmp
	install -D -m 755 btconsole.service.tmp $(DESTDIR)$(SYSCONFDIR)/init.d/minigatt
	rm -f btconsole.service.tmp
	[ -e $(DESTDIR)$(SYSCONFDIR)/conf.d/minigatt ] || install -D -m 644 init/openrc/minigatt.confd $(DESTDIR)$(SYSCONFDIR)/conf.d/minigatt
	[ -e $(DESTDIR)$(SYSCONFDIR)/conf.d/btconsole ] || install -D -m 644 init/openrc/btconsole.confd $(DESTDIR)$(SYSCONFDIR)/conf.d/btconsole
	[ -e $(DESTDIR)$(SYSCONFDIR)/conf.d/bleconsole ] || install -D -m 644 init/openrc/bleconsole.confd $(DESTDIR)$(SYSCONFDIR)/conf.d/bleconsole
	@echo "Next: rc-update add btconsole default && rc-service btconsole start"
	@echo "Without bluetoothd: rc-update add minigatt default && rc-service minigatt start, first"

install-sysvinit: install-bin
	for f in btconsole btconsole-pairing bleconsole minigatt; do \
		sed 's|/usr/local/bin/\(b[tl]econsole\|minigatt\)|$(PREFIX)/bin/\1|' init/sysvinit/$$f > btconsole.service.tmp && \
		install -D -m 755 btconsole.service.tmp $(DESTDIR)$(SYSCONFDIR)/init.d/$$f || exit 1; \
	done
	rm -f btconsole.service.tmp
	@echo "Next: update-rc.d btconsole defaults && service btconsole start (options: /etc/default/btconsole)"

install-runit: install-bin
	for f in btconsole btconsole-pairing bleconsole minigatt; do \
		sed 's|/usr/local/bin/\(b[tl]econsole\|minigatt\)|$(PREFIX)/bin/\1|' init/runit/$$f/run > btconsole.service.tmp && \
		install -D -m 755 btconsole.service.tmp $(DESTDIR)$(RUNIT_SVDIR)/$$f/run && \
		install -D -m 755 init/runit/$$f/log/run $(DESTDIR)$(RUNIT_SVDIR)/$$f/log/run || exit 1; \
		[ -e $(DESTDIR)$(RUNIT_SVDIR)/$$f/conf ] || install -m 644 init/runit/$$f/conf $(DESTDIR)$(RUNIT_SVDIR)/$$f/conf; \
	done
	rm -f btconsole.service.tmp
	@echo "Next: ln -s $(RUNIT_SVDIR)/btconsole /var/service/   (Void; Artix: /run/runit/service/)"

# bluetoothd --compat opens the local SDP socket btconsole publishes its Serial Port record on.
install-sdp:
	install -D -m 644 init/systemd/bluetooth-compat.conf $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	@echo "Next: systemctl daemon-reload && systemctl restart bluetooth"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/btconsole $(DESTDIR)/usr/bin/btconsole $(DESTDIR)$(PREFIX)/bin/bleconsole $(DESTDIR)/usr/bin/bleconsole
	rm -f $(DESTDIR)$(PREFIX)/bin/minigatt $(DESTDIR)/usr/bin/minigatt $(DESTDIR)$(UNITDIR)/minigatt.service $(DESTDIR)/etc/init.d/minigatt
	rm -f $(DESTDIR)$(UNITDIR)/btconsole.service $(DESTDIR)$(UNITDIR)/btconsole-pairing.service $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	rm -f $(DESTDIR)$(UNITDIR)/bleconsole.service $(DESTDIR)/etc/init.d/bleconsole
	rm -f $(DESTDIR)/etc/init.d/btconsole $(DESTDIR)/etc/init.d/btconsole-pairing
	for f in btconsole btconsole-pairing bleconsole minigatt; do rm -f $(DESTDIR)$(RUNIT_SVDIR)/$$f/run $(DESTDIR)$(RUNIT_SVDIR)/$$f/log/run; done

# Unit tests (no Bluetooth needed); tests/ble.sh is the end-to-end test of bleconsole.
check: tests/kmsg-test tests/peers-test
	tests/kmsg-test
	tests/peers-test

tests/kmsg-test: tests/kmsg-test.c src/kmsg.c src/kmsg.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ tests/kmsg-test.c src/kmsg.c

# the peer table against a fake loop and backend (tests/peers-test.c)
tests/peers-test: tests/peers-test.c src/peers.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/peers-test.c src/peers.c

clean:
	rm -f btconsole bleconsole minigatt btconsole.service.tmp tests/kmsg-test tests/peers-test

.PHONY: all check install install-bin install-systemd install-procd install-openrc install-sysvinit install-runit install-sdp uninstall clean
