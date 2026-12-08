# bleconsole: the console over Bluetooth Low Energy

`btconsole` uses RFCOMM, which needs Classic Bluetooth on both ends. `bleconsole` is its counterpart for Bluetooth Low Energy, and does two things:

- **A client for BLE serial adapters:** `bleconsole NAME` is a terminal on an Airconsole LE, an HM-10, an RN4870, anything with a Nordic UART Service. Linux, macOS and Windows.
- **A server:** `bleconsole serve` offers the box's login console as a Nordic UART Service, for clients that can't do RFCOMM (iPhones and iPads above all) and for boxes with a BLE-only controller. Linux.

The two fit each other: `bleconsole NAME` connects to a box running `bleconsole serve`, with terminal size, `~.` and `ping` as in btconsole.

## What is and isn't tested

Read this first.

- **Tested:** the Linux client and the server, end to end against a mock of bluetoothd and of three kinds of adapter (`tests/ble.sh`, 28 checks, also under ASan and UBSan). The mock stands in for the radio: the ATT protocol, the D-Bus interfaces and the session are real, the L2CAP socket and bluetoothd are not.
- **Not tested on a radio:** nothing here has run against real hardware yet. That covers the kernel's LE L2CAP socket and pairing, bluetoothd's GATT server and advertising, and every adapter in the table below.
- **macOS client:** written, not compiled. There was no Mac to build it on.
- **Windows client:** compiles and links for x64 and arm64; never run.
- **Airconsole:** its protocol comes from reading the vendor's iOS SDK, not from a device (see [below](#airconsole)).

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

The first profile whose service and characteristics the device has is used; `-p NAME` picks one.

**Sources:** the vendors' published specifications (Nordic's NUS documentation, Microchip's RN4870/71 user guide, the HM-10 and JDY data sheets, u-blox's Serial Port Service specification, Laird's VSP application note, TI's SPS reference design, Espressif's example in ESP-IDF) and, for the Airconsole, its iOS SDK.

**An adapter that isn't in the table:** a vendor service with exactly one writable and one notifying characteristic is tried as it is. Otherwise name them: `bleconsole --service UUID --write UUID --notify UUID NAME`. `bleconsole` lists the services it found when it finds none it knows.

### Airconsole

The Airconsole doesn't send the serial line's bytes as they are: its BLE stream is Telnet with the Com Port Control Option (RFC 2217), as on its TCP port. So `0xff` is doubled, and the baud rate travels in the stream:

```bash
bleconsole -b 115200 airconsole-4f     # 115200 8N1; without -b the adapter's own setting stays
bleconsole --raw airconsole-4f         # plain bytes, if this is wrong for your firmware
```

It takes writes with a response, 20 bytes at a time, and needs no pairing.

This was worked out by disassembling the vendor's iOS SDK (version 1.51), not by watching a device. If it misbehaves, `--raw` and a capture (`btmon`) will tell which part is wrong.

## The client

```bash
bleconsole scan                 # BLE serial adapters in range (-a: every LE device)
bleconsole nanopi               # by name, or a unique part of it
bleconsole AA:BB:CC:DD:EE:FF    # by address (-r: it is a random address)
bleconsole ping nanopi          # is a bleconsole server there? (a serial adapter doesn't answer)
```

`~.` at the start of a line quits. A name found in a scan is saved in `~/.bleconsole/hosts`.

| | Linux | macOS | Windows |
|---|---|---|---|
| How | its own GATT client on an L2CAP socket (`src/gatt.c`) | CoreBluetooth (`macos/bleconsole.swift`) | Windows' GATT functions for desktop programs (`windows/bleconsole.c`) |
| Finding devices | `bleconsole scan`, through bluetoothd | `bleconsole scan` | add the device in Settings first; `bleconsole --list` |
| A device is known by | address, `public` or `random` | a UUID macOS makes up, valid on that Mac only | address |
| Packet size | what the two agree on, up to 514 bytes | what macOS agreed on | 20 bytes |
| Hosts file | `name address public\|random [profile]` | `name ID [profile]` | `name address [profile]` |

