# bleconsole: the console over Bluetooth Low Energy

`btconsole` uses RFCOMM, which needs Classic Bluetooth on both ends. `bleconsole` is its counterpart for Bluetooth Low Energy, and does two things:

- **A client for BLE serial adapters:** `bleconsole NAME` is a terminal on an Airconsole LE, an HM-10, an RN4870, anything with a Nordic UART Service. Linux, macOS and Windows.
- **A server:** `bleconsole serve` offers the box's login console as a Nordic UART Service, for clients that can't do RFCOMM (iPhones and iPads above all) and for boxes with a BLE-only controller. Linux.

The two fit each other: `bleconsole NAME` connects to a box running `bleconsole serve`, with terminal size, `~.` and `ping` as in btconsole.

## Adapters it knows

BLE has no serial port profile. Every vendor has a GATT service with one characteristic to write to and one that notifies. `bleconsole --profiles` lists the ones it knows; the table is `src/ble-profiles.inc`.

| Profile | Devices | Service | Write | Notify |
|---|---|---|---|---|
| `nus` | Nordic UART Service: `bleconsole serve`, nRF5x, Adafruit Bluefruit, most "BLE UART" firmware | `6e400001-b5a3-f393-e0a9-e50e24dcca9e` | `6e400002-…` | `6e400003-…` |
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

**An adapter that isn't in the table:** a vendor service with exactly one writable and one notifying characteristic is tried as it is. Otherwise name them: `bleconsole --service UUID --write UUID --notify UUID NAME`. `bleconsole` lists the services it found when it finds none it knows.

### Airconsole

The Airconsole's BLE stream is Telnet with the Com Port Control Option (RFC 2217), as on its TCP port: `0xff` is doubled, and the baud rate travels in the stream.

```bash
bleconsole -b 115200 airconsole-4f     # 115200 8N1; without -b the adapter's own setting stays
bleconsole --raw airconsole-4f         # plain bytes, for firmware that doesn't do Telnet
```

It takes writes with a response, 20 bytes at a time, and needs no pairing, so its link isn't encrypted (see [Security](SECURITY.md#bluetooth-low-energy)).

## The client

```bash
bleconsole scan                 # BLE serial adapters in range (-a: every LE device)
bleconsole nanopi               # by name, or a unique part of it
bleconsole AA:BB:CC:DD:EE:FF    # by address (-r: it is a random address)
bleconsole ping nanopi          # is a bleconsole server there? (a serial adapter doesn't answer)
bleconsole --dmesg nanopi       # a server run with --kmsg: the buffered kernel log first
```

`~.` at the start of a line quits. A name found in a scan is saved in `~/.bleconsole/hosts`.

| | Linux | macOS | Windows |
|---|---|---|---|
| How | its own GATT client on an L2CAP socket (`src/gatt.c`) | CoreBluetooth (`macos/src/bleconsole/main.swift`) | Windows' GATT functions for desktop programs (`windows/bleconsole.c`) |
| Finding devices | `bleconsole scan`, through bluetoothd | `bleconsole scan` | add the device in Settings first; `bleconsole --list` |
| A device is known by | address, `public` or `random` | a UUID macOS makes up, valid on that Mac only | address |
| Packet size | what the two agree on, up to 514 bytes | what macOS agreed on | 20 bytes |
| A `bleconsole serve` | its L2CAP channel | its L2CAP channel | its service |
| Hosts file | `name address public\|random [profile]` | `name ID [profile]` | `name address [profile]` |

**Linux.** The connection doesn't go through bluetoothd: `bleconsole` opens the ATT channel itself, as `gatttool` did. That needs no D-Bus for a session (a `DBUS=0` build still connects by address), always uses the LE side of a dual-mode box, and gives writes real backpressure. bluetoothd is only asked for scans and names. A device that wants an encrypted link gets one when it says so; `--encrypt` asks first. A random address that isn't in bluetoothd's cache needs `-r`. `--pace MS` slows pasted text down for adapters that drop it. A connection attempt gives up after 20 s.

**macOS.** macOS asks once per terminal app for Bluetooth access, and shows its own pairing dialog where a device wants one. Connecting takes 2 to 5 s through a service, well under a second over the channel.

**Windows.** The functions used only reach devices Windows has added (Settings → Bluetooth & devices → Add device), so there is no scan. They don't tell the packet size either, so writes are 20 bytes: fine for typing, slow for pasting. Windows doesn't say when a device disconnects; `bleconsole` asks every 2 seconds. The Windows client hasn't been run against real hardware.

