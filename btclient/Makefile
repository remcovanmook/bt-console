# btclient: the console client without the server, the forwarding and D-Bus (btclient.c says what
# it has). Not part of btconsole's packages or releases: build it where it is needed.
#
#   make                 static, with the C library CC brings (small with musl, large with glibc)
#   make GATT= KEYS=     without the GATT service as a fallback, without logins with an ssh key
#   make OWN=            without own.c and btshare: only for machines where bluetoothd always runs
#   make BTSHARE=DIR     a checkout of btshare to use (default: btshare-src here, fetched by btshare.sh)
#   make HARDEN=1        the stack protector, as btconsole's release builds have
#   ./cross-build.sh     for a list of targets, with zig
# btclient's own version, from its own tags: btclient-vX.Y.Z (release.sh)
VERSION ?= $(shell git describe --tags --match 'btclient-v[0-9]*' --always --dirty 2>/dev/null | sed 's/^btclient-//')
ifeq ($(VERSION),)
VERSION := 0.1
endif
CFLAGS  ?= -Os
override CFLAGS += -Wall -Wextra -Wno-unused-parameter -DVERSION='"$(VERSION)"' -ffunction-sections -fdata-sections \
		   -fno-asynchronous-unwind-tables -fno-unwind-tables -fomit-frame-pointer
SRCS    := btclient.c ../src/term.c
HDRS    := btclient.h $(wildcard ../src/*.h)

# The adapter itself, where no bluetoothd and no btconsole serve has it (own.c): keys, power,
# scanning and pairing, through btshare, the library for programs that share an adapter. Its
# sources are in BTSHARE, fetched at a fixed commit if they are not there (btshare.sh), and only
# the parts btclient uses are compiled.
OWN     ?= 1
BTSHARE ?= btshare-src
ifneq ($(OWN),)
SRCS    += own.c
BTS     := claim mgmt addr keys join item scan channel pairing helper
# Where btshare's helper is installed: it lets the members of its group scan and pair without being root.
HELPER  ?= /usr/libexec/btshare-helper
override CFLAGS += -I$(BTSHARE)/include -DBTS_NO_ADVERT -DBTS_NO_LISTEN -DBTS_NO_GATT -DBTS_NO_GATT_CLIENT -DBTS_HELPER='"$(HELPER)"'
else
override CFLAGS += -DBTCLIENT_NO_OWN
endif
# From btconsole's own sources: the box's GATT service when neither stream opens, and logins with
# an ssh key.
GATT    ?= 1
KEYS    ?= 1
ifneq ($(GATT),)
SRCS    += ../src/gatt.c ../src/telnet.c ../src/util.c
override CFLAGS += -DBTCLIENT_GATT
endif
ifneq ($(KEYS),)
SRCS    += ../src/clientauth.c ../src/sshagent.c ../src/sshkey.c ../src/sha256.c ../src/uecc.c \
	   ../src/vendor/monocypher/monocypher.c ../src/vendor/monocypher/monocypher-ed25519.c
override CFLAGS += -DBTCLIENT_KEYS
endif

# printf without floating point, in place of the C library's (printf.c says why): for what the
# sources above use of it. Without them nothing calls printf at all.
ifneq ($(GATT)$(KEYS)$(OWN),)
SRCS    += printf.c
endif

ifdef HARDEN
override CFLAGS += -fPIE -fstack-protector-strong
LDFLAGS ?= -static-pie -s
else
override CFLAGS += -fno-stack-protector
LDFLAGS ?= -static -s
endif
# The stack: a Linux without an MMU gives a program exactly what its PT_GNU_STACK asks for, and zig's
# default there is 16 MB.
STACK   ?= 65536
override LDFLAGS += -Wl,--gc-sections -Wl,--build-id=none -Wl,-z,norelro -Wl,-z,stack-size=$(STACK) $(LDEXTRA)

all: btclient

OBJS    := $(patsubst %.c,obj/%.o,$(notdir $(SRCS)))
OBJS    += $(patsubst %,obj/bts_%.o,$(BTS))
vpath %.c . ../src ../src/vendor/monocypher

obj/%.o: %.c $(HDRS) Makefile
	@mkdir -p obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# no builtins: the compiler mustn't know better what printf is
obj/printf.o: printf.c Makefile
	@mkdir -p obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -fno-builtin -U_FORTIFY_SOURCE -c -o $@ $<

# btshare's sources: fetched once, and compiled under names of their own (btconsole has a pairing.c too)
$(BTSHARE)/include/btshare.h:
	./btshare.sh $(BTSHARE)
$(patsubst %,$(BTSHARE)/src/%.c,$(BTS)): $(BTSHARE)/include/btshare.h ;
obj/own.o: $(BTSHARE)/include/btshare.h

obj/bts_%.o: $(BTSHARE)/src/%.c $(wildcard $(BTSHARE)/src/*.h $(BTSHARE)/include/*.h) Makefile
	@mkdir -p obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

btclient: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS)

clean:
	rm -rf btclient obj

.PHONY: all clean
