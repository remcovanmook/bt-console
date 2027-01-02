# btconsole: build on the target (needs a C compiler; and git, meson, ninja and gperf for basu).
PREFIX    ?= /usr/local
SYSCONFDIR ?= /etc
UNITDIR   ?= $(SYSCONFDIR)/systemd/system
# btconsole's tags are vX.Y.Z; btclient has its own (btclient-vX.Y.Z, btclient/release.sh)
VERSION   ?= $(shell git describe --tags --match 'v[0-9]*' --always --dirty 2>/dev/null || echo 0.1)
CFLAGS    ?= -O2 -g
# Static: the console is what you reach for when the box is broken, so it needs nothing from
# userspace at runtime, not even ld.so. (LDFLAGS= on the command line builds it dynamic.)
LDFLAGS   ?= -static
# "override": these stay when CFLAGS is given on the command line (make CFLAGS=-Os).
override CFLAGS += -Wall -Wextra -Wno-unused-parameter -DVERSION='"$(VERSION)"'
# where the binary looks for btconsole.conf, access and passkey: where install-conf puts them
override CFLAGS += -DSYSCONFDIR='"$(SYSCONFDIR)"'
# bluetoothd's D-Bus (the daemon's bluetoothd backend, btconsole devices, connecting by name,
# btconsole scan) goes through sd-bus, from basu (sd-bus without systemd), built by tools/basu.sh
# into BASU and linked in statically. Where there is no bluetoothd or no system bus, btconsole
# finds that out when it runs.
BASU      ?= build/native/prefix
LIBBASU   := $(BASU)/lib/libbasu.a
# SSH keys (sshkey.c) and what checks and makes their signatures: Monocypher (Ed25519, SHA-512)
# and micro-ecc (P-256), in src/vendor, with their licences there.
CRYPTO    := src/sshkey.c src/sha256.c src/uecc.c src/vendor/monocypher/monocypher.c \
	     src/vendor/monocypher/monocypher-ed25519.c
# The client's keys (ssh-agent, key files) and its side of a key login
CLIENTKEYS := src/sshagent.c src/clientauth.c
# The box's logins with a key or, for forwarding, a password: auth.c, pubkey.c, passwd.c, crypt.c
LOGIN     := src/auth.c src/pubkey.c src/passwd.c src/crypt.c
# The own backend (--backend own: the daemon owns the controller alone, with its own GATT and SDP
# servers) is built only with OWN=1. Without it the daemon runs through bluetoothd or, where there
# is none, on the share backend.
OWN       ?= 0
ifeq ($(OWN),1)
OWNSRC    := src/own.c src/gattd.c src/sdp.c
override CFLAGS += -DOWN_BACKEND
else
OWNSRC    := src/own-none.c
endif
# The server (serve.c and what it runs), the client (btconsole.c: RFCOMM, and gatt.c, telnet.c,
# blescan.c for Bluetooth LE; hosts.c) and what both use.
SRCS      := src/btconsole.c src/serve.c src/rfcomm.c src/control.c src/ev.c src/adapter.c src/peers.c \
	     src/links.c $(OWNSRC) src/ble.c src/bluez.c src/pairing.c src/devices.c \
	     src/forward.c src/gatt.c src/telnet.c src/blescan.c src/nearby.c src/nearby-read.c src/hosts.c \
	     src/access.c src/console.c src/enrol.c src/kmsg.c src/link.c src/linkreport.c src/session.c \
	     src/sha512crypt.c src/term.c src/util.c src/linkkey.c src/givenkeys.c src/given.c src/keycmd.c src/ondemand.c \
	     $(CRYPTO) $(LOGIN) $(CLIENTKEYS)
override CFLAGS += -I$(BASU)/include -pthread
override LDLIBS += $(LIBBASU) -pthread -lrt -lm

