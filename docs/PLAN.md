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

## A tunnel for WireGuard

**Status:** proposed, not built. Out-of-band IP to a box over Bluetooth: when the box's network is down, `ssh`, `scp`, `rsync` and a web UI work, not only a tty. Over Classic Bluetooth it carries about 1 Mbit/s, measured: enough for a shell, a web UI and files of a few megabytes.

### The idea

WireGuard needs a carrier for datagrams, and an L2CAP channel is one: it keeps message boundaries (one SDU in, one SDU out; `SOCK_SEQPACKET` on Linux), so one SDU carries one WireGuard UDP packet, with no framing of our own.

```
 laptop: wg ── UDP 127.0.0.1:P ── relay ══ L2CAP over BR/EDR ══ btconsole serve ── UDP 127.0.0.1:51820 ── wg
```

- **The carrier: a classic L2CAP channel,** basic mode, on a PSM of its own (dynamic, 0x1001 or above), published in an SDP record next to the console's Serial Port record. The SDU size is set to 1500 or more, WireGuard's MTU to about 1420 (its overhead is 60 bytes per packet over IPv4, 80 over IPv6).
- **The box:** `btconsole serve` listens on that PSM. Each connection gets a UDP socket to the local WireGuard port (`tunnel-port 51820`); SDUs go to it as datagrams, its datagrams come back as SDUs. No pty, no session process: a relay in the main loop.
- **The relay never blocks on the channel.** It reads UDP all the time and keeps a short queue toward L2CAP, dropping the oldest packet when it is full; WireGuard and TCP inside it recover from a drop, not from a stalled loop. Both ends need this.
- **The client:** `btconsole --tunnel NAME LOCALPORT` finds the PSM by SDP, opens the channel and relays between it and a UDP socket on localhost. The WireGuard peer's `Endpoint` is `127.0.0.1:LOCALPORT`. WireGuard doesn't know what carries it.
- **Low Energy as a fallback:** the same relay over an LE credit-based channel, its PSM named in the GATT service as the console's is, for a box with an LE-only controller. A few tens of kB/s: a shell, not file transfers.

### What protects it

- **WireGuard does the cryptography:** a peer without its key gets nothing, and the tunnel's traffic is safe even over a weakly paired link (legacy pairing, E0, a short key).
- **The bond still gates the channel:** only bonded devices may open it, checked as for the console, so a stranger in range can't reach the WireGuard port at all.
- **A separate grant:** a shell login and a network path are different things to give a device. The access list gets an option for it (`tunnel`), off unless a device's line says so. The tunnel is off on the box unless `tunnel-port` is set.

### Limits

- **Throughput** is shared with whatever else uses the radio: a console session on the same link, and on combo chips (Wi-Fi and Bluetooth in one) the Wi-Fi side's coexistence scheduling.
- **Platforms:**
  - Linux: kernel L2CAP sockets.
  - macOS: IOBluetooth opens classic L2CAP channels (`openL2CAPChannelSync`).
  - Windows: Winsock's Bluetooth sockets do RFCOMM only. There the tunnel needs RFCOMM with a length prefix on each packet, which the box would then also offer on a channel of its own.
  - iOS: no classic Bluetooth for apps; not planned.
- **Both backends** offer it: the channel is a kernel socket, and the SDP record goes where the console's goes.

### The alternatives

- **BNEP (Bluetooth PAN):** IP over Bluetooth as the spec has it. It needs bluetoothd's network plugin on the box, which the own backend leaves out by design, bridge or NAT configuration on both ends, and client support is uneven: some systems offer only the role that shares their own connection.
- **PPP over Bluetooth (PPPoB):** `pppd` on both ends over a stream, as dial-up networking did over RFCOMM. The nearest alternative: no WireGuard needed, and RFCOMM reaches Windows. But it brings `pppd` and its configuration to both ends, HDLC framing over a stream, and only the Bluetooth link's encryption, so it inherits every weakness of how the devices paired.

### Measured

A throwaway relay (Python, blocking, no queue) on one Linux host, between a CSR-clone USB dongle and an Intel controller, both EDR 2 Mbps; WireGuard in userspace (`wireguard-go`), MTU 1420, SDU size 2048:

| | Throughput |
|---|---|
| L2CAP alone, 1400-byte SDUs | 1.1–1.25 Mbit/s |
| TCP through WireGuard (`iperf3`) | 0.77 Mbit/s one way, 0.91 the other |
| UDP through WireGuard, 1.5 Mbit/s offered | 1.07 Mbit/s, 20% lost |
| Round trip (`ping`) | 20–30 ms, 13–42 ms range |

The radio sets the ceiling, about 1.2 Mbit/s with this dongle. The loss under load was in the relay: while a blocking send waited for the channel, UDP overflowed its socket buffer. Connecting took 0.8–1.7 s.

### Next

Measure between better controllers and from a Mac, with a relay that queues, to see how close TCP gets to the channel's rate.