## The server

```bash
sudo systemctl enable --now bleconsole     # or: the installer with --ble
```

`bleconsole serve` registers a Nordic UART Service with bluetoothd and advertises it under the box's name. Under [minigatt](../README.md#without-bluez-minigatt) it asks minigatt to do the same, with the same options, for as long as it runs. A device that connects and turns notifications on gets the login prompt. It needs **BlueZ 5.62 or later** and an LE-capable controller; `btconsole serve` can run next to it.

**Pairing** is btconsole's: `sudo btconsole pairing --now` opens pairing mode, `btconsole devices` lists and removes devices, `btconsole passkey` sets the enrolment passkey, and the [access list](../README.md#access-list) applies as for btconsole. Both characteristics need an encrypted link, and a device that isn't bonded is refused. Pair from the client:

- **Linux:** `bleconsole --encrypt NAME` during pairing mode.
- **macOS, iOS:** connect during pairing mode; the system asks.
- **Windows:** add the box in Settings during pairing mode.

One pairing covers both: a device that paired over BLE also has the key for `btconsole` on that adapter (the box derives it).

**How the link is protected:** every session starts with a line such as `[bleconsole] link encrypted: Secure Connections, 16-byte key, Just Works pairing`, from the server's report (and, on Linux, what the client's kernel says). LE legacy pairing, a short key or an unencrypted link get a red warning before the login prompt. A serial adapter sends no report; the Linux client then judges the link from its own kernel, and the macOS and Windows clients, which can't, warn that the link may not be encrypted. See [the README](../README.md#encryption).

**Its own name:** `bleconsole serve --name NAME` advertises NAME instead of the adapter's name, so that a list of devices shows the BLE console apart from the box's classic Bluetooth. The address stays the adapter's: a client that already knows the box by it may go on showing the old name. A long name can be cut short in the advertisement (`NanoPi-R76S` shows as `NanoPi-R76`), since the 128-bit service UUID leaves little room; a unique part of the name is enough for `bleconsole NAME`.

**Its own address** isn't possible on the same adapter: bluetoothd's GATT server listens on the adapter's public address only. For an address of its own, give BLE its own adapter (`--adapter`).

**From a phone:** any BLE terminal app that knows the Nordic UART Service. Apps that show the terminal-size query as text (`78` before the prompt): `bleconsole serve --no-winsize`.

**Options** go in `BLECONSOLE_OPTS` in `/etc/default/btconsole` (OpenRC: `/etc/conf.d/bleconsole`; OpenWrt: `option ble '1'` and `ble_opts` in `/etc/config/btconsole`). `bleconsole serve --help` lists them.

### The L2CAP channel: bleconsole's own clients

Next to the service, `bleconsole serve` listens on an L2CAP channel (LE credit-based flow control, PSM `0xc3`; `--psm N` picks another, `--psm 0` turns it off), as `btconsole serve` listens on an RFCOMM channel. It names the PSM in a third characteristic of its service, under the UUID Apple defined for that (`abdd3056-28fa-441d-a470-55a75a52553a`). `bleconsole` on Linux and macOS reads it and opens the channel instead of subscribing; a phone app or the Windows client doesn't know it and uses the service.

What the channel gives:

- **a session for each connection**, eight at most, where the service has one;
- **a stream with flow control** straight into the session: no packets to cut output into, no bridge process, nothing lost when output comes fast;
- **none of the service's state in bluetoothd:** no subscription that a bonded device's next session trips over, no handles a Mac can remember wrongly;
- **a quick start:** from a paired Mac, 150 to 500 ms to connect, against 2 to 5 s through the service.

The kernel only accepts the channel on an encrypted link, and `bleconsole serve` checks, as for the service, that the device is bonded. `bleconsole --no-channel NAME` uses the service all the same.

The two don't mix: while sessions are open on the channel a session through the service is refused, since it would take the advertisement away and disconnect the other devices; while the service has its session, the channel refuses.

### The service: one session, and no other central

This is about sessions through the GATT service: phone apps, the Windows client, `--no-channel`.

Before BlueZ 5.69, bluetoothd's GATT server has one notification stream per characteristic, not per device: every central that subscribed receives what a session prints. From 5.69 on each device gets its own, but bluetoothd only starts a session for a bonded device when it asks for a notification socket, and it doesn't ask again for a device whose subscription it remembers. `bleconsole serve` therefore:

- runs **one session at a time**;
- **withdraws the advertisement** while a session is open, so nobody new can connect;
- **disconnects any other central** connected to that adapter when a session starts;
- takes input **per write, checking which device wrote it**, so another device can't type into a session;
- **registers the service anew** after each session, which makes bluetoothd forget the subscriptions, so the device's next session starts.

What remains: if something else on the box advertises (another GATT service, an LE audio role), a second central can connect during a session. It is disconnected only when the next session starts, and until then it could subscribe and read along, if it is bonded: the characteristic needs encryption. Don't run other connectable LE services on a box whose console matters. [SECURITY.md](SECURITY.md#bluetooth-low-energy) has the rest.

**Stable handles:** macOS remembers a paired device's GATT handles. The service asks bluetoothd for the handles it had (its `Handle` property) and keeps the number in `/var/lib/btconsole/ble-handle`, so they stay the same across sessions and restarts. If bluetoothd has given those handles to something else they move after all, and the macOS client says what to do.

### How a session runs

```
bluetoothd ── datagram sockets ── bridge ── stream socket ── session (pty, getty)
```

`AcquireNotify` on the TX characteristic starts a session: bluetoothd hands over a socket and the MTU. A bridge process (`src/blebridge.c`) turns the session's byte stream into packets of at most MTU − 3 bytes, 8 ms apart (`--gap`), since bluetoothd drops notifications when its queue is full and doesn't say so. The session itself is btconsole's (`src/session.c`): pty, getty, terminal size, idle timeout, ping, access list, enrolment passkey. When it ends, the device is disconnected, the service is registered anew and the advertisement returns.

Throughput through the service is a few kB/s at best: enough for a console, slow for `dmesg`. On the L2CAP channel a session is `btconsole`'s without anything in between; from a Mac about 10 kB/s, held back by the few credits macOS hands out.

## Troubleshooting

- **`Encryption is insufficient` when pairing:** the box still has keys for this device, and bluetoothd doesn't pair again with a device it knows (`JustWorksRepairing = never`). Remove it on the box (`btconsole devices remove NAME`), then pair during pairing mode. Pairing mode's log says so too.
- **A Mac paired for btconsole won't pair for bleconsole** (`Peer removed pairing information`): macOS derives a Low Energy key from the classic pairing, which the box doesn't have. Forget the box in the Mac's Bluetooth settings, then connect during pairing mode.
- **`btconsole` refused after pairing through `bleconsole`:** the adapter has to be connectable, which `btconsole serve` sees to on the adapters it serves. On an adapter it doesn't serve, the kernel only takes classic connections from devices that paired over classic Bluetooth.
- **Paired clients suddenly locked out** after an interactive `bluetoothctl` ran on the box: it registers an agent with a keyboard and display, and the box then asks for an authenticated pairing that the key from pairing mode isn't. Open pairing mode once to put it back, then remove the client on the box and pair again. A desktop's Bluetooth settings can do the same.
- **A phone that isn't paired is dropped** when it connects outside pairing mode; Android apps report that as GATT status 19.
- **`closed without a pong` right after the last session ended:** through the service, a device that is back within a moment can get its session from the old registration and lose it. Try again, or use the channel, which has no such moment.
- **`Failed to encrypt the connection` from a Mac:** now and then one attempt fails; the next one works.
- **`Function not implemented` when connecting:** the kernel's way of reporting a connection that failed to establish, usually a weak signal.

**Controllers with known problems:**
- **Realtek on a UART** (`hci_uart_h5`, e.g. the NanoPi R76S's RTL8822CS on a vendor 6.1 kernel): the controller can reset itself when advertising is turned off (`hardware error 0x00`). The kernel brings it back, and `btconsole serve` keeps listening.
- **RTL8851BU** USB sticks (Wi-Fi and Bluetooth in one, `rtw89_usb`): the Wi-Fi driver's Bluetooth coexistence code can stall the kernel while the Wi-Fi side is associated.
- **"CSR" clones** (`0a12:0001` reporting Bluetooth 5.3): they can't advertise (`Command Disallowed`), so they can't serve; as clients their scanner gets stuck.

## Tests

```bash
pip install dbus-next      # and dbus-daemon
make && sh tests/ble.sh
```

`tests/mock-bluez.py` plays bluetoothd on a private D-Bus and the radio on a Unix socket (`BLECONSOLE_ATT_SOCKET`): as a box, it relays between the client's ATT connection and the server's registered GATT application; as a dongle, it is an HM-10, an Airconsole or an unknown adapter that echoes in upper case.