# The share backend (src/share.c) uses btshare, the library for programs that share a Bluetooth
# adapter. Its sources are compiled in, from BTSHARE: a checkout of your own, or the one that
# btclient/btshare.sh fetches at a fixed commit. The parts btconsole has no use for are left out. The
# client scans through it too, where no bluetoothd runs (src/nearby.c).
BTSHARE   ?= btclient/btshare-src
BTS       := claim mgmt addr keys join item advert scan channel pairing sdp gatt helper
BTS_SRCS  := $(patsubst %,$(BTSHARE)/src/%.c,$(BTS))
SRCS      += src/share.c
override CFLAGS += -I$(BTSHARE)/include -DBTS_NO_GATT_CLIENT

all: btconsole

HDRS      := $(wildcard src/*.h)

$(LIBBASU):
	CC="$(CC)" tools/basu.sh $(BASU)

$(BTSHARE)/include/btshare.h:
	btclient/btshare.sh $(BTSHARE)
$(BTS_SRCS): $(BTSHARE)/include/btshare.h ;

btconsole: $(SRCS) $(BTS_SRCS) $(HDRS) src/ble-profiles.inc $(LIBBASU)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS) $(BTS_SRCS) $(LDLIBS)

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

install: btconsole install-$(INIT) install-conf install-man

# The man pages (man/): the client in section 1, the files in 5, the server and the admin
# commands in 8
MANDIR    ?= $(PREFIX)/share/man
MAN1      := man/btconsole.1
MAN5      := man/btconsole.conf.5 man/btconsole-access.5 man/btconsole-hosts.5
MAN8      := man/btconsole-serve.8 man/btconsole-devices.8
install-man:
	for f in $(MAN1); do install -D -m 644 $$f $(DESTDIR)$(MANDIR)/man1/$${f#man/}; done
	for f in $(MAN5); do install -D -m 644 $$f $(DESTDIR)$(MANDIR)/man5/$${f#man/}; done
	for f in $(MAN8); do install -D -m 644 $$f $(DESTDIR)$(MANDIR)/man8/$${f#man/}; done

install-bin: btconsole
	install -D -m 755 btconsole $(DESTDIR)$(PREFIX)/bin/btconsole

# the configuration file, if there is none yet
install-conf:
	[ -e $(DESTDIR)$(SYSCONFDIR)/btconsole/btconsole.conf ] || \
		install -D -m 644 init/conf/btconsole.conf $(DESTDIR)$(SYSCONFDIR)/btconsole/btconsole.conf

install-systemd: install-bin
	sed 's|@PREFIX@|$(PREFIX)|g' init/systemd/btconsole.service > btconsole.service.tmp
	install -D -m 644 btconsole.service.tmp $(DESTDIR)$(UNITDIR)/btconsole.service
	rm -f btconsole.service.tmp
	@echo "Next: systemctl daemon-reload && systemctl enable --now btconsole"
	@echo "Options: $(SYSCONFDIR)/btconsole/btconsole.conf; with bluetoothd, for RFCOMM programs that look the channel up (SDP): make install-sdp"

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
# bluetoothd's path is this system's: Debian's libexec, Arch's lib, ...
BLUETOOTHD ?= $(shell for p in /usr/libexec/bluetooth/bluetoothd /usr/lib/bluetooth/bluetoothd /usr/sbin/bluetoothd; do \
		[ -x $$p ] && echo $$p && break; done)
install-sdp:
	sed 's|/usr/libexec/bluetooth/bluetoothd|$(or $(BLUETOOTHD),/usr/libexec/bluetooth/bluetoothd)|' \
		init/systemd/bluetooth-compat.conf > bluetooth-compat.conf.tmp
	install -D -m 644 bluetooth-compat.conf.tmp $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	rm -f bluetooth-compat.conf.tmp
	@echo "Next: systemctl daemon-reload && systemctl restart bluetooth"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/btconsole $(DESTDIR)/usr/bin/btconsole
	rm -f $(DESTDIR)$(UNITDIR)/btconsole.service $(DESTDIR)$(UNITDIR)/bluetooth.service.d/btconsole-compat.conf
	rm -f $(DESTDIR)/etc/init.d/btconsole $(DESTDIR)$(SYSCONFDIR)/init.d/btconsole $(DESTDIR)$(RUNIT_SVDIR)/btconsole/run $(DESTDIR)$(RUNIT_SVDIR)/btconsole/log/run
	rm -f $(addprefix $(DESTDIR)$(MANDIR)/man1/,$(notdir $(MAN1))) $(addprefix $(DESTDIR)$(MANDIR)/man5/,$(notdir $(MAN5))) \
		$(addprefix $(DESTDIR)$(MANDIR)/man8/,$(notdir $(MAN8)))

# Unit tests (no Bluetooth needed).
check: tests/kmsg-test tests/peers-test tests/access-test tests/hosts-test tests/term-test tests/sshkey-test tests/login-test tests/ctl-test tests/nearby-test tests/link-test tests/linkkey-test tests/givenkeys-test
	tests/kmsg-test
	tests/peers-test
	tests/access-test
	tests/hosts-test
	tests/term-test
	tests/sshkey-test
	tests/login-test
	tests/ctl-test
	tests/nearby-test
	tests/link-test
	tests/linkkey-test
	tests/givenkeys-test
	tools/check-man.sh

tests/kmsg-test: tests/kmsg-test.c src/kmsg.c src/kmsg.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ tests/kmsg-test.c src/kmsg.c

# the access list, sessions and forward= (tests/access-test.c)
tests/access-test: tests/access-test.c src/access.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/access-test.c src/access.c

# the client's hosts file (tests/hosts-test.c)
tests/hosts-test: tests/hosts-test.c src/hosts.c src/hosts.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/hosts-test.c src/hosts.c

# the clients' pending-keys cursor (tests/term-test.c)
tests/term-test: tests/term-test.c src/term.c src/term.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/term-test.c src/term.c

# what an advertisement says, and the daemon's lines about it (tests/nearby-test.c)
tests/nearby-test: tests/nearby-test.c src/nearby-read.c src/gatt.c src/telnet.c src/util.c src/ble-profiles.inc $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/nearby-test.c src/nearby-read.c src/gatt.c src/telnet.c src/util.c

# what a link is encrypted with, and what the report makes of it (tests/link-test.c)
tests/link-test: tests/link-test.c src/link.c src/linkreport.c src/access.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/link-test.c src/link.c src/linkreport.c src/access.c

# a key given to both sides of a link, against OpenSSL's HKDF (tests/linkkey-test.c)
tests/linkkey-test: tests/linkkey-test.c src/linkkey.c $(CRYPTO) $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/linkkey-test.c src/linkkey.c $(CRYPTO)

# the given keys' files, and which side of a key a machine is (tests/givenkeys-test.c)
GIVENTEST := src/givenkeys.c src/linkkey.c src/link.c src/linkreport.c
tests/givenkeys-test: tests/givenkeys-test.c $(GIVENTEST) $(CRYPTO) $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/givenkeys-test.c $(GIVENTEST) $(CRYPTO)

# SSH keys and signatures, against ssh-keygen's (tests/sshkey-test.c, tests/sshkey/)
tests/sshkey-test: tests/sshkey-test.c $(CRYPTO) src/sshagent.c src/clientauth.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/sshkey-test.c $(CRYPTO) src/sshagent.c src/clientauth.c

# the box's login checks: shadow formats and rules, authorized_keys, a signed login (tests/login-test.c)
tests/login-test: tests/login-test.c $(LOGIN) $(CRYPTO) src/access.c src/util.c src/sha512crypt.c src/enrol.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc -DSTATE_DIR='"$(CURDIR)/tests/tries-test.d"' $(LDFLAGS) -o $@ tests/login-test.c $(LOGIN) $(CRYPTO) src/access.c src/util.c src/sha512crypt.c src/enrol.c

# Fuzzers for what reads the other end's bytes (tests/fuzz.c): the SDP and ATT servers, the Telnet
# decoder, a key's line, and the box's side of the forwarding control channel. They say something only under the
# sanitizers: make fuzz CC=gcc LDFLAGS= CFLAGS="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined"
FUZZ_INPUTS ?= 200000
# FUZZ_SEED=N: other inputs than the fixed ones (CI gives each run its own; the output names it)
FUZZ_SEED ?=
# no access list, passkey or control socket of this machine's: the lines fuzzed must not reach them
FUZZ_FLAGS := -Isrc -Wno-unused-function -Wno-unused-variable -Wno-unused-const-variable \
	      -USYSCONFDIR -DSYSCONFDIR='"/nonexistent/btconsole-fuzz"'
fuzz: tests/fuzz-sdp tests/fuzz-att tests/fuzz-telnet tests/fuzz-key tests/fuzz-ctl
	tests/fuzz-sdp $(FUZZ_INPUTS) $(FUZZ_SEED)
	tests/fuzz-att $(FUZZ_INPUTS) $(FUZZ_SEED)
	tests/fuzz-telnet $(FUZZ_INPUTS) $(FUZZ_SEED)
	tests/fuzz-key $(FUZZ_INPUTS) $(FUZZ_SEED)
	tests/fuzz-ctl $(FUZZ_INPUTS) $(FUZZ_SEED)

tests/fuzz-sdp: tests/fuzz.c src/sdp.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FUZZ_FLAGS) -DFUZZ_SDP $(LDFLAGS) -o $@ tests/fuzz.c

tests/fuzz-att: tests/fuzz.c src/gattd.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FUZZ_FLAGS) -DFUZZ_ATT $(LDFLAGS) -o $@ tests/fuzz.c

tests/fuzz-telnet: tests/fuzz.c src/telnet.c src/telnet.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FUZZ_FLAGS) -DFUZZ_TELNET $(LDFLAGS) -o $@ tests/fuzz.c

tests/fuzz-key: tests/fuzz.c src/linkkey.c $(CRYPTO) $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FUZZ_FLAGS) -DFUZZ_KEY $(LDFLAGS) -o $@ tests/fuzz.c $(CRYPTO)

# the control channel's lines reach the login's own code: the real access list, key and signature checks
FUZZ_CTL := src/access.c src/auth.c src/pubkey.c src/crypt.c src/sha512crypt.c src/ev.c src/linkreport.c $(CRYPTO) $(CLIENTKEYS)
tests/fuzz-ctl: tests/fuzz.c src/forward.c src/util.c $(FUZZ_CTL) $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FUZZ_FLAGS) -DFUZZ_CTL $(LDFLAGS) -o $@ tests/fuzz.c $(FUZZ_CTL)

# the box's side of the forwarding control channel, with what it must and must not answer: the
# fuzzer's harness (tests/fuzz.c), with assertions, and an access list of its own under tests/
tests/ctl-test: tests/fuzz.c src/forward.c src/util.c $(FUZZ_CTL) $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc -Wno-unused-function -Wno-unused-variable -Wno-unused-const-variable \
		-USYSCONFDIR -DSYSCONFDIR='"$(CURDIR)/tests/ctl-test.etc"' -DFUZZ_CTL -DCTL_TEST $(LDFLAGS) -o $@ tests/fuzz.c $(FUZZ_CTL)

# the peer table against a fake loop and backend (tests/peers-test.c)
tests/peers-test: tests/peers-test.c src/peers.c $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/peers-test.c src/peers.c

clean:
	rm -f btconsole btconsole.service.tmp bluetooth-compat.conf.tmp tests/kmsg-test tests/peers-test tests/access-test tests/hosts-test tests/term-test tests/sshkey-test tests/login-test tests/ctl-test tests/nearby-test tests/link-test tests/linkkey-test tests/givenkeys-test \
		tests/fuzz-sdp tests/fuzz-att tests/fuzz-telnet tests/fuzz-key tests/fuzz-ctl

.PHONY: all check fuzz install install-bin install-conf install-systemd install-procd install-openrc install-sysvinit install-runit install-sdp install-man uninstall clean
