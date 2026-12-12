# btconsole: build on the target (needs a C compiler; and git, meson, ninja and gperf for basu).
PREFIX    ?= /usr/local
SYSCONFDIR ?= /etc
UNITDIR   ?= $(SYSCONFDIR)/systemd/system
VERSION   ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo 0.1)
CFLAGS    ?= -O2 -g
# Static: the console is what you reach for when the box is broken, so it needs nothing from
# userspace at runtime, not even ld.so. (LDFLAGS= on the command line builds it dynamic.)
LDFLAGS   ?= -static
# "override": these stay when CFLAGS is given on the command line (make CFLAGS=-Os).
override CFLAGS += -Wall -Wextra -Wno-unused-parameter -DVERSION='"$(VERSION)"'
# bluetoothd's D-Bus (the daemon's bluetoothd backend, btconsole devices, connecting by name,
# bleconsole scan) goes through sd-bus, from basu (sd-bus without systemd), built by tools/basu.sh
# into BASU and linked in statically. Where there is no bluetoothd or no system bus, the binaries
# find that out when they run.
BASU      ?= build/native/prefix
LIBBASU   := $(BASU)/lib/libbasu.a
# What btconsole and bleconsole share: sessions, the terminal loop, the enrolment passkey.
COMMON    := src/access.c src/console.c src/enrol.c src/kmsg.c src/link.c src/linkreport.c src/session.c src/sha512crypt.c src/term.c src/util.c
SRCS      := src/btconsole.c src/serve.c src/rfcomm.c src/control.c src/ev.c src/adapter.c src/peers.c src/links.c src/own.c src/gattd.c src/sdp.c src/ble.c src/bluez.c src/pairing.c src/devices.c src/forward.c $(COMMON)
BLE_SRCS  := src/bleconsole.c src/gatt.c src/telnet.c src/devices.c src/blescan.c $(COMMON)
override CFLAGS += -I$(BASU)/include -pthread
override LDLIBS += $(LIBBASU) -pthread -lrt -lm

all: btconsole bleconsole

HDRS      := $(wildcard src/*.h)

$(LIBBASU):
	tools/basu.sh $(BASU)

btconsole: $(SRCS) $(HDRS) $(LIBBASU)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS) $(LDLIBS)

# bleconsole: the same over Bluetooth Low Energy (docs/BLE.md)
bleconsole: $(BLE_SRCS) $(HDRS) src/ble-profiles.inc $(LIBBASU)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(BLE_SRCS) $(LDLIBS)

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

install: btconsole bleconsole install-$(INIT) install-conf

install-bin: btconsole bleconsole
	install -D -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole
	install -D -m 755 bleconsole $(DESTDIR)$(PREFIX)/bin/bleconsole

# the configuration file, if there is none yet
install-conf:
	[ -e $(DESTDIR)$(SYSCONFDIR)/btconsole/btconsole.conf ] || \
		install -D -m 644 init/conf/btconsole.conf $(DESTDIR)$(SYSCONFDIR)/btconsole/btconsole.conf

install-systemd: install-bin
	sed 's|@PREFIX@|$(PREFIX)|g' init/systemd/btconsole.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/btconsole.service
	rm -f btconsole.service.tmp
	@echo "Next: systemctl daemon-reload && systemctl enable --now btconsole"
	@echo "Options: $(SYSCONFDIR)/btconsole/btconsole.conf; with bluetoothd, for macOS clients' SDP record: make install-sdp"

# OpenWrt keeps its programs in /usr/bin.
install-procd: PREFIX = /usr
install-procd: install-bin
	install -D -m 755 init/openwrt/btconsole.init $(DESTDIR)/etc/init.d/btconsole
	[ -e $(DESTDIR)/etc/config/btconsole ] || install -D -m 644 init/openwrt/btconsole.config $(DESTDIR)/etc/config/btconsole
	@echo "Next: /etc/init.d/btconsole enable && /etc/init.d/btconsole start"
	@echo "Pairing on an OpenWrt button: init/openwrt/btconsole.button (gpio-button-hotplug), or button in btconsole.conf"

install-openrc: install-bin
	sed 's|/usr/local/bin/btconsole|$(PREFIX)/bin/btconsole|' init/openrc/btconsole > btconsole.service.tmp
	install -D -m 755 btconsole.service.tmp $(DESTDIR)$(SYSCONFDIR)/init.d/btconsole
	rm -f btconsole.service.tmp
	@echo "Next: rc-update add btconsole default && rc-service btconsole start"

install-sysvinit: install-bin
	sed 's|/usr/local/bin/btconsole|$(PREFIX)/bin/btconsole|' init/sysvinit/btconsole > btconsole.service.tmp
	install -D -m 755 btconsole.service.tmp $(DESTDIR)$(SYSCONFDIR)/init.d/btconsole
	rm -f btconsole.service.tmp
	@echo "Next: update-rc.d btconsole defaults && service btconsole start"

install-runit: install-bin
	sed 's|/usr/local/bin/btconsole|$(PREFIX)/bin/btconsole|' init/runit/btconsole/run > btconsole.service.tmp
	install -D -m 755 btconsole.service.tmp $(DESTDIR)$(RUNIT_SVDIR)/btconsole/run
	install -D -m 755 init/runit/btconsole/log/run $(DESTDIR)$(RUNIT_SVDIR)/btconsole/log/run
	rm -f btconsole.service.tmp
	@echo "Next: ln -s $(RUNIT_SVDIR)/btconsole /var/service/   (Void; Artix: /run/runit/service/)"

# bluetoothd --compat opens the local SDP socket btconsole publishes its Serial Port record on.
install-sdp:
	install -D -m 644 init/systemd/bluetooth-compat.conf $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	@echo "Next: systemctl daemon-reload && systemctl restart bluetooth"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/btconsole $(DESTDIR)/usr/bin/btconsole $(DESTDIR)$(PREFIX)/bin/bleconsole $(DESTDIR)/usr/bin/bleconsole
	rm -f $(DESTDIR)$(UNITDIR)/btconsole.service $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	rm -f $(DESTDIR)/etc/init.d/btconsole $(DESTDIR)$(RUNIT_SVDIR)/btconsole/run $(DESTDIR)$(RUNIT_SVDIR)/btconsole/log/run

# Unit tests (no Bluetooth needed).
check: tests/kmsg-test tests/peers-test tests/access-test
	tests/kmsg-test
	tests/peers-test
	tests/access-test

tests/kmsg-test: tests/kmsg-test.c src/kmsg.c src/kmsg.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ tests/kmsg-test.c src/kmsg.c

# the access list, sessions and forward= (tests/access-test.c)
tests/access-test: tests/access-test.c src/access.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/access-test.c src/access.c

# the peer table against a fake loop and backend (tests/peers-test.c)
tests/peers-test: tests/peers-test.c src/peers.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/peers-test.c src/peers.c

clean:
	rm -f btconsole bleconsole btconsole.service.tmp tests/kmsg-test tests/peers-test tests/access-test

.PHONY: all check install install-bin install-conf install-systemd install-procd install-openrc install-sysvinit install-runit install-sdp uninstall clean
