# The console over Bluetooth Low Energy

RFCOMM needs Classic Bluetooth on both ends. For clients that can't do RFCOMM (iPhones and iPads above all), and for boxes or adapters that have only LE, `btconsole serve` offers the same console over Bluetooth Low Energy:

- **The server:** `btconsole serve` offers the login console as a Nordic UART Service, and on an L2CAP channel next to it. On by default; `--no-ble` turns it off. Linux.
- **The client:** `btconsole NAME` connects over RFCOMM or LE, whichever opens first ([the README](../README.md#connect) has how it picks). It is also a terminal on BLE serial adapters: an Airconsole LE, an HM-10, an RN4870, anything with a Nordic UART Service. Linux, macOS and Windows.

## Adapters it knows

BLE has no serial port profile. Every vendor has a GATT service with one characteristic to write to and one that notifies. `btconsole --profiles` lists the ones it knows; the table is `src/ble-profiles.inc`.

| Profile | Devices | Service | Write | Notify |
|---|---|---|---|---|
| `nus` | Nordic UART Service: `btconsole serve`, nRF5x, Adafruit Bluefruit, most "BLE UART" firmware | `6e400001-b5a3-f393-e0a9-e50e24dcca9e` | `6e400002-…` | `6e400003-…` |
| `airconsole` | Get Console Airconsole (LE, 2.0, Mini, TS) | `0f1e4b13-16d2-4396-bf25-000000000000` | `…0001` | `…0001` |
| `microchip` | Microchip/ISSC Transparent UART: RN4870/71, BM70/71 | `49535343-fe7d-4ae5-8fa9-9fafd205e455` | `49535343-8841-…` | `49535343-1e4d-…` |
| `hm10` | HM-10, CC254x, JDY-08 and clones (DSD TECH) | `ffe0` | `ffe1` | `ffe1` |
| `jdy33` | JDY-33 | `ffe0` | `ffe2` | `ffe1` |
| `feasycom` | Feasycom modules | `fff0` | `fff2` | `fff1` |
| `ublox` | u-blox Serial Port Service, without credits | `2456e1b9-26e2-8f83-e744-f34f01e9d701` | `…d703` | `…d703` |
| `laird` | Laird/Ezurio Virtual Serial Port | `569a1101-b87f-490c-92cb-11ba5ea5167c` | `569a2001-…` | `569a2000-…` |
| `ti` | TI Serial Port Service (UART-BLE bridge) | `f000c0e0-0451-4000-b000-000000000000` | `f000c0e1-…` | `f000c0e1-…` |
| `esp` | Espressif `ble_spp_server` example | `abf0` | `abf1` | `abf2` |

The first profile whose service and characteristics the device has is used; `-p NAME` picks one. The UUIDs come from the vendors' published specifications and, for the Airconsole, its iOS SDK.

**An adapter that isn't in the table:** a vendor service with exactly one writable and one notifying characteristic is tried as it is. Otherwise name them: `btconsole --service UUID --write UUID --notify UUID NAME`. `btconsole` lists the services it found when it finds none it knows. The options for serial adapters (`-p`, `--service`, `-b`, `--raw`, `--pace`, `-r`, `--encrypt`) mean LE only: no RFCOMM attempt.

### Airconsole

The Airconsole's BLE stream is Telnet with the Com Port Control Option (RFC 2217), as on its TCP port: `0xff` is doubled, and the baud rate travels in the stream.

```bash
btconsole -b 115200 airconsole-4f      # 115200 8N1; without -b the adapter's own setting stays
btconsole --raw airconsole-4f          # plain bytes, for firmware that doesn't do Telnet
```

It takes writes with a response, 20 bytes at a time, and needs no pairing, so its link isn't encrypted (see [Security](SECURITY.md#bluetooth-low-energy)).

## The client

```bash
btconsole scan                  # paired devices, and BLE serial adapters in range (-a: every LE device)
btconsole nanopi                # by name, or a unique part of it
btconsole AA:BB:CC:DD:EE:FF     # by address (-r: it is a random address, LE only)
btconsole --no-rfcomm nanopi    # LE only; --no-channel: through the service
btconsole ping --all nanopi     # a pong over each transport in turn (Linux and macOS; a serial adapter doesn't answer)
btconsole --dmesg nanopi        # a server run with --kmsg: the buffered kernel log first
```

`~.` at the start of a line quits. A name found in a scan is saved in `~/.btconsole/hosts`, with `le=` for its LE address (on macOS its ID) and `profile=` for a serial adapter's kind.

| | Linux | macOS | Windows |
|---|---|---|---|
| How | its own GATT client on an L2CAP socket (`src/gatt.c`) | CoreBluetooth (`macos/src/btconsole/le.swift`) | Windows' GATT functions for desktop programs (`windows/gatt.c`) |
| Finding devices | `btconsole scan`, through bluetoothd, or without it through `btconsole serve` or btshare | `btconsole scan` | add the device in Settings first; `btconsole scan` lists them |
| A device is known by | address, `public` or `random` | a UUID macOS makes up, valid on that Mac only | address |
| Packet size | what the two agree on, up to 514 bytes | what macOS agreed on | 20 bytes |
| A `btconsole serve` box | RFCOMM and its L2CAP channel race | RFCOMM and its L2CAP channel race | RFCOMM, then its service |
| `le=` in the hosts file | `ADDRESS/public` or `/random` | the ID | `ADDRESS` |

**Linux.** The connection doesn't go through bluetoothd: `btconsole` opens the ATT channel itself, as `gatttool` did. That needs no D-Bus for a session (without a system bus it still connects by address), always uses the LE side of a dual-mode box, and gives writes real backpressure. bluetoothd is only asked for scans and names. Where it doesn't run, the client asks `btconsole serve` for a scan (root, or its `--control-group`), and where that doesn't run either, it scans through btshare itself (root). A device that wants an encrypted link gets one when it says so; `--encrypt` asks first. A random address that isn't in bluetoothd's cache needs `-r`. `--pace MS` slows pasted text down for adapters that drop it. A connection attempt gives up after 20 s.

**macOS.** macOS asks once per terminal app for Bluetooth access, and shows its own pairing dialog where a device wants one. Connecting takes 2 to 5 s through a service, well under a second over the channel. With a classic link to the box already up, the client takes RFCOMM: CoreBluetooth would reach the service over that link, where there is no L2CAP channel. A box with no `le=` yet is looked for by name in a scan when the LE attempt starts.

**Windows.** The functions used only reach devices Windows has added (Settings → Bluetooth & devices → Add device), so there is no scan. They don't tell the packet size either, so writes are 20 bytes: fine for typing, slow for pasting. Windows doesn't say when a device disconnects; `btconsole` asks every 2 seconds. Windows can't pair from these functions: the box is added in Settings (Show all devices) during pairing mode, which pairs over LE and gives both keys ([PAIRING.md](PAIRING.md#windows)). Against a btconsole box the client uses RFCOMM, and the service only with `--no-rfcomm`; `btconsole scan` reads only what Windows has cached. A PC paired over Classic only would lose its pairing on the box after its first LE link. A serial adapter hasn't been tried.

## The server

`btconsole serve` offers the console over BLE on the adapter it serves, next to RFCOMM, with the same options, pairing, devices, passkey and [access list](../README.md#access-list). A device that connects and turns notifications on gets the login prompt. It needs an LE-capable controller, and with bluetoothd, **BlueZ 5.62 or later**.

- **Under bluetoothd,** it registers the Nordic UART Service with bluetoothd and advertises it under the box's name.
- **Without bluetoothd, on the [share backend](../README.md#without-bluez),** btshare's GATT server has the service, beside the services of other programs on the adapter, and the daemon advertises through btshare. Notifications go only to the device they're for.
- **With `--backend own`** (in a build with `make OWN=1`)**,** the daemon's own GATT server has the service, and it advertises itself. Each connection's ATT is handled on its own.

Either way it advertises every 100 to 150 ms, not every 1.28 s as bluetoothd and the kernel would: a client's connection waits for an advertisement. A kernel before 5.11 has no way to set the interval, and the own backend then advertises at the kernel's.

### The connection interval

An LE link runs in connection events, one every connection interval: the central (the client) and the peripheral (the box) meet, exchange what they have, and sleep until the next. The central picks the interval: macOS 30 ms, Linux 30 to 50 ms. The box sends only when the central polls it, and its controller decides how much fits in one event, so what comes from the box is limited by the number of events a second: a 2 MB download to a Mac took 82 s at 30 ms and 41 s at 15. The other way too: a Mac sends at most five packets in an event, whatever the interval. On the 2M PHY with the 247-byte segments the box asks for, five packets and their acknowledgements take about 7 ms, and the rest of the event goes unused. Some events carry four or fewer, so a Mac sends about 1000 bytes per event on average, and 3 MB from a Mac to the box took 93 s at 30 ms and 47 s at 15 (0.51 Mbit/s). That budget is the Mac's, not the link's. Two clients on one Mac to the same box share one link and its five packets; with uploads to two boxes at once the Mac sent about 72 KB/s in all, against 64 KB/s to one box. Both times the transfer that started first took nearly all of it: the other got about one packet per event until the first finished.

So the box asks for 15 ms (`le-interval`, default `15-15`): a device that connects with an interval outside it is sent a request to change, which macOS and Linux accept. It is set on each adapter through the kernel's default system configuration (kernel 5.10 or later), under either backend, and applies to the connections the adapter makes too. macOS refuses a minimum under 15 ms, and a range narrower than 15 ms other than 15-15 (to `7.5-7.5` and to `11.25-11.25` it answers that it accepts, and keeps its 30 ms), so 15 ms is as fast as a Mac goes; Linux and Windows clients take less (`7.5-15`). A shorter interval costs radio time while the link is up, idle or not, which on a chip that does Wi-Fi as well is taken from Wi-Fi.

**Pairing:** `sudo btconsole pairing --now` opens pairing mode, `btconsole devices` lists and removes devices. Both characteristics need an encrypted link, and a device that isn't bonded is refused. Pair from the client:

- **Linux:** in bluetoothctl during pairing mode: `scan on`, then `pair ADDRESS`.
- **macOS:** `btconsole NAME` during pairing mode; the system asks. A box the Mac hasn't paired with is reached through the GATT service alone: that is where macOS pairs over LE. Over RFCOMM it would pair over classic only, and over the L2CAP channel it doesn't pair at all.
- **iOS:** connect during pairing mode; the system asks.
- **Windows:** add the box in Settings during pairing mode (Add device → Bluetooth → Show all devices).

One pairing covers both: a device that paired over BLE also has the key for RFCOMM on that adapter (both sides derive it). That is why pairing mode makes the box discoverable over BLE only: a computer that found it over classic would pair over classic, get no BLE key, and lose its pairing on the box after its first BLE connection. [PAIRING.md](PAIRING.md) has the details.

**How the link is protected:** every session starts with a line such as `[btconsole] link encrypted: Secure Connections, 16-byte key, Just Works pairing`, from the server's report (and, on Linux, what the client's kernel says). LE legacy pairing, a short key or an unencrypted link get a red warning before the login prompt. A serial adapter sends no report; the Linux client then judges the link from its own kernel, and the macOS and Windows clients, which can't, warn that the link may not be encrypted. See [the README](../README.md#encryption).

**Its own name:** `name NAME` in `/etc/btconsole/btconsole.conf` advertises NAME instead of the adapter's name, so that a list of devices shows the BLE console apart from the box's classic Bluetooth. The address stays the adapter's: a client that already knows the box by it may go on showing the old name. A long name can be cut short in the advertisement (`NanoPi-R76S` shows as `NanoPi-R76`), since the 128-bit service UUID leaves little room; a unique part of the name is enough for `btconsole NAME`.

**From a phone:** any BLE terminal app that knows the Nordic UART Service. Apps that show the terminal-size query as text (`78` before the prompt): `no-winsize`.

### The L2CAP channel: btconsole's own clients

Next to the service, the server listens on an L2CAP channel (LE credit-based flow control, PSM `0xc3`; `psm N` picks another, `psm 0` turns it off), as it listens on an RFCOMM channel. It names the PSM in a third characteristic of the service, under the UUID Apple defined for that (`abdd3056-28fa-441d-a470-55a75a52553a`). `btconsole` on Linux and macOS reads it and opens the channel instead of subscribing; a phone app or the Windows client doesn't know it and uses the service.

What the channel gives:

- **a session for each connection**, where the service has one;
- **a stream with flow control** straight into the session: no packets to cut output into, nothing lost when output comes fast;
- **a quick start:** from a paired Mac, 150 to 500 ms to connect, against 2 to 5 s through the service.

The kernel only accepts the channel on an encrypted link, and the server checks, as for the service, that the device is bonded. `btconsole --no-channel NAME` uses the service all the same.

The two don't mix: while sessions are open on the channel a session through the service is refused; while the service has its session, the channel refuses.

### The service: one session

This is about sessions through the GATT service: phone apps, the Windows client, `--no-channel`. The service runs **one session at a time**, and takes input **per write, checking which device wrote it**, so another device can't type into a session.

Under bluetoothd there is more to it. Before BlueZ 5.69, bluetoothd's GATT server has one notification stream per characteristic, not per device: every central that subscribed receives what a session prints. From 5.69 on each device gets its own, but bluetoothd only starts a session for a bonded device when it asks for a notification socket, and it doesn't ask again for a device whose subscription it remembers. So under bluetoothd the server:

- **withdraws the advertisement** while a session is open, so nobody new can connect;
- **disconnects any other central** connected to that adapter when a session starts, and any that connects during it;
- **ends the session when the device's LE link goes down**;
- **registers the service anew** after each session, which makes bluetoothd forget the subscriptions, so the device's next session starts.

If something else on the box advertises (another GATT service, an LE audio role), don't count on the console being the only thing a central reaches. [SECURITY.md](SECURITY.md#bluetooth-low-energy) has the rest.

**Stable handles:** macOS remembers a paired device's GATT handles. Under bluetoothd the server asks for the handles it had (the service's `Handle` property) and keeps the number in `/var/lib/btconsole/ble-handle`; the own backend puts the service at the same handles. So they stay the same across sessions, restarts and backends. If bluetoothd has given those handles to something else they move after all, and the macOS client says what to do.

### How a session runs

The session is btconsole's (`src/session.c`): pty, getty, terminal size, idle timeout, ping, access list, enrolment passkey. Through the service, the daemon bridges it: it cuts the session's output into notifications of at most MTU − 3 bytes, paced, and hands each write to the session. Under bluetoothd, `AcquireNotify` on the TX characteristic starts the session and gives the daemon a socket for the notifications (`src/bluez.c`); on the own backend the GATT server does it all itself (`src/gattd.c`).

Throughput through the service is a few kB/s at best: enough for a console, slow for `dmesg`. On the L2CAP channel a session has nothing in between; from a Mac about 10 kB/s, held back by the few credits macOS hands out.

## Troubleshooting

- **`Encryption is insufficient` when pairing:** the box still has keys for this device, and bluetoothd doesn't pair again with a device it knows (`JustWorksRepairing = never`). Remove it on the box (`btconsole devices remove NAME`), then pair during pairing mode. Pairing mode's log says so too.
- **Pairing problems,** a device the box forgot, or RFCOMM working but LE refused: [PAIRING.md](PAIRING.md#troubleshooting).
- **A Mac paired over classic won't pair over LE** (`Peer removed pairing information`): macOS derives a Low Energy key from the classic pairing, which the box doesn't have. Forget the box in the Mac's Bluetooth settings, then `btconsole NAME` during pairing mode.
- **RFCOMM refused after pairing over LE:** the adapter has to be connectable, which `btconsole serve` sees to on the adapters it serves. On an adapter it doesn't serve, the kernel only takes classic connections from devices that paired over classic Bluetooth.
- **Paired clients suddenly locked out** after an interactive `bluetoothctl` ran on the box: it registers an agent with a keyboard and display, and the box then asks for an authenticated pairing that the key from pairing mode isn't. Open pairing mode once to put it back, then remove the client on the box and pair again. A desktop's Bluetooth settings can do the same.
- **A phone that isn't paired is dropped** when it connects outside pairing mode; Android apps report that as GATT status 19.
- **`closed without a pong` right after the last session ended:** under bluetoothd, through the service, a device that is back within a moment can get its session from the old registration and lose it. Try again, or use the channel.
- **`Failed to encrypt the connection` from a Mac:** now and then one attempt fails; the next one works.
- **`Function not implemented` when connecting:** the kernel's way of reporting a connection that failed to establish, usually a weak signal.

**Controllers with known problems:**
- **Realtek on a UART** (`hci_uart_h5`, e.g. the NanoPi R76S's RTL8822CS on a vendor 6.1 kernel): the controller can reset itself when advertising is turned off (`hardware error 0x00`). The kernel brings it back, and `btconsole serve` keeps listening.
- **RTL8851BU** USB sticks (Wi-Fi and Bluetooth in one, `rtw89_usb`): the Wi-Fi driver's Bluetooth coexistence code can stall the kernel while the Wi-Fi side is associated.
- **"CSR" clones** (`0a12:0001` reporting Bluetooth 5.3): they can't advertise (`Command Disallowed`), so they can't serve; as clients their scanner gets stuck.