**Linux.** The connection doesn't go through bluetoothd: `bleconsole` opens the ATT channel itself, as `gatttool` did. That needs no D-Bus for a session (a `DBUS=0` build still connects by address), always uses the LE side of a dual-mode box, and gives writes real backpressure. bluetoothd is only asked for scans and names. A device that wants an encrypted link gets one when it says so; `--encrypt` asks first. A random address that isn't in bluetoothd's cache needs `-r`. `--pace MS` slows pasted text down for adapters that drop it.

**macOS.** macOS asks once per terminal app for Bluetooth access, and shows its own pairing dialog where a device wants one.

**Windows.** The functions used only reach devices Windows has added (Settings → Bluetooth & devices → Add device), so there is no scan. They don't tell the packet size either, so writes are 20 bytes: fine for typing, slow for pasting. Windows doesn't say when a device disconnects; `bleconsole` asks every 2 seconds.

## The server

```bash
sudo systemctl enable --now bleconsole     # or: the installer with --ble
```

`bleconsole serve` registers a Nordic UART Service with bluetoothd and advertises it under the box's name. A device that connects and turns notifications on gets the login prompt. It needs **BlueZ 5.62 or later** and an LE-capable controller; `btconsole serve` can run next to it.

**Pairing** is btconsole's: `sudo btconsole pairing --now` opens pairing mode, `btconsole devices` lists and removes devices, `btconsole passkey` sets the enrolment passkey. Both characteristics need an encrypted link, and a device that isn't bonded is refused. Pair from the client:

- **Linux:** `bleconsole --encrypt NAME` during pairing mode.
- **macOS, iOS:** connect during pairing mode; the system asks.
- **Windows:** add the box in Settings during pairing mode.

**From a phone:** any BLE terminal app that knows the Nordic UART Service. Apps that show the terminal-size query as text: `bleconsole serve --no-winsize`.

**Options** go in `BLECONSOLE_OPTS` in `/etc/default/btconsole` (OpenRC: `/etc/conf.d/bleconsole`; OpenWrt: `option ble '1'` and `ble_opts` in `/etc/config/btconsole`). `bleconsole serve --help` lists them.

### One session, and no other central

bluetoothd's GATT server has one notification stream per characteristic, not per device: every central that subscribed receives what a session prints. `bleconsole serve` therefore:

- runs **one session at a time**;
- **withdraws the advertisement** while a session is open, so nobody new can connect;
- **disconnects any other central** connected to that adapter when a session starts;
- takes input **per write, checking which device wrote it**, so another device can't type into a session.

What remains: if something else on the box advertises (another GATT service, an LE audio role), a second central can connect during a session. It is disconnected only when the next session starts, and until then it could subscribe and read along, if it is bonded: the characteristic needs encryption. Don't run other connectable LE services on a box whose console matters. [SECURITY.md](SECURITY.md#bluetooth-low-energy) has the rest.

### How a session runs

```
bluetoothd ── datagram sockets ── bridge ── stream socket ── session (pty, getty)
```

`AcquireNotify` on the TX characteristic starts a session: bluetoothd hands over a socket and the MTU. A bridge process (`src/blebridge.c`) turns the session's byte stream into packets of at most MTU − 3 bytes, 8 ms apart (`--gap`), since bluetoothd drops notifications when its queue is full and doesn't say so. The session itself is btconsole's (`src/session.c`): pty, getty, terminal size, idle timeout, ping, enrolment passkey. When it ends, the device is disconnected and the advertisement returns.

Throughput is a few kB/s at best: enough for a console, slow for `dmesg`.

## Tests

```bash
pip install dbus-next      # and dbus-daemon
make && sh tests/ble.sh
```

`tests/mock-bluez.py` plays bluetoothd on a private D-Bus and the radio on a Unix socket (`BLECONSOLE_ATT_SOCKET`): as a box, it relays between the client's ATT connection and the server's registered GATT application; as a dongle, it is an HM-10, an Airconsole or an unknown adapter that echoes in upper case.
