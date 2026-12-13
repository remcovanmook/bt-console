# Plans

Work that is designed but not built. [DESIGN.md](DESIGN.md) describes what is.

## One client: the rest

**Status:** `btconsole NAME` connects over RFCOMM or Bluetooth LE on Linux, macOS and Windows ([DESIGN.md](DESIGN.md#the-console-over-ble)). Still to come:

- **Only transports that are paired should race.** An attempt on a transport that isn't paired yet can make the OS ask to pair. Linux can't tell from bluetoothd which transport a device is bonded over (without the experimental bearer interfaces), so its client races any box with a public address over both.
- **The same box over both on macOS:** CoreBluetooth gives no LE address, so the client finds the box's LE side by its name. The server could put its address in the pong and the link report (`addr=`), for the client to match on.
- **Which transport to pair over first:** one pairing gives keys for both (cross-transport key derivation), but how reliably each OS derives the other key, either way round, isn't known yet. Test both orders on Linux, macOS and Windows, and say in the README which to use.
- **A box that connected back to the client** (bluetoothd's auto-connect after an LE session, `PreferredBearer=last-used`) holds an LE link the client then can't open its own over (`EBUSY` on Linux). The server's policies have to prevent it.

## Port forwarding: the rest

**Status:** the box and the Linux, macOS and Windows clients are built ([FORWARDING.md](FORWARDING.md)). Still to come:

- **An SDP record** for the forward channels, so that a client finds a PSM other than 0x1001, or an RFCOMM channel other than 23, without being told.
- **Low Energy as a fallback,** for a box whose controller has no BR/EDR: the same over LE credit-based channels, the PSM named in the GATT service as the console's is. A few tens of kB/s.
- **A console and forwards in one client process,** as `ssh -L` gives a shell with its forwards; today that is two `btconsole` commands on one link.
- **Measure** between better controllers, to see how close a forward gets to the channel's rate; and from a Mac, whether L2CAP in basic mode beats RFCOMM's 0.5 Mbit/s enough to be worth its missing flow control.
- **UDP behind a copy over RFCOMM:** a device's RFCOMM channels share one link, and a datagram waits seconds behind a running download. A smaller window for bulk channels, or UDP on an L2CAP channel of its own where the client has one.

The alternatives considered, and why a forward over L2CAP won:

- **BNEP (Bluetooth PAN):** IP over Bluetooth as the spec has it. It needs bluetoothd's network plugin on the box, which the own backend leaves out by design, bridge or NAT configuration on both ends, and client support is uneven: some systems offer only the role that shares their own connection. And it reaches every port on the box.
- **PPP over Bluetooth (PPPoB):** `pppd` on both ends over a stream, as dial-up networking did over RFCOMM. It brings `pppd` and its configuration to both ends, HDLC framing over a stream, only the link's encryption, and like BNEP a whole IP path where a list of ports is what was wanted.
