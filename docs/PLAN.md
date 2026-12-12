# Plans

Work that is designed but not built. [DESIGN.md](DESIGN.md) describes what is.

## One client

**Status:** proposed, not built. `btconsole NAME` connects over RFCOMM or BLE. On Linux, macOS and Windows alike, one binary; there is no `bleconsole`.

### Why

The user has to know which transport a box has and pick the binary for it, and the two clients keep separate hosts files (`~/.btconsole/hosts` with classic addresses, `~/.bleconsole/hosts` with LE addresses or, on macOS, CoreBluetooth IDs). On each platform the two share the terminal side already (`src/console.c`, `macos/src/Common.swift`, `windows/wincon.c`); what differs is only how the byte stream is opened.

### Connecting: happy eyeballs, carefully

A losing Bluetooth attempt isn't free, as a losing TCP connection is. Subscribing to the GATT service starts a session on the server, which withdraws its advertisement and disconnects other centrals; an attempt on a transport that isn't paired yet can make the OS ask to pair; and two attempts at once share one radio. So the race is narrow:

1. **Only the two stream transports race:** RFCOMM and the L2CAP channel (LE, 150–500 ms from a paired Mac). The GATT service is never part of the race: if the LE side finds no PSM characteristic, or the channel fails, it doesn't subscribe, and the service is used only once RFCOMM has failed too, or for a box that has nothing else.
2. **Only transports that are paired race.** A box not paired yet is paired over one transport first ([below](#pairing)), and the race starts from the next connection.
3. **Start the expected winner:** the last winner for this box, from the hosts file. With no history: the L2CAP channel where the box is known over LE, otherwise RFCOMM.
4. **Start the other after a head start, or at once when the first fails.** The head start is this box's usual time to connect over the first transport, from the hosts file, and 1.2 s without one: an RFCOMM connection takes 400 to 1,200 ms even when all is well (1,169 ms from the i1340P's other adapter), so a shorter one would start the second attempt nearly every time.
5. **The first open, encrypted byte stream wins.**
6. **Close the loser completely before the session starts:** its socket, its pending connection (`cancelPeripheralConnection` on macOS), and its link where the client opened one. The wake-up CR, and with it the session, goes only to the winner. A loser that already reached the server gets no session (it waits for input), and the daemon drops a link nobody uses.
7. **Remember** the winner and its time in the hosts file.

Two cases known now:

- **macOS with a classic link to the box already up** reaches the GATT service over classic, where the L2CAP channel can't exist. The client checks for that link first (`IOBluetoothDevice.isConnected()`) and, if it's there, takes RFCOMM.
- **A box that connected back to the client** (bluetoothd's auto-connect) shows up as an LE link with the client as peripheral. The client can't undo that; the server's policies have to.

`-v` (or `BTCONSOLE_DEBUG`) says which attempt started when, which won, and why the other lost.

### Knowing the box

One hosts file, `~/.btconsole/hosts`, a line per box, made for the race:

```
nanopi classic=AA:BB:CC:DD:EE:FF le=AA:BB:CC:DD:EE:FF/public last=l2cap l2cap_ms=310 rfcomm_ms=1150
```

The LE identity is an address and type on Linux and Windows, the CoreBluetooth ID on macOS; a serial adapter has `profile=NAME`. Fields the client doesn't know are kept as they are.

- **A name** is looked up in the hosts file, among the paired devices, and in an LE scan (Linux, macOS): a scan costs a few seconds, so it runs only if the hosts file has nothing for LE.
- **The same box over both:** on Linux and Windows the box's LE address is its public classic address, so they match. macOS gives no LE address, so the client matches by name the first time, and after that by the box's address, which the server puts in the pong and the link report (`addr=`, new).
- **Serial adapters** (Airconsole, Nordic UART and the other profiles in [BLE.md](BLE.md#adapters-it-knows)) are LE only, and use the service: nothing races. Classic serial adapters (SPP) are RFCOMM only.

### Pairing

One pairing gives keys for both transports: the side that pairs derives the other's (cross-transport key derivation). Which transport to pair over first is to be measured, not assumed: pairing over LE first is what macOS does with our boxes today and gives a working classic key, but how reliably each OS derives the other key, either way round, isn't known yet. Test both orders on Linux, macOS and Windows, and pair first over the one that works everywhere.

### Options

- `--no-rfcomm`, `--no-ble`: only the other; the same flags as the server's. `--no-channel`: LE through the service only.
- The rest are the two clients' options together; they don't collide except `-c/--count`, which means the same in both. Options for LE only (`--profile`, `--write`, `--notify`, `--pace`, `--raw`, `--random`, `--encrypt`) imply `--no-rfcomm`.
- `btconsole ping --all` pings over each transport the box has, one after the other, so that a box can be checked on both; `btconsole ping` pings over the race's winner.
- `btconsole scan` lists what an LE scan and the paired classic devices find, one line per box, with the transports it has. `btconsole --list` stays.

### Per platform

- **Linux** (`src/btconsole.c`, `src/bleconsole.c`): kernel sockets for both; one `poll()` loop races them.
- **macOS** (`macos/src/btconsole/main.swift`, `macos/src/bleconsole/main.swift`, `Common.swift`): IOBluetooth for RFCOMM, CoreBluetooth for LE, in one process on the main run loop. One binary also means one Bluetooth permission prompt per terminal app instead of two.
- **Windows** (`windows/btconsole.c`, `windows/bleconsole.c`): Winsock for RFCOMM, the desktop GATT functions (`BluetoothGATT*`) for LE. Those reach only devices added in Settings, offer no scan and no L2CAP channel, so there is nothing to race: RFCOMM, and the service when the box has no RFCOMM.

## Port forwarding: the rest

**Status:** the Linux client and the box are built ([FORWARDING.md](FORWARDING.md)). Still to come:

- **The macOS client:** IOBluetooth opens classic L2CAP channels (`openL2CAPChannelSync` on the PSM). macOS may not offer ERTM; the box then gets basic mode, where its relay reads on regardless (FORWARDING.md, "How it works"), and the Mac's side has to keep reading the channel as fast as it comes.
- **The Windows client, over RFCOMM:** Winsock's Bluetooth sockets do RFCOMM only. The forward would run there as one RFCOMM connection per forwarded connection, on a channel of the box's own, with the same request line and the same UDP wrapper; the box needs a second RFCOMM listener for it.
- **An SDP record** for the forward channel, so that a client finds a PSM other than 0x1001 without being told.
- **Low Energy as a fallback,** for a box whose controller has no BR/EDR: the same over LE credit-based channels, the PSM named in the GATT service as the console's is. A few tens of kB/s.
- **A console and forwards in one client process,** as `ssh -L` gives a shell with its forwards; today that is two `btconsole` commands on one link.
- **Measure** between better controllers and from a Mac, to see how close a forward gets to the channel's rate.

The alternatives considered, and why a forward over L2CAP won:

- **BNEP (Bluetooth PAN):** IP over Bluetooth as the spec has it. It needs bluetoothd's network plugin on the box, which the own backend leaves out by design, bridge or NAT configuration on both ends, and client support is uneven: some systems offer only the role that shares their own connection. And it reaches every port on the box.
- **PPP over Bluetooth (PPPoB):** `pppd` on both ends over a stream, as dial-up networking did over RFCOMM. It brings `pppd` and its configuration to both ends, HDLC framing over a stream, only the link's encryption, and like BNEP a whole IP path where a list of ports is what was wanted.
