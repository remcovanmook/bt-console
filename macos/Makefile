# btconsole (Swift, IOBluetooth) and bleconsole (Swift, CoreBluetooth) for macOS. Needs the Xcode
# command line tools.
#   make              for this Mac
#   make universal    for Apple silicon and Intel Macs, macOS 12 and later (what releases ship)
PREFIX ?= /usr/local
VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo 0.1)
MACOS_MIN ?= 12.0
# Each is its main.swift and what the two share; the binaries land here, in macos/.
BT_SRC = src/btconsole/main.swift src/btconsole/forward.swift src/Common.swift
BLE_SRC = src/bleconsole/main.swift src/Common.swift

all: btconsole bleconsole

bleconsole: $(BLE_SRC) bleconsole.plist
	sed 's/@VERSION@/$(VERSION)/' bleconsole.plist > .bleconsole.plist
	swiftc -O -o $@ $(BLE_SRC) -framework CoreBluetooth \
		-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker .bleconsole.plist
	codesign -s - -f $@

btconsole: $(BT_SRC) Info.plist
	sed 's/@VERSION@/$(VERSION)/' Info.plist > .Info.plist
	swiftc -O -o $@ $(BT_SRC) -framework IOBluetooth \
		-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker .Info.plist
	codesign -s - -f $@

universal: $(BT_SRC) Info.plist $(BLE_SRC) bleconsole.plist
	sed 's/@VERSION@/$(VERSION)/' Info.plist > .Info.plist
	sed 's/@VERSION@/$(VERSION)/' bleconsole.plist > .bleconsole.plist
	for a in arm64 x86_64; do \
		swiftc -O -target $$a-apple-macos$(MACOS_MIN) -o .btconsole-$$a $(BT_SRC) -framework IOBluetooth \
			-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker .Info.plist || exit 1; \
		swiftc -O -target $$a-apple-macos$(MACOS_MIN) -o .bleconsole-$$a $(BLE_SRC) -framework CoreBluetooth \
			-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker .bleconsole.plist || exit 1; \
	done
	for b in btconsole bleconsole; do \
		lipo -create -output $$b .$$b-arm64 .$$b-x86_64 && rm -f .$$b-arm64 .$$b-x86_64 && \
		codesign -s - -f $$b || exit 1; \
	done

install: btconsole bleconsole
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole
	install -m 755 bleconsole $(DESTDIR)$(PREFIX)/bin/bleconsole

clean:
	rm -f btconsole bleconsole .Info.plist .bleconsole.plist .btconsole-arm64 .btconsole-x86_64 .bleconsole-arm64 .bleconsole-x86_64

.PHONY: all universal install clean
