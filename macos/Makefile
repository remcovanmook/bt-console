# btconsole for macOS (Swift: IOBluetooth for RFCOMM, CoreBluetooth for LE). Needs the Xcode command line tools.
#   make              for this Mac
#   make universal    for Apple silicon and Intel Macs, macOS 12 and later (what releases ship)
PREFIX ?= /usr/local
VERSION ?= $(shell git describe --tags --match 'v[0-9]*' --always --dirty 2>/dev/null || echo 0.1)
MACOS_MIN ?= 12.0
# The binary lands here, in macos/.
SRC = src/btconsole/main.swift src/btconsole/rfcomm.swift src/btconsole/le.swift src/btconsole/hosts.swift \
	src/btconsole/forward.swift src/btconsole/login.swift src/Common.swift
# The key login, in C, shared with the Linux and Windows clients (src/clientauth.c and what it uses)
CSRC = ../src/clientauth.c ../src/sshagent.c ../src/sshkey.c ../src/sha256.c ../src/uecc.c \
	../src/vendor/monocypher/monocypher.c ../src/vendor/monocypher/monocypher-ed25519.c
CFLAGS ?= -O2 -Wall -Wextra -Wshadow
LINK = -framework IOBluetooth -framework CoreBluetooth \
	-Xlinker -sectcreate -Xlinker __TEXT -Xlinker __info_plist -Xlinker .Info.plist
SWIFTC = swiftc -O -import-objc-header src/bridge.h -Xcc -I../src
# the C objects for one architecture (ARCH empty: this Mac's) in .c-ARCH/
cobjs = mkdir -p .c-$(1) && for f in $(CSRC); do \
		clang $(CFLAGS) $(if $(1),-target $(1)-apple-macos$(MACOS_MIN)) -I../src -c $$f -o .c-$(1)/$$(basename $$f .c).o || exit 1; \
	done

all: btconsole

btconsole: $(SRC) $(CSRC) src/bridge.h Info.plist
	sed 's/@VERSION@/$(VERSION)/' Info.plist > .Info.plist
	$(call cobjs,)
	$(SWIFTC) -o $@ $(SRC) .c-/*.o $(LINK)
	codesign -s - -f $@

universal: $(SRC) $(CSRC) src/bridge.h Info.plist
	sed 's/@VERSION@/$(VERSION)/' Info.plist > .Info.plist
	$(call cobjs,arm64)
	$(call cobjs,x86_64)
	for a in arm64 x86_64; do \
		$(SWIFTC) -target $$a-apple-macos$(MACOS_MIN) -o .btconsole-$$a $(SRC) .c-$$a/*.o $(LINK) || exit 1; \
	done
	lipo -create -output btconsole .btconsole-arm64 .btconsole-x86_64 && rm -f .btconsole-arm64 .btconsole-x86_64
	codesign -s - -f btconsole

install: btconsole
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole

clean:
	rm -rf btconsole .Info.plist .btconsole-arm64 .btconsole-x86_64 .c-*

.PHONY: all universal install clean
