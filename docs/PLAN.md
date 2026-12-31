# Plans

Work that is designed but not built. [DESIGN.md](DESIGN.md) describes what is.

## Link keys without pairing

**Status:** built for Linux boxes and clients, over Bluetooth LE ([LINK-KEYS.md](LINK-KEYS.md)). Still to come: service access to devices in the field, with keys made from a master key and a console that is on the air only when asked for; and Classic, which needs two adapters with Secure Connections over Classic to test.

## One client: the rest

**Status:** `btconsole NAME` connects over RFCOMM or Bluetooth LE on Linux, macOS and Windows ([DESIGN.md](DESIGN.md#the-console-over-ble)). Still to come:

- **Only transports that are paired should race.** An attempt on a transport that isn't paired yet can make the OS ask to pair. Linux can't tell from bluetoothd which transport a device is bonded over (without the experimental bearer interfaces), so its client races any box with a public address over both.
- **The same box over both on macOS:** CoreBluetooth gives no LE address, so the client finds the box's LE side by its name. From 0.7.2 the box says its address in the pong and the link report (`addr=`), and the client checks it against the address it has, and keeps it as the box's classic address when a paired device has it. Still to come: finding the LE side by that address rather than by the name, which needs a first connection to hear it.

## Port forwarding: the rest

**Status:** the box and the Linux, macOS and Windows clients are built ([FORWARDING.md](FORWARDING.md)). Still to come:

- **An SDP record** for the forward channels, and the LE PSM in the GATT service as the console's is, so that a client finds a PSM other than 0x1001 or 0xc5, or an RFCOMM channel other than 23, without being told.
- **LE downloads from the box** depend on how many packets its controller sends per connection event (about 5 from the BPI-R4's MediaTek): measure other controllers, and whether a longer event (the central's connection event length) or a shorter interval for bulk transfers alone is worth having.
- **Measure** between better controllers, to see how close a forward gets to the channel's rate; and from a Mac, whether L2CAP in basic mode beats RFCOMM's 0.5 Mbit/s enough to be worth its missing flow control.
- **UDP behind a copy over RFCOMM:** a device's RFCOMM channels share one link, and a datagram waits seconds behind a running download. A smaller window for bulk channels, or UDP on an L2CAP channel of its own where the client has one.

The alternatives considered, and why a forward over L2CAP won:

- **BNEP (Bluetooth PAN):** IP over Bluetooth as the spec has it. It needs bluetoothd's network plugin on the box, which the own backend leaves out by design, bridge or NAT configuration on both ends, and client support is uneven: some systems offer only the role that shares their own connection. And it reaches every port on the box.
- **PPP over Bluetooth (PPPoB):** `pppd` on both ends over a stream, as dial-up networking did over RFCOMM. It brings `pppd` and its configuration to both ends, HDLC framing over a stream, only the link's encryption, and like BNEP a whole IP path where a list of ports is what was wanted.
