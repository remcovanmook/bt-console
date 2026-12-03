# btconsole: build on the target (needs only a C compiler; libsystemd for the D-Bus features).
PREFIX    ?= /usr/local
SYSCONFDIR ?= /etc
UNITDIR   ?= $(SYSCONFDIR)/systemd/system
VERSION   ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo 0.1)
CFLAGS    ?= -O2 -g
# "override": these stay when CFLAGS is given on the command line (make CFLAGS=-Os).
override CFLAGS += -Wall -Wextra -Wno-unused-parameter -DVERSION='"$(VERSION)"'
# D-Bus features (pairing mode, btconsole devices, connecting by a paired device's name) use
# sd-bus (libsystemd-dev / systemd-devel). DBUS=0 builds without them.
DBUS      ?= 1
SRCS      := src/btconsole.c src/enrol.c src/sha512crypt.c src/term.c
ifeq ($(DBUS),1)
SRCS      += src/pairing.c src/devices.c
override CFLAGS += -DHAVE_SDBUS $(shell pkg-config --cflags libsystemd 2>/dev/null)
override LDLIBS += $(shell pkg-config --libs libsystemd 2>/dev/null || echo -lsystemd)
endif

all: btconsole

btconsole: $(SRCS) src/bt.h src/devices.h src/enrol.h src/sha512crypt.h src/term.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS) $(LDLIBS)

install: btconsole
	install -D -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole
	sed 's|@PREFIX@|$(PREFIX)|g' systemd/btconsole.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/btconsole.service
	sed 's|@PREFIX@|$(PREFIX)|g' systemd/btconsole-pairing.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/btconsole-pairing.service
	rm -f btconsole.service.tmp
	@echo "Next: systemctl daemon-reload && systemctl enable --now btconsole"
	@echo "Pairing by button: set BTCONSOLE_PAIRING_OPTS in /etc/default/btconsole, then enable btconsole-pairing"
	@echo "For the SDP record (macOS clients): make install-sdp"

# bluetoothd --compat opens the local SDP socket btconsole publishes its Serial Port record on.
install-sdp:
	install -D -m 644 systemd/bluetooth-compat.conf $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	@echo "Next: systemctl daemon-reload && systemctl restart bluetooth"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/btconsole
	rm -f $(DESTDIR)$(UNITDIR)/btconsole.service $(DESTDIR)$(UNITDIR)/btconsole-pairing.service $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf

clean:
	rm -f btconsole btconsole.service.tmp

.PHONY: all install install-sdp uninstall clean
