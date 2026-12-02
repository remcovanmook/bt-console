# btconsole for macOS (Swift, IOBluetooth). Needs the Xcode command line tools.
PREFIX ?= /usr/local

btconsole: btconsole.swift Info.plist
	swiftc -O -o $@ btconsole.swift -framework IOBluetooth \
		-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker Info.plist
	codesign -s - -f $@

install: btconsole
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole

clean:
	rm -f btconsole

.PHONY: install clean
