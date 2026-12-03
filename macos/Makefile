# btconsole for macOS (Swift, IOBluetooth). Needs the Xcode command line tools.
#   make              for this Mac
#   make universal    for Apple silicon and Intel Macs, macOS 12 and later (what releases ship)
PREFIX ?= /usr/local
VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo 0.1)
MACOS_MIN ?= 12.0

btconsole: btconsole.swift Info.plist
	sed 's/@VERSION@/$(VERSION)/' Info.plist > .Info.plist
	swiftc -O -o $@ btconsole.swift -framework IOBluetooth \
		-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker .Info.plist
	codesign -s - -f $@

universal: btconsole.swift Info.plist
	sed 's/@VERSION@/$(VERSION)/' Info.plist > .Info.plist
	for a in arm64 x86_64; do \
		swiftc -O -target $$a-apple-macos$(MACOS_MIN) -o .btconsole-$$a btconsole.swift -framework IOBluetooth \
			-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker .Info.plist || exit 1; \
	done
	lipo -create -output btconsole .btconsole-arm64 .btconsole-x86_64
	rm -f .btconsole-arm64 .btconsole-x86_64
	codesign -s - -f btconsole

install: btconsole
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole

clean:
	rm -f btconsole .Info.plist .btconsole-arm64 .btconsole-x86_64

.PHONY: universal install clean
