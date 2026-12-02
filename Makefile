# btconsole: build on the target (needs a C compiler and libbluetooth-dev / bluez-libs-devel).
PREFIX    ?= /usr/local
SYSCONFDIR ?= /etc
UNITDIR   ?= $(SYSCONFDIR)/systemd/system
VERSION   ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo 0.1)
CFLAGS    ?= -O2 -g
CFLAGS    += -Wall -Wextra -Wno-unused-parameter -DVERSION='"$(VERSION)"'
LDLIBS    += -lbluetooth

all: btconsole

btconsole: src/btconsole.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

install: btconsole
	install -D -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole
	install -D -m 755 scripts/bt-pair-window $(DESTDIR)$(PREFIX)/sbin/bt-pair-window
	sed 's|@PREFIX@|$(PREFIX)|g' systemd/btconsole.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/btconsole.service
	rm -f btconsole.service.tmp
	@echo "Next: systemctl daemon-reload && systemctl enable --now btconsole"
	@echo "For the SDP record (macOS clients): make install-sdp"

# bluetoothd --compat opens the local SDP socket btconsole publishes its Serial Port record on.
install-sdp:
	install -D -m 644 systemd/bluetooth-compat.conf $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	@echo "Next: systemctl daemon-reload && systemctl restart bluetooth"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/btconsole $(DESTDIR)$(PREFIX)/sbin/bt-pair-window
	rm -f $(DESTDIR)$(UNITDIR)/btconsole.service $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf

clean:
	rm -f btconsole btconsole.service.tmp

.PHONY: all install install-sdp uninstall clean
